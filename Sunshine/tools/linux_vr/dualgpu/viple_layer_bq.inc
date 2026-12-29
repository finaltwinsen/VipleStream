// SPDX-License-Identifier: GPL-3.0-only
// 第 2c 階段：第二張卡的命令錄製放到另一條執行緒。
//   錄製執行緒照樣決定每個命令要不要在第二張卡做、換好 handle，然後把「函式＋參數」接到一個環形緩衝；
//   worker 依序呼叫驅動。整個裝置只有一條佇列，所以不管應用程式用幾條執行緒錄，先後順序都一樣。
//   - worker 只碰緩衝裡的東西，不拿任何鎖、不讀 layer 的表。
//   - 送出（vkQueueSubmit）之前等 worker 做完；第二張卡上的物件要銷毀、pool 要重設之前也等。
//   - 沒有特別編碼的命令：先等佇列做完，再由原本的執行緒直接呼叫（一定正確，只是慢）。
//   - command pool 與 descriptor pool 的外部同步：第二張卡的 command buffer 只有 worker 在錄；要配置、釋放之前先等佇列做完。
// VIPLE_MIRROR_BREC=0 關掉（全部由原本的執行緒直接呼叫）。只用在 OUT=local。
// §DUAL-WD：Bq::wait 的等待（迴圈裡的 i 只在進入慢路徑那一次記）
inline void wd_bq_wait_begin(const void *q) {
  WdSlot *m = wd_me();
  if (m->wobj.load(std::memory_order_relaxed)) return;
  m->wwhat.store("bq_wait", std::memory_order_relaxed);
  m->wt0.store(now_ns(), std::memory_order_relaxed);
  m->wobj.store(q, std::memory_order_release);
}
inline void wd_bq_wait_end(const void *q) {
  WdSlot *m = wd_me();
  if (m->wobj.load(std::memory_order_relaxed) == q) m->wobj.store(nullptr, std::memory_order_release);
}
struct BqHdr {
  void (*run)(void *);
  uint32_t size;
  uint32_t own;  // 這一筆自己拿了鎖（1）或外面已經拿著（0）
};
struct Bq {
  static constexpr uint64_t kCap = 4u << 20;
  uint8_t *buf = nullptr;
  SpinMu mu;
  std::atomic<void *> owner {nullptr};  // 一次要編好幾筆時先拿著鎖（BqHold）
  alignas(64) std::atomic<uint64_t> w {0};  // 已寫入（只在持有 mu 時改）
  uint64_t pub = 0, seen = 0;
  uint64_t n_cmd = 0, n_full = 0, n_drain = 0, drain_ns = 0, sub_n = 0, sub_ns = 0;
  viple_dual_wait::FrameWaits wait_waits;  // 每幀等待統計（drain 與 submit 等待都在這裡加總；g.mu 保護）
  bool wait_frame_pending = false;  // 上一次幀界之後有等待尚未結算（印統計前要算最後一幀）
  alignas(64) std::atomic<uint64_t> head {0};  // 已公布給 worker
  alignas(64) std::atomic<uint64_t> tail {0};  // worker 做完的
  alignas(64) std::atomic<int> sleeping {0};
  std::atomic<int> quit {0};
  bool lockstep = false;  // VIPLE_MIRROR_BREC=2：編一筆就等它做完（診斷用）
  std::thread th;
  // §DUAL-WD：worker 的執行緒 id 與正在做的那一筆（函式指標；看門狗印「第二張卡的錄製執行緒在做什麼」）
  std::atomic<long> wtid {0};
  std::atomic<void *> cur_run {nullptr};

  std::pair<void *, uint64_t> who[12] {};  // 誰在等（診斷用）
  void note(void *ra) {
    for (auto &x : who)
      if (x.first == ra || !x.first) {
        x.first = ra, x.second++;
        return;
      }
  }

  void wake() {
    if (sleeping.load(std::memory_order_relaxed)) vos::futex_wake((int *) &sleeping);
  }
  void publish() {
    const uint64_t x = w.load(std::memory_order_relaxed);
    if (x != pub) head.store(pub = x, std::memory_order_release);
    wake();
  }
  void *open(void (*run)(void *), size_t n) {  // 拿著 mu 回來，寫完呼叫 close
    const uint32_t sz = (uint32_t) ((sizeof(BqHdr) + n + 15) & ~(size_t) 15);
    const bool own = owner.load(std::memory_order_relaxed) != &t_mu_id;
    if (own) mu.lock();
    uint64_t x = w.load(std::memory_order_relaxed), off = x & (kCap - 1);
    const uint64_t skip = off + sz > kCap ? kCap - off : 0;
    if (x + skip + sz - seen > kCap) {
      WdWait wdw("bq_full", this);  // §DUAL-WD：佇列滿了（拿著佇列鎖等 worker）
      while (x + skip + sz - seen > kCap) {
        seen = tail.load(std::memory_order_acquire);
        if (x + skip + sz - seen <= kCap) break;
        n_full++;
        publish();
        usleep(20);
      }
    }
    if (skip) {
      *(BqHdr *) (buf + off) = {nullptr, (uint32_t) skip, 0};
      x += skip;
      w.store(x, std::memory_order_relaxed);
      off = 0;
    }
    auto *h = (BqHdr *) (buf + off);
    *h = {run, sz, own};
    __builtin_prefetch((char *) h + sz + 128, 1);
    return h + 1;
  }
  void close(void *payload) {
    const BqHdr *h = (BqHdr *) payload - 1;
    const bool own = h->own;
    const uint64_t x = w.load(std::memory_order_relaxed) + h->size;
    w.store(x, std::memory_order_relaxed);
    n_cmd++;
    if (x - pub >= 8192) head.store(pub = x, std::memory_order_release), wake();
    if (own) mu.unlock();
    if (lockstep) wait(x);
  }
  void wait(uint64_t pos) {
    TwWait _tw(TwKind::Bq, tw_table());  // §THREAD-WAIT（內層）：等 worker 把佇列裡的命令錄完
    if (tail.load(std::memory_order_acquire) >= pos) return;
    if (owner.load(std::memory_order_relaxed) == &t_mu_id) publish();
    else {
      mu.lock();
      publish();
      mu.unlock();
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    wake();
    for (int i = 0; tail.load(std::memory_order_acquire) < pos; i++) {
      if (i < 4000) __builtin_ia32_pause();
      else {
        if (i == 4000) wd_bq_wait_begin(this);  // §DUAL-WD：自旋完還沒做完才記（沒有逾時的等待）
        usleep(20);
        wake();
      }
    }
    wd_bq_wait_end(this);
  }
  void loop() {
    pthread_setname_np(pthread_self(), "viple-b-rec");
    wtid.store(wd_me()->tid.load(std::memory_order_relaxed), std::memory_order_relaxed);
    uint64_t t = 0;
    int idle = 0;
    for (;;) {
      const uint64_t h = head.load(std::memory_order_acquire);
      if (t == h) {
        if (quit.load()) return;
        if (idle++ < 600) {
          __builtin_ia32_pause();
          continue;
        }
        sleeping.store(1, std::memory_order_seq_cst);
        if (head.load(std::memory_order_seq_cst) == t && !quit.load()) {
          vos::futex_wait((int *) &sleeping, 1, 200000);
        }
        sleeping.store(0, std::memory_order_relaxed);
        continue;
      }
      idle = 0;
      for (int k = 0; t != h; k++) {
        auto *c = (BqHdr *) (buf + (t & (kCap - 1)));
        cur_run.store((void *) c->run, std::memory_order_relaxed);
        if (c->run) c->run(c + 1);
        t += c->size;
        if ((k & 15) == 15) tail.store(t, std::memory_order_release);
      }
      tail.store(t, std::memory_order_release);
      cur_run.store(nullptr, std::memory_order_relaxed);
    }
  }
};

// 一個 draw 要編好幾筆（descriptor、綁定、draw）：整組只拿一次鎖。順序一定是內層鎖 → 佇列鎖
struct BqHold {
  Bq *q;
  explicit BqHold(Bq *x) : q(x && x->owner.load(std::memory_order_relaxed) != &t_mu_id ? x : nullptr) {
    if (q) q->mu.lock(), q->owner.store(&t_mu_id, std::memory_order_relaxed);
  }
  ~BqHold() {
    if (q) q->owner.store(nullptr, std::memory_order_relaxed), q->mu.unlock();
  }
};

void bq_wait(uint64_t pos) {
  if (g.bq_on) g.bq->wait(pos);
}
uint64_t bq_pos() { return g.bq_on ? g.bq->w.load(std::memory_order_relaxed) : 0; }
bool bq_passed(uint64_t pos) { return !g.bq_on || g.bq->tail.load(std::memory_order_acquire) >= pos; }
// 把等待時間加進每幀統計；呼叫端要持有 g.mu（和 drain_ns／sub_ns 同一個鎖）
void bq_add_wait(uint64_t dt) {
  if (!g.bq) return;
  g.bq->wait_waits.add(dt);
  g.bq->wait_frame_pending = true;
}
// 幀界（呼叫端在 g.present_calls++ 旁呼叫）：結算上一幀的等待統計，只做加法與比較，不加鎖、不配置記憶體。
void bq_note_frame() {
  if (!g.bq) return;
  g.bq->wait_waits.end_frame();
  g.bq->wait_frame_pending = false;
}
// 等目前佇列裡的全部做完（沒有特別編碼的命令、會動到 pool 的操作之前）
__attribute__((noinline)) void bq_drain() {
  if (!g.bq_on) return;
  const uint64_t p = bq_pos();
  if (g.bq->tail.load(std::memory_order_acquire) >= p) return;
  uint64_t t0 = now_ns();
  g.bq->wait(p);
  const uint64_t dt = now_ns() - t0;
  g.bq->n_drain++;
  g.bq->note(__builtin_return_address(0));
  g.bq->drain_ns += dt;
  bq_add_wait(dt);
}
// 送出前在放掉 g.mu 的區間等第二張卡的錄製做完；只回傳實際等待時間，統計等重新拿鎖後再加。
bool bq_before_submit(uint64_t &dt) {
  dt = 0;
  if (!g.bq_on) return false;
  const uint64_t p = g.bq_end.load(std::memory_order_acquire);
  if (g.bq->tail.load(std::memory_order_acquire) >= p) return false;
  const uint64_t t0 = now_ns();
  g.bq->wait(p);
  dt = now_ns() - t0;
  return true;
}
void bq_note_submit_wait(uint64_t dt) {
  if (!g.bq) return;
  g.bq->sub_n++;
  g.bq->sub_ns += dt;
  bq_add_wait(dt);
}

template <class L>
void bq_put(L l) {  // L 可以是 mutable：佇列裡的那一份只執行一次
  static_assert(std::is_trivially_copyable_v<L> && std::is_trivially_destructible_v<L>);
  if (!g.bq_on) return l();
  void *p = g.bq->open([](void *x) { (*(L *) x)(); }, sizeof(L));
  std::memcpy(p, (const void *) &l, sizeof(L));
  g.bq->close(p);
}
template <class F, class... A>
void bq_call(F f, A... a) {  // 參數全是數值或 handle
  bq_put([f, a...] { f(a...); });
}

// g.B 裡的命令函式換成這兩種：Sync＝先等佇列再直接呼叫；Enc＝編進佇列（參數全是數值或 handle）
template <auto M>
struct BqT;
template <class R, class... A, R (*Disp::*M)(VkCommandBuffer, A...)>
struct BqT<M> {
  static R sync(VkCommandBuffer cb, A... a) {
    bq_drain();
    return (g.Br.*M)(cb, a...);
  }
  static R enc(VkCommandBuffer cb, A... a) {
    auto f = g.Br.*M;
    bq_put([f, cb, a...] { f(cb, a...); });
  }
};

VKAPI_ATTR void VKAPI_CALL bq_vp_count(VkCommandBuffer cb, uint32_t n, const VkViewport *v) {
  if (n > 4) return bq_drain(), g.Br.cmd_vp_count(cb, n, v);
  struct {
    VkViewport v[4];
  } d;
  std::memcpy(d.v, v, n * sizeof *v);
  bq_put([f = g.Br.cmd_vp_count, cb, n, d] { f(cb, n, d.v); });
}
VKAPI_ATTR void VKAPI_CALL bq_sc_count(VkCommandBuffer cb, uint32_t n, const VkRect2D *v) {
  if (n > 4) return bq_drain(), g.Br.cmd_sc_count(cb, n, v);
  struct {
    VkRect2D v[4];
  } d;
  std::memcpy(d.v, v, n * sizeof *v);
  bq_put([f = g.Br.cmd_sc_count, cb, n, d] { f(cb, n, d.v); });
}
VKAPI_ATTR void VKAPI_CALL bq_vp(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *v) {
  if (n > 4) return bq_drain(), g.Br.cmd_vp(cb, first, n, v);
  struct {
    VkViewport v[4];
  } d;
  std::memcpy(d.v, v, n * sizeof *v);
  bq_put([f = g.Br.cmd_vp, cb, first, n, d] { f(cb, first, n, d.v); });
}
VKAPI_ATTR void VKAPI_CALL bq_scissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *v) {
  if (n > 4) return bq_drain(), g.Br.cmd_scissor(cb, first, n, v);
  struct {
    VkRect2D v[4];
  } d;
  std::memcpy(d.v, v, n * sizeof *v);
  bq_put([f = g.Br.cmd_scissor, cb, first, n, d] { f(cb, first, n, d.v); });
}

// set 綁定：後面接 set 與 dynamic offset
struct BqBind {
  PFN_vkCmdBindDescriptorSets2 f2;
  PFN_vkCmdBindDescriptorSets f1;
  VkCommandBuffer cb;
  VkPipelineLayout layout;
  VkShaderStageFlags stages;
  VkPipelineBindPoint bp;
  uint32_t first, n, nd, pad;
  static void run(void *x) {
    auto &b = *(BqBind *) x;
    auto *s = (const VkDescriptorSet *) (&b + 1);
    auto *d = (const uint32_t *) (s + b.n);
    if (b.f2) {
      VkBindDescriptorSetsInfo i {VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO, nullptr, b.stages, b.layout, b.first, b.n, s, b.nd, d};
      b.f2(b.cb, &i);
    } else b.f1(b.cb, b.bp, b.layout, b.first, b.n, s, b.nd, d);
  }
};
void bq_bind(const BqBind &b, const VkDescriptorSet *s, const uint32_t *dyn) {
  void *p = g.bq->open(BqBind::run, sizeof b + b.n * 8 + b.nd * 4);
  *(BqBind *) p = b;
  auto *d = (VkDescriptorSet *) ((BqBind *) p + 1);
  for (uint32_t i = 0; i < b.n; i++) d[i] = s[i];
  for (uint32_t i = 0; i < b.nd; i++) ((uint32_t *) (d + b.n))[i] = dyn[i];
  g.bq->close(p);
}
VKAPI_ATTR void VKAPI_CALL bq_bind_sets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *i) {
  if (i->pNext) return bq_drain(), g.Br.cmd_bind_sets2(cb, i);
  bq_bind({g.Br.cmd_bind_sets2, nullptr, cb, i->layout, i->stageFlags, VK_PIPELINE_BIND_POINT_GRAPHICS, i->firstSet, i->descriptorSetCount, i->dynamicOffsetCount, 0}, i->pDescriptorSets, i->pDynamicOffsets);
}
VKAPI_ATTR void VKAPI_CALL bq_bind_sets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet *s, uint32_t nd, const uint32_t *dyn) {
  bq_bind({nullptr, g.Br.cmd_bind_sets, cb, l, 0, bp, first, n, nd, 0}, s, dyn);
}

// 編一筆「函式＋可變長度的資料」；佇列沒開就當場執行。fill(放資料的地方)
template <class F>
void bq_emit(void (*run)(void *), size_t n, F fill) {
  if (g.bq_on) {
    void *p = g.bq->open(run, n);
    fill(p);
    g.bq->close(p);
    return;
  }
  thread_local std::vector<uint64_t> tmp;
  if (tmp.size() * 8 < n) tmp.resize(n / 8 + 1);
  fill(tmp.data());
  run(tmp.data());
}

// 第二張卡的 descriptor set：配置（需要的話）＋寫入。後面接 DescRaw 開頭的內容，handle 已經換成第二張卡的
struct BqSet {
  State *st;
  BPool *bp;
  VkDescriptorSetLayout l;  // 空＝已經配過
  VkDescriptorSet *slot;
  uint64_t words;
  static void run(void *x) {
    auto &b = *(BqSet *) x;
    Disp &d = b.st->bq_on ? b.st->Br : b.st->B;
    VkDevice dev = b.st->dev_b;
    if (b.l) {
      VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, b.bp->over.empty() ? b.bp->p : b.bp->over.back(), 1, &b.l};
      if (d.alloc_sets(dev, &ai, b.slot) != VK_SUCCESS) {  // 照規格不該發生：多開一個 pool
        VkDescriptorPool np = VK_NULL_HANDLE;
        b.st->bq_err++;
        if (d.create_dpool(dev, b.bp->ci, nullptr, &np) == VK_SUCCESS) b.bp->over.push_back(np), ai.descriptorPool = np;
        if (!np || d.alloc_sets(dev, &ai, b.slot) != VK_SUCCESS) {
          *b.slot = VK_NULL_HANDLE;
          b.st->bq_bad = true;
          return;
        }
      }
    }
    VkWriteDescriptorSet ws[16];
    uint32_t n = 0;
    const uint64_t *p = (const uint64_t *) (&b + 1), *e = p + b.words;
    while (p < e) {
      auto &r = *(const DescRaw *) p;
      const uint64_t *q = p + sizeof(DescRaw) / 8;
      p = q + r.words;
      if (r.pad) continue;  // 有物件找不到對應
      VkWriteDescriptorSet &w = ws[n++];
      w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *b.slot, r.binding, r.elem, r.count, r.type, (const VkDescriptorImageInfo *) q, (const VkDescriptorBufferInfo *) q, (const VkBufferView *) q};
      if (n == 16) d.update_sets(dev, n, ws, 0, nullptr), n = 0;
    }
    if (n) d.update_sets(dev, n, ws, 0, nullptr);
  }
};
// 綁定第二張卡的 set：後面接每個 set 的格子與 dynamic offset
struct BqBindS {
  State *st;
  VkCommandBuffer cb;
  VkPipelineLayout layout;
  VkShaderStageFlags stages;
  VkPipelineBindPoint bp;
  uint32_t first, n, nd, v2;
  static void run(void *x) {
    auto &b = *(BqBindS *) x;
    Disp &d = b.st->bq_on ? b.st->Br : b.st->B;
    auto *s = (VkDescriptorSet **) (&b + 1);
    auto *dyn = (const uint32_t *) (s + b.n);
    VkDescriptorSet h[8];
    for (uint32_t i = 0; i < b.n; i++) {
      h[i] = s[i] ? *s[i] : VK_NULL_HANDLE;
      if (s[i] && !h[i]) return;  // bq_bad 已經立起來
    }
    if (b.v2) {
      VkBindDescriptorSetsInfo i {VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO, nullptr, b.stages, b.layout, b.first, b.n, h, b.nd, dyn};
      d.cmd_bind_sets2(b.cb, &i);
    } else d.cmd_bind_sets(b.cb, b.bp, b.layout, b.first, b.n, h, b.nd, dyn);
  }
};

// 拷貝類（CopyBuffer2、CopyImage2、CopyBufferToImage2、CopyImageToBuffer2、BlitImage2）：一個結構＋一串 region
template <class F, class T, class R>
void bq_regions(F f, VkCommandBuffer cb, const T *i, const R *regs) {
  bool ok = !i->pNext && i->regionCount <= 256;
  for (uint32_t k = 0; ok && k < i->regionCount; k++) ok = !regs[k].pNext;
  if (!ok) return bq_drain(), f(cb, i);
  struct H {
    F f;
    VkCommandBuffer cb;
    T i;
  };
  static_assert(sizeof(H) % 8 == 0);
  void *p = g.bq->open(
      [](void *x) {
        auto &h = *(H *) x;
        T i = h.i;
        i.pRegions = (const R *) (&h + 1);
        h.f(h.cb, &i);
      },
      sizeof(H) + i->regionCount * sizeof(R));
  auto &h = *(H *) p;
  h.f = f, h.cb = cb, h.i = *i;
  std::memcpy((void *) (&h + 1), regs, i->regionCount * sizeof(R));
  g.bq->close(p);
}
VKAPI_ATTR void VKAPI_CALL bq_copy_buf2(VkCommandBuffer cb, const VkCopyBufferInfo2 *i) { bq_regions(g.Br.cmd_copy_buf2, cb, i, i->pRegions); }
VKAPI_ATTR void VKAPI_CALL bq_copy_img2(VkCommandBuffer cb, const VkCopyImageInfo2 *i) { bq_regions(g.Br.cmd_copy_img2, cb, i, i->pRegions); }
VKAPI_ATTR void VKAPI_CALL bq_b2i2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i) { bq_regions(g.Br.cmd_b2i2, cb, i, i->pRegions); }
VKAPI_ATTR void VKAPI_CALL bq_i2b2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *i) { bq_regions(g.Br.cmd_i2b2, cb, i, i->pRegions); }
VKAPI_ATTR void VKAPI_CALL bq_blit2(VkCommandBuffer cb, const VkBlitImageInfo2 *i) { bq_regions(g.Br.cmd_blit2, cb, i, i->pRegions); }

VKAPI_ATTR void VKAPI_CALL bq_draw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  bq_put([f = g.Br.cmd_draw, st = t_dev, cb, a, b, c, d] {
    if (!st->bq_bad.load(std::memory_order_relaxed)) f(cb, a, b, c, d);
  });
}
VKAPI_ATTR void VKAPI_CALL bq_draw_idx(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) {
  bq_put([f = g.Br.cmd_draw_idx, st = t_dev, cb, a, b, c, d, e] {
    if (!st->bq_bad.load(std::memory_order_relaxed)) f(cb, a, b, c, d, e);
  });
}

// 掛一個已知、沒有指標的 pNext 結構：內容一起複製。回傳 false＝不認得，要走等佇列的路
struct BqNext {
  uint64_t d[4];
  bool has = false;
  bool set(const void *p) {
    if (!p) return true;
    auto *b = (const VkBaseInStructure *) p;
    size_t n = 0;
    switch ((int) b->sType) {
      case VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT: n = sizeof(VkDepthBiasRepresentationInfoEXT); break;
      case VK_STRUCTURE_TYPE_ATTACHMENT_FEEDBACK_LOOP_INFO_EXT: n = sizeof(VkAttachmentFeedbackLoopInfoEXT); break;
#ifdef VK_KHR_maintenance10
      case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR: n = sizeof(VkRenderingAttachmentFlagsInfoKHR); break;
#endif
      default: break;
    }
    if (!n || n > sizeof d || b->pNext) {
      static std::atomic<int> nlog {0};
      if (nlog++ < 6) logfmt("第二張卡的錄製：pNext sType=%d 沒有編進佇列，改成等它做完", (int) b->sType);
      return false;
    }
    std::memcpy(d, p, n);
    has = true;
    return true;
  }
  const void *get() const { return has ? d : nullptr; }
};
VKAPI_ATTR void VKAPI_CALL bq_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *i) {
  struct D {
    VkRenderingInfo ri;
    VkRenderingAttachmentInfo a[10];
    BqNext nx[10];
    VkRenderingFragmentShadingRateAttachmentInfoKHR fsr;  // 異色瞳不對稱：layer 自己掛的密度附件（viple_layer_vrs.inc）
    bool has_fsr;
  } d;
  d.has_fsr = false;
  bool ok = i->colorAttachmentCount <= 8 && (!i->pDepthAttachment || d.nx[8].set(i->pDepthAttachment->pNext)) && (!i->pStencilAttachment || d.nx[9].set(i->pStencilAttachment->pNext));
  if (i->pNext) {
    auto *b = (const VkBaseInStructure *) i->pNext;
    if (b->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR && !b->pNext) {
      d.fsr = *(const VkRenderingFragmentShadingRateAttachmentInfoKHR *) i->pNext;
      d.has_fsr = true;
    } else ok = BqNext().set(i->pNext) && false;
  }
  for (uint32_t k = 0; ok && k < i->colorAttachmentCount; k++) ok = d.nx[k].set(i->pColorAttachments[k].pNext);
  if (!ok) return bq_drain(), g.Br.cmd_begin_rendering(cb, i);
  d.ri = *i;
  for (uint32_t k = 0; k < i->colorAttachmentCount; k++) d.a[k] = i->pColorAttachments[k];
  if (i->pDepthAttachment) d.a[8] = *i->pDepthAttachment;
  if (i->pStencilAttachment) d.a[9] = *i->pStencilAttachment;
  bq_put([f = g.Br.cmd_begin_rendering, cb, d]() mutable {
    VkRenderingInfo r = d.ri;
    for (int k = 0; k < 10; k++) d.a[k].pNext = d.nx[k].get();
    r.pColorAttachments = r.colorAttachmentCount ? d.a : nullptr;
    if (r.pDepthAttachment) r.pDepthAttachment = d.a + 8;
    if (r.pStencilAttachment) r.pStencilAttachment = d.a + 9;
    r.pNext = d.has_fsr ? &d.fsr : nullptr;
    f(cb, &r);
  });
}
struct BqBar {
  PFN_vkCmdPipelineBarrier2 f;
  VkCommandBuffer cb;
  VkDependencyInfo d;
  static void run(void *x) {
    auto &b = *(BqBar *) x;
    VkDependencyInfo d = b.d;
    auto *m = (VkMemoryBarrier2 *) (&b + 1);
    auto *u = (VkBufferMemoryBarrier2 *) (m + d.memoryBarrierCount);
    d.pMemoryBarriers = m;
    d.pBufferMemoryBarriers = u;
    d.pImageMemoryBarriers = (VkImageMemoryBarrier2 *) (u + d.bufferMemoryBarrierCount);
    b.f(b.cb, &d);
  }
};
VKAPI_ATTR void VKAPI_CALL bq_barrier2(VkCommandBuffer cb, const VkDependencyInfo *i) {
  bool ok = !i->pNext;
  for (uint32_t k = 0; ok && k < i->memoryBarrierCount; k++) ok = !i->pMemoryBarriers[k].pNext;
  for (uint32_t k = 0; ok && k < i->bufferMemoryBarrierCount; k++) ok = !i->pBufferMemoryBarriers[k].pNext;
  for (uint32_t k = 0; ok && k < i->imageMemoryBarrierCount; k++) ok = !i->pImageMemoryBarriers[k].pNext;
  const size_t a = i->memoryBarrierCount * sizeof(VkMemoryBarrier2), b = i->bufferMemoryBarrierCount * sizeof(VkBufferMemoryBarrier2), c = i->imageMemoryBarrierCount * sizeof(VkImageMemoryBarrier2);
  if (!ok || a + b + c > 65536) return bq_drain(), g.Br.cmd_barrier2(cb, i);
  void *p = g.bq->open(BqBar::run, sizeof(BqBar) + a + b + c);
  *(BqBar *) p = {g.Br.cmd_barrier2, cb, *i};
  auto *q = (uint8_t *) ((BqBar *) p + 1);
  if (a) std::memcpy(q, i->pMemoryBarriers, a);
  if (b) std::memcpy(q + a, i->pBufferMemoryBarriers, b);
  if (c) std::memcpy(q + a + b, i->pImageMemoryBarriers, c);
  g.bq->close(p);
}

void bq_push(PFN_vkCmdPushConstants2 f2, PFN_vkCmdPushConstants f1, VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t sz, const void *v) {
  auto go = [&](auto tag) {
    struct D {
      uint8_t b[sizeof tag];
    } d;
    std::memcpy(d.b, v, sz);
    bq_put([=] {
      if (f2) {
        VkPushConstantsInfo i {VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO, nullptr, l, st, off, sz, d.b};
        f2(cb, &i);
      } else f1(cb, l, st, off, sz, d.b);
    });
  };
  struct S {
    uint8_t x[32];
  };
  struct B {
    uint8_t x[128];
  };
  if (sz <= 32) go(S {});
  else go(B {});
}
void bq_vb2(PFN_vkCmdBindVertexBuffers2 f, VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *s, const VkDeviceSize *st) {
  if (!g.bq_on || n > 8) return bq_drain(), f(cb, first, n, b, o, s, st);
  struct D {
    VkBuffer b[8];
    VkDeviceSize o[8], s[8], st[8];
  } d;
  for (uint32_t i = 0; i < n; i++) d.b[i] = b[i], d.o[i] = o[i], d.s[i] = s ? s[i] : 0, d.st[i] = st ? st[i] : 0;
  const bool hs = s, ht = st;
  bq_put([=] { f(cb, first, n, d.b, d.o, hs ? d.s : nullptr, ht ? d.st : nullptr); });
}
// 只有一個結構參數、裡面沒有別的指標（pNext 除外）
template <class F, class T>
void bq_info1(F f, VkCommandBuffer cb, const T *i) {
  BqNext nx;
  if (!g.bq_on || !nx.set(i->pNext)) return bq_drain(), f(cb, i);
  bq_put([f, cb, d = *i, nx]() mutable {
    d.pNext = nx.get();
    f(cb, &d);
  });
}

VKAPI_ATTR VkResult VKAPI_CALL bq_begin_cb(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
  if (bi->pNext || bi->pInheritanceInfo) {
    bq_drain();
    return g.Br.begin_cb(cb, bi);
  }
  bq_put([f = g.Br.begin_cb, cb, fl = bi->flags, st = t_dev] {
    VkCommandBufferBeginInfo b {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, fl, nullptr};
    if (f(cb, &b) != VK_SUCCESS) st->bq_err++;
  });
  return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL bq_end_cb(VkCommandBuffer cb) {
  bq_put([f = g.Br.end_cb, cb, st = t_dev] {
    if (f(cb) != VK_SUCCESS) st->bq_err++;
  });
  g.bq_end.store(bq_pos(), std::memory_order_release);
  return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL bq_reset_cb(VkCommandBuffer cb, VkCommandBufferResetFlags fl) {
  bq_put([f = g.Br.reset_cb, cb, fl] { f(cb, fl); });
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL bq_clear_color(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearColorValue *v, uint32_t n, const VkImageSubresourceRange *r) {
  if (n > 2) return bq_drain(), g.Br.cmd_clear_color(cb, img, l, v, n, r);
  struct {
    VkImageSubresourceRange r[2];
  } d;
  std::memcpy(d.r, r, n * sizeof *r);
  bq_put([f = g.Br.cmd_clear_color, cb, img, l, v = *v, n, d] { f(cb, img, l, &v, n, d.r); });
}
VKAPI_ATTR void VKAPI_CALL bq_clear_att(VkCommandBuffer cb, uint32_t na, const VkClearAttachment *a, uint32_t nr, const VkClearRect *r) {
  if (na > 4 || nr > 4) return bq_drain(), g.Br.cmd_clear_att(cb, na, a, nr, r);
  struct {
    VkClearAttachment a[4];
    VkClearRect r[4];
  } d;
  std::memcpy(d.a, a, na * sizeof *a);
  std::memcpy(d.r, r, nr * sizeof *r);
  bq_put([f = g.Br.cmd_clear_att, cb, na, nr, d] { f(cb, na, d.a, nr, d.r); });
}
// 第一版 barrier：只有一張影像、沒有其他的才編（補 layout 用的就是這種）
VKAPI_ATTR void VKAPI_CALL bq_barrier1(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im) {
  if (nm || nb || ni != 1 || im->pNext) return bq_drain(), g.Br.cmd_barrier(cb, s, t, dep, nm, m, nb, b, ni, im);
  bq_put([f = g.Br.cmd_barrier, cb, s, t, dep, i = *im] { f(cb, s, t, dep, 0, nullptr, 0, nullptr, 1, &i); });
}

// layer 自己的 command buffer（擷取、讀回）不經佇列
Disp &own_disp(bool on_b) { return on_b ? (g.bq_on ? g.Br : g.B) : g.A; }

void ensure_swap_dispatch();
void resolve_b_entrypoints();
void bq_start() {  // 第一次在第二張卡錄製時呼叫（持有鎖）
  if (g.bq_tried) return;
  g.bq_tried = true;
  const char *e = vcfg("VIPLE_MIRROR_BREC");
  if ((e && e[0] == '0') || !g.out_local || !g.dev_b) return;
  resolve_b_entrypoints();
  ensure_swap_dispatch();
  g.bq = new Bq;
  g.bq->lockstep = e && e[0] == '2';
  g.bq->buf = (uint8_t *) vos::aligned_buf_alloc(4096, Bq::kCap);
  g.Br = g.B;
#define SY(x) \
  if (g.B.x) g.B.x = BqT<&Disp::x>::sync
#define EN(x) \
  if (g.B.x) g.B.x = BqT<&Disp::x>::enc
#define FN(x, f) \
  if (g.B.x) g.B.x = f
  FN(cmd_barrier, bq_barrier1);
  SY(cmd_copy_buf);
  SY(cmd_copy_img);
  SY(cmd_blit);
  SY(cmd_b2i);
  SY(cmd_i2b);
  SY(cmd_begin_rp);
  SY(cmd_bind_vb);
  SY(cmd_push);
  FN(cmd_copy_buf2, bq_copy_buf2);
  FN(cmd_copy_img2, bq_copy_img2);
  FN(cmd_b2i2, bq_b2i2);
  FN(cmd_i2b2, bq_i2b2);
  FN(cmd_blit2, bq_blit2);
  SY(cmd_update_buf);
  FN(cmd_clear_color, bq_clear_color);
  FN(cmd_clear_att, bq_clear_att);
  SY(cmd_blend_const);
  SY(cmd_blend_en);
  SY(cmd_blend_eq);
  SY(cmd_write_mask);
  EN(cmd_end_rp);
  EN(cmd_bind_pipe);
  FN(cmd_draw, bq_draw);
  FN(cmd_draw_idx, bq_draw_idx);
  EN(cmd_dispatch);
  EN(cmd_bind_ib);
  EN(cmd_reset_q);
  EN(cmd_ts);
  EN(cmd_end_rendering);
  EN(cmd_fill);
  EN(cmd_cull);
  EN(cmd_front);
  EN(cmd_topo);
  EN(cmd_depth_test);
  EN(cmd_depth_write);
  EN(cmd_depth_cmp);
  EN(cmd_rast_discard);
  EN(cmd_restart);
  EN(cmd_dbias_en);
  EN(cmd_stencil_test);
  EN(cmd_stencil_op);
  EN(cmd_depth_bias);
  FN(cmd_vp_count, bq_vp_count);
  FN(cmd_sc_count, bq_sc_count);
  FN(cmd_vp, bq_vp);
  FN(cmd_scissor, bq_scissor);
  FN(cmd_bind_sets2, bq_bind_sets2);
  FN(cmd_bind_sets, bq_bind_sets);
  FN(cmd_begin_rendering, bq_begin_rendering);
  FN(cmd_barrier2, bq_barrier2);
  FN(begin_cb, bq_begin_cb);
  FN(end_cb, bq_end_cb);
  FN(reset_cb, bq_reset_cb);
#undef SY
#undef EN
#undef FN
  g.bq->th = std::thread([q = g.bq] { q->loop(); });
  g.bq_on = true;
  logf("第二張卡的命令錄製改由另一條執行緒做");
  wd_register();  // §DUAL-WD
}
void bq_stop() {
  if (!g.bq) return;
  if (g.bq_on && g.b_gone) {
    // §DUAL-BFAIL：B 壞掉時 worker 也可能卡在驅動裡，收場不可以無限等。等不到就把執行緒與佇列留給行程結束
    const uint64_t pos = bq_pos(), t0 = now_ns();
    { std::lock_guard ql(g.bq->mu); g.bq->publish(); }
    while (g.bq->tail.load(std::memory_order_acquire) < pos && now_ns() - t0 < 2000000000ull) usleep(1000);
    if (g.bq->tail.load(std::memory_order_acquire) < pos) {
      logf("[VIPLE-DUAL-BFAIL] 收場：第二張卡的錄製執行緒 2 秒沒有做完，留給行程結束");
      g.bq->th.detach();
      g.bq_on = false;
      g.B = g.Br;
      g.bq = nullptr;
      return;
    }
  }
  if (g.bq_on) g.bq->wait(bq_pos());
  g.bq->quit = 1;
  vos::futex_wake((int *) &g.bq->sleeping);
  if (g.bq->th.joinable()) g.bq->th.join();
  g.bq_on = false;
  g.B = g.Br;
  vos::aligned_buf_free(g.bq->buf);
  delete g.bq;
  g.bq = nullptr;
}
std::string bq_stats() {
  char b[400];
  snprintf(b, sizeof b, "compute dispatch A=%llu B=%llu both=%llu", (unsigned long long) g.cs_n[0], (unsigned long long) g.cs_n[1], (unsigned long long) g.cs_n[2]);
  std::string cs = std::string(b) + std::string(1, (char) 10) + "s2c ";
  if (!g.bq) return cs + "brec off";
  snprintf(b, sizeof b, "brec cmds=%llu MB=%.1f full_waits=%llu drains=%llu drain_ms=%.1f submit_waits=%llu submit_wait_ms=%.1f errors=%llu set_fresh=%llu desc_dead=%llu dpool_direct=%llu drain_by:", (unsigned long long) g.bq->n_cmd, g.bq->w.load() / 1e6, (unsigned long long) g.bq->n_full,
    (unsigned long long) g.bq->n_drain, g.bq->drain_ns / 1e6, (unsigned long long) g.bq->sub_n, g.bq->sub_ns / 1e6, (unsigned long long) g.bq_err.load(), (unsigned long long) g.set_fresh, (unsigned long long) g.desc_dead, (unsigned long long) g.dpool_eager);
  std::string o = cs + b;
  for (auto &x : g.bq->who) {
    vos::ModInfo di {};
    if (x.first && vos::module_of(x.first, &di)) snprintf(b, sizeof b, " 0x%llx:%llu", (unsigned long long) ((char *) x.first - (char *) di.base), (unsigned long long) x.second), o += b;
  }
  char tail[96];
  viple_dual_wait::FrameWaits waits = g.bq->wait_waits;
  if (g.bq->wait_frame_pending) waits.end_frame();  // 印之前把還沒結算的最後一幀等待算進去
  viple_dual_wait::format_tail(tail, sizeof tail, waits);
  o += tail;
  return o;
}
