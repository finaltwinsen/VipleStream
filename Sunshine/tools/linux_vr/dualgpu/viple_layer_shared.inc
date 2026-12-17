// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-SHARED（2026-12-17）：從另一個 VkDevice 匯入的影像，第二張卡（B）也要有內容。
//
// 情形：遊戲的影片由同一個行程裡另一個 VkDevice（D3D11 的第二個 device）解碼，經共用貼圖交給繪圖裝置。匯入的 handle 指的是第一張卡（A）
// 的記憶體，B 匯入不了，B 那張影像綁的是一塊一般記憶體，從來沒有人寫過——取樣到它的畫面右眼是空的（Pixel Dungeon 教學看板的影片）。
//
// 做法：B 會讀到匯入影像的那一筆提交，送出的最前面（狀態還沒開始建）先補內容。分成一段一段，每段最多 kShrSeg，兩張卡各多送一筆：
//   A：影像 → A 的主機暫存，同一條 queue；應用程式要等的 semaphore 移到第一段，後面的照提交順序一起等到。
//   B：B 的主機暫存 → 影像，整筆等一個 timeline semaphore；應用程式那一筆接在後面，照提交順序看得到。
//   背景執行緒 viple-shared 等 A 那一段做完、把暫存抄過去、觸發 timeline。
// 所以 B 讀到的就是 A 這一次讀到的那一張（不會晚一幀；影片暫停、只拷一次的縮圖也是對的），應用程式的執行緒平常不用等。
// §REVIEW-1217：等還沒觸發的 timeline 只等 250 ms，超過時只拷一次的那張會是黑的——等更久可能把要去觸發它的執行緒也卡住，只能取捨；
//   一次送多批、前面的批次有觸發而後面的批次有等待時不搬——搬了第一張卡可能自己卡死（DXVK 只送單批，碰不到）。
// 段數沒有上限，暫存滿了才等最舊的一段做完。代價是 B 那一筆會晚一點開始（統計的 hold_ms）。
// 背景執行緒有等待上限（ShrDev::limit）：超過就填 0、照樣觸發，B 不會永遠卡住；那幾張記成沒有內容，下一次讀一定重補。
//
// 一定要補的（不看額度）：B 上沒有內容、copy／blit 的來源（常常只拷一次，錯過就一直錯）、不是連續每幀在讀的。
// 連續每幀讀的取樣才受每幀額度限制：搬不完時最久沒補的先補，其餘沿用舊內容；額度在 B 拖住遊戲時自動縮小。
//
// 哪些影像：AllocMem 看到匯入記憶體記在 Mem::ext，綁定時傳給 Img::ext，建 view 時傳給 View::ext。匯出的那一端也帶
// VkExternalMemoryImageCreateInfo，所以不用它判斷。內容什麼時候更新 layer 看不到（keyed mutex 不是 Vulkan 命令），一律在 B 讀之前補。
// 哪些讀取：descriptor（bind_emit 的 B 分支）、push descriptor、copy／blit 的來源（vs_xfer），記在 Cb::shr_rd，送出時處理。
//   應用程式不重錄就再送的 command buffer 也要補，所以 Cb::shr_rd 到下一次 Begin 才清。
//   這個裝置自己寫進去的：B 照做而且整張蓋掉，之後幾幀就不用補。只寫一部分（LOAD 疊畫、copy 進去）不用另外處理——A 那一份是完整的，
//   真的有人讀才補，而且補的排在整筆最前面，B 自己的疊畫在它之後。
// 來源 layout：DXVK 的共用影像固定是 GENERAL，匯入端不做 UNDEFINED 轉換，Img::sub_layout 可能一直是 UNDEFINED；UNDEFINED 一律當 GENERAL，
//   而且 A 的 barrier 的 oldLayout 絕對不可以是 UNDEFINED（驅動可以丟掉內容）。
// 沒有匯入影像時 State::shr_n 是 0，所有掛點只多看一次這個數字。
// 鎖：沒有新的裝置鎖。計畫、錄製、資源都在送出路徑（外層鎖＋in_submit）；等暫存時放掉鎖。背景執行緒只拿自己的佇列鎖、不碰 g，
//   所以拿著鎖等 B 的地方不會和它互等。
// VIPLE_MIRROR_SHARED_SYNC=0 關掉（B 那一份回到沒有內容）。

constexpr int kShrJobs = 16;
constexpr VkDeviceSize kShrSeg = 72ull << 20;         // 一段最多搬這麼多（4K 的 RGBA16F 是 66 MB）
constexpr VkDeviceSize kShrMaxStage = 288ull << 20;   // 每張卡的主機暫存總量
constexpr int64_t kShrCapMax = 144ll << 20, kShrCapMin = 24ll << 20;  // 連續每幀讀的影像，一幀的額度
constexpr uint64_t kShrWaitNs = 10000000000ull;       // 等 A 的上限（再受 split_wait_ns 的三分之一限制，等 B 的地方才不會先逾時）
// 應用程式在等一顆還沒觸發的 timeline：多半是解碼裝置的工作已送出、還沒做完，照搬；但也可能要等這條執行緒回去才會觸發，不可以等那麼久。
// 分不出是誰會觸發：Linux 的 winevulkan 把 ID3D11Fence 換成一顆普通的本地 timeline，再由自己的執行緒用 vkSignalSemaphore 觸發，看起來和自己的一樣
constexpr uint64_t kShrExtNs = 250000000ull;
constexpr int kShrExtMax = 3;                         // 這種逾時連續幾次之後先不搬，
constexpr uint64_t kShrExtRetryNs = 10000000000ull;   // 隔 10 秒再試一次；還是不行就加倍，最多 320 秒
constexpr uint64_t kShrDupNs = 5000000ull;            // 同一幀裡重複讀（DXVK 一幀分好幾筆送）：這段時間內不再搬
constexpr uint64_t kShrWinNs = 20000000ull;           // 幀號不走時（載入中）額度改照時間補
constexpr uint64_t kShrOwnFrames = 3, kShrOwnNs = 40000000ull;  // 這個裝置自己剛整張寫過：這幾幀、這段時間內不搬（B 自己也畫了；載入中幀號不走，所以也看時間）

enum : uint8_t { kShrRead = 1, kShrCopySrc = 2, kShrOwnFull = 4, kShrOwnPart = 8 };  // Cb::shr_rd 的旗標
enum ShrSkip : int { kShrDup, kShrOwnWrite, kShrEyeSplit, kShrFormat, kShrBudget, kShrBusy, kShrOrder, kShrError, kShrSkips };
const char *const kShrSkipName[kShrSkips] = {"same-frame", "own-write", "eye-split", "format", "budget", "busy", "wait-order", "error"};

struct ShrBuf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void *ptr = nullptr;
  VkDeviceSize cap = 0;
};
struct ShrJob {  // 一段：兩張卡各一塊主機暫存、各一條 command buffer、各一個 fence
  ShrBuf a, b;
  uint32_t fam_a = UINT32_MAX, fam_b = UINT32_MAX;
  VkCommandPool pool_a = VK_NULL_HANDLE, pool_b = VK_NULL_HANDLE;
  VkCommandBuffer cb_a = VK_NULL_HANDLE, cb_b = VK_NULL_HANDLE;
  VkFence fa = VK_NULL_HANDLE, fb = VK_NULL_HANDLE;
  bool fa_used = false, fb_used = false;  // 隨那一筆送出去了，還沒重設
  uint64_t ord = 0;              // 第幾段（越小越舊）
  uint64_t val = 0;              // B 要等的 timeline 值
  VkDeviceSize bytes = 0;
  uint64_t t0 = 0, limit = 0;
  bool ext_wait = false;         // A 在等一顆還沒觸發的 timeline
  std::vector<uint64_t> keys;    // 這一段補了哪些影像
  uint32_t w0 = 0, h0 = 0;       // 第一張的尺寸（log 用）
  std::atomic<bool> failed {false};  // 逾時填了 0：送出路徑要把 keys 記成沒有內容
  std::atomic<bool> done {true};     // 背景執行緒用完了
};
struct ShrDev {
  ShrJob job[kShrJobs];
  VkDeviceSize stage = 0;  // 每張卡目前配了多少暫存
  VkSemaphore tl = VK_NULL_HANDLE;
  uint64_t val = 0, ord = 0, limit = 0;
  PFN_vkSignalSemaphore signal = nullptr;
  PFN_vkWaitForFences wait_a = nullptr;
  VkDevice da = VK_NULL_HANDLE, db = VK_NULL_HANDLE;
  bool tried = false;
  std::thread th;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<ShrJob *> q;
  bool quit = false;
  int devno = 0;
  std::atomic<int> ext_to {0};          // 連續逾時幾次
  uint64_t ext_next = 0, ext_gap = 0;   // 什麼時候再試
  bool sent = false;                    // 這一筆提交已經替 B 多送過
  // 連續每幀讀的影像的額度：每幀加 cap、最多存一幀份；大於 0 就可以搬（可以透支，大張的因此隔幾幀補一次）
  int64_t cap = kShrCapMax, tok = kShrCapMax;
  uint64_t win_f = 0, win_t = 0, bp_seen = 0;
  bool moved = false;  // 這個視窗裡搬過
  // 統計（前面幾個只在送出路徑動；atomic 的由背景執行緒加）
  uint64_t st_t = 0, reads = 0, copies = 0, bytes = 0, cleared = 0, skip[kShrSkips] {}, st_waits = 0;
  std::atomic<uint64_t> hold_ns {0}, hold_n {0}, hold_max {0}, timeouts {0};
  int why_logs = 0;
  bool first = false;
};

bool shr_on() {
  static const bool on = [] {
    const char *e = vcfg("VIPLE_MIRROR_SHARED_SYNC");
    return !(e && e[0] == '0');
  }();
  return on;
}

// ---------------------------------------------------------------- 標記

void shr_bind_img(uint64_t key, Img &im) {  // BindImg：兩張卡都綁好、記憶體是匯入的
  if (im.ext || !im.b || !g.out_local) return;
  static std::atomic<int> n_log {0};
  if (n_log.fetch_add(1) < 16)
    logfmt("[VIPLE-DUAL-SHARED] imported image %llx dev#%d %ux%u fmt=%d usage=0x%x mips=%u layers=%u sync=%d", (unsigned long long) key, g.devno, im.w, im.h, (int) im.format, (unsigned) im.usage, im.mips, im.layers,
      shr_on() ? 1 : 0);
  if (!shr_on()) return;
  im.ext = true;
  g.shr_n.fetch_add(1, std::memory_order_relaxed);
}
void shr_release_idle();
void shr_image_gone() {  // DestroyImage（Img::ext 才叫）
  if (g.shr_n.fetch_sub(1, std::memory_order_relaxed) != 1) return;
  // 最後一張：B 做完之後把暫存還回去
  s1b_defer([] {
    if (g.shr_n.load(std::memory_order_relaxed) == 0) shr_release_idle();
  });
}

void shr_note(Cb *c, uint64_t key, uint8_t fl) {
  for (auto &e : c->shr_rd)
    if (e.first == key) {
      // 這條裡面已經整張寫過才讀：讀到的是自己寫的，不用補
      if (!(e.second & kShrOwnFull)) e.second |= fl & (kShrRead | kShrCopySrc);
      e.second |= fl & (kShrOwnFull | kShrOwnPart);
      return;
    }
  c->shr_rd.push_back({key, fl});
}
void shr_note_if(Cb *c, uint64_t key, uint8_t fl) {
  if (auto it = g.images.find(key); it != g.images.end() && it->second.ext) shr_note(c, key, fl);
}
void shr_note_xfer(Cb *c, VkImage src, VkImage dst) {  // B 照做的 copy／blit
  if (src) shr_note_if(c, K(src), kShrRead | kShrCopySrc);
  if (dst) shr_note_if(c, K(dst), kShrOwnPart);  // 這裡不知道範圍：不當成整張
}
void shr_note_push(Cb *c) {
  if (!c->b_recording) return;
  for (uint64_t k : c->push_imgs) shr_note_if(c, k, kShrRead);
}
// 繪圖層寫進匯入的影像，B 照畫才叫。整張清掉重畫才算「自己寫過」；LOAD、RESUMING、只畫一部分、只寫某一層都不算
void shr_note_rp(Cb *c, const VkRenderingInfo *info) {
  auto one = [&](VkImageView h, bool load) {
    const View *v = h ? g.views.get(K(h)) : nullptr;
    if (!v || !v->ext) return;
    auto it = g.images.find(K(v->image));
    if (it == g.images.end() || !it->second.ext) return;
    const Img &im = it->second;
    const VkRect2D &a = info->renderArea;
    const bool full = !load && im.mips <= 1 && im.layers <= 1 && im.depth <= 1 && a.offset.x <= 0 && a.offset.y <= 0 && (int64_t) a.offset.x + a.extent.width >= im.w && (int64_t) a.offset.y + a.extent.height >= im.h;
    shr_note(c, K(v->image), full ? kShrOwnFull : kShrOwnPart);
  };
  auto att = [&](const VkRenderingAttachmentInfo &a) {
    one(a.imageView, a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || a.storeOp != VK_ATTACHMENT_STORE_OP_STORE || (info->flags & VK_RENDERING_RESUMING_BIT));
    if (a.resolveMode != VK_RESOLVE_MODE_NONE) one(a.resolveImageView, false);
  };
  for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount; i++) att(info->pColorAttachments[i]);
}

// descriptor set 的哪一格（binding×4096＋elem）放了匯入影像
void shr_slot(SetRec &r, uint32_t slot, uint64_t img) {
  if (!r.shr) {
    if (!img) return;
    r.shr = new std::vector<std::pair<uint32_t, uint64_t>>;
  }
  for (auto it = r.shr->begin(); it != r.shr->end(); ++it)
    if (it->first == slot) {
      if (img) it->second = img;
      else r.shr->erase(it);
      return;
    }
  if (img) r.shr->push_back({slot, img});
}
void shr_desc_seg(SetRec &r, const uint64_t *A, uint32_t sg, bool fresh) {  // 延後寫入的一段要編給 B 了
  if (fresh && r.shr) r.shr->clear();  // 新配的 set 從頭重寫
  seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
    if (!desc_is_img(x.type)) return;
    for (uint32_t i = 0; i < x.count; i++) {
      const View *v = q[i * 3 + 1] ? g.views.get(q[i * 3 + 1]) : nullptr;
      shr_slot(r, x.binding * 4096u + x.elem + i, v && v->ext ? K(v->image) : 0);
    }
  });
}
void shr_desc_now(uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *cp) {  // 即時更新
  for (uint32_t i = 0; i < nw; i++) {
    if (!w[i].dstSet || !desc_is_img(w[i].descriptorType) || !w[i].pImageInfo) continue;
    for (uint32_t k = 0; k < w[i].descriptorCount; k++) {
      const View *v = w[i].pImageInfo[k].imageView ? g.views.get(K(w[i].pImageInfo[k].imageView)) : nullptr;
      shr_slot(*set_rec(w[i].dstSet), w[i].dstBinding * 4096u + w[i].dstArrayElement + k, v && v->ext ? K(v->image) : 0);
    }
  }
  for (uint32_t i = 0; i < nc; i++) {
    const uint32_t s0 = cp[i].srcBinding * 4096u + cp[i].srcArrayElement, d0 = cp[i].dstBinding * 4096u + cp[i].dstArrayElement;
    for (uint32_t k = 0; k < cp[i].descriptorCount; k++) {
      uint64_t img = 0;
      if (auto *s = set_rec(cp[i].srcSet)->shr)
        for (auto &e : *s)
          if (e.first == s0 + k) img = e.second;
      shr_slot(*set_rec(cp[i].dstSet), d0 + k, img);
    }
  }
}
// bind_emit 的 B 分支：這次綁的 set 裡有匯入影像。欠著的綁定會整批補送，已經被後面蓋掉的不算
void shr_bind(Cb *c, const BindRec &r) {
  for (uint32_t i = 0; i < r.n; i++) {
    if (!r.sets[i]) continue;
    const SetRec &s = *set_rec(r.sets[i]);
    if (!s.shr || s.shr->empty()) continue;
    const uint32_t at = r.first + i;
    if (at < 8 && c->gsets[at] != r.sets[i] && c->csets[at] != r.sets[i]) continue;
    for (auto &e : *s.shr)
      shr_note_if(c, e.second, kShrRead);
  }
}

// ---------------------------------------------------------------- 資源

void shr_buf_free(bool on_b, ShrBuf &x) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (x.ptr && d.unmap_mem) d.unmap_mem(dev, x.mem);
  if (x.buf && d.destroy_buffer) d.destroy_buffer(dev, x.buf, nullptr);
  if (x.mem && d.free_mem) d.free_mem(dev, x.mem, nullptr);
  x = {};
}
bool shr_buf_make(bool on_b, ShrBuf &x, VkDeviceSize bytes) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  auto &mp = on_b ? g.mem_b : g.mem_a;
  if (!d.create_buffer || !d.buf_req || !d.alloc_mem || !d.bind_buf || !d.map_mem) return false;
  VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = bytes;
  ci.usage = on_b ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  bool ok = d.create_buffer(dev, &ci, nullptr, &x.buf) == VK_SUCCESS;
  if (ok) {
    VkMemoryRequirements req {};
    d.buf_req(dev, x.buf, &req);
    constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    // A 那塊由 CPU 讀，要 cached（不是 cached 的讀起來每秒只有幾百 MB）；B 那塊只寫
    uint32_t ty = on_b ? UINT32_MAX : pick_type(mp, req.memoryTypeBits, kHost | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (ty == UINT32_MAX) ty = pick_type(mp, req.memoryTypeBits, kHost);
    VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = ty;
    ok = ty != UINT32_MAX && d.alloc_mem(dev, &ai, nullptr, &x.mem) == VK_SUCCESS && d.bind_buf(dev, x.buf, x.mem, 0) == VK_SUCCESS && d.map_mem(dev, x.mem, 0, VK_WHOLE_SIZE, 0, &x.ptr) == VK_SUCCESS;
  }
  if (!ok) {
    shr_buf_free(on_b, x);
    return false;
  }
  x.cap = bytes;
  return true;
}
void shr_job_free_bufs(ShrDev &d, ShrJob &j) {
  d.stage -= std::min(d.stage, j.a.cap);
  shr_buf_free(false, j.a);
  shr_buf_free(true, j.b);
}
void shr_job_free(ShrDev &d, ShrJob &j) {
  shr_job_free_bufs(d, j);
  if (j.pool_a && g.A.destroy_cpool) g.A.destroy_cpool(devA(), j.pool_a, nullptr);  // command buffer 跟著釋放
  if (j.pool_b && own_disp(true).destroy_cpool) own_disp(true).destroy_cpool(g.dev_b, j.pool_b, nullptr);
  if (j.fa && g.A.destroy_fence) g.A.destroy_fence(devA(), j.fa, nullptr);
  if (j.fb && own_disp(true).destroy_fence) own_disp(true).destroy_fence(g.dev_b, j.fb, nullptr);
  j.pool_a = j.pool_b = VK_NULL_HANDLE;
  j.cb_a = j.cb_b = VK_NULL_HANDLE;
  j.fa = j.fb = VK_NULL_HANDLE;
  j.fam_a = j.fam_b = UINT32_MAX;
}
// 影像當成沒有內容：下一次讀一定重補
void shr_undo(const ShrJob &j) {
  for (uint64_t k : j.keys)
    if (auto it = g.images.find(k); it != g.images.end()) it->second.shr_data = false, it->second.shr_f = it->second.shr_ns = 0;
}
// 背景執行緒、A 那一筆、B 那一筆都做完了才可以重用
bool shr_job_idle(ShrJob &j) {
  if (!j.done.load(std::memory_order_acquire)) return false;
  if (j.failed.exchange(false)) shr_undo(j);
  Disp &b = own_disp(true);
  if (j.fa_used && (!g.A.fence_status || g.A.fence_status(devA(), j.fa) != VK_SUCCESS)) return false;  // 背景執行緒等逾時的：A 還可能在寫
  if (j.fb_used && (!b.fence_status || b.fence_status(g.dev_b, j.fb) != VK_SUCCESS)) return false;
  if (j.fa_used && g.A.reset_fences) g.A.reset_fences(devA(), 1, &j.fa);
  if (j.fb_used && b.reset_fences) b.reset_fences(g.dev_b, 1, &j.fb);
  j.fa_used = j.fb_used = false;
  return true;
}
void shr_release_idle() {
  if (!g.shr) return;
  for (auto &j : g.shr->job)
    if ((j.pool_a || j.pool_b || j.a.buf || j.b.buf) && shr_job_idle(j)) shr_job_free(*g.shr, j);
}

bool shr_job_cmds(ShrJob &j, uint32_t fa, uint32_t fb) {
  if (j.pool_a && j.pool_b && j.fa && j.fb && j.fam_a == fa && j.fam_b == fb) return true;
  for (int e = 0; e < 2; e++) {
    Disp &d = own_disp(e == 1);
    VkDevice dev = e ? g.dev_b : devA();
    VkCommandPool &pool = e ? j.pool_b : j.pool_a;
    if (pool && d.destroy_cpool) d.destroy_cpool(dev, pool, nullptr);
    pool = VK_NULL_HANDLE;
    (e ? j.cb_b : j.cb_a) = VK_NULL_HANDLE;
    if (!d.create_cpool || !d.alloc_cb) return false;
    VkCommandPoolCreateInfo pi {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = e ? fb : fa;
    if (d.create_cpool(dev, &pi, nullptr, &pool) != VK_SUCCESS) return pool = VK_NULL_HANDLE, false;
    VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (d.alloc_cb(dev, &ai, e ? &j.cb_b : &j.cb_a) != VK_SUCCESS) {  // pool 要一起拿掉，下次才會整組重建
      if (d.destroy_cpool) d.destroy_cpool(dev, pool, nullptr);
      return pool = VK_NULL_HANDLE, false;
    }
  }
  for (int e = 0; e < 2; e++) {
    VkFence &f = e ? j.fb : j.fa;
    Disp &d = own_disp(e == 1);
    VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!f && (!d.create_fence || d.create_fence(e ? g.dev_b : devA(), &fi, nullptr, &f) != VK_SUCCESS)) return f = VK_NULL_HANDLE, false;
  }
  j.fam_a = fa, j.fam_b = fb;
  return true;
}
bool shr_job_stage(ShrDev &d, ShrJob &j, VkDeviceSize need) {
  if (!need || (j.a.cap >= need && j.b.cap >= need)) return true;
  need = (need + 0xFFFFF) & ~(VkDeviceSize) 0xFFFFF;
  shr_job_free_bufs(d, j);
  if (d.stage + need > kShrMaxStage)
    for (auto &o : d.job)
      if (&o != &j && o.a.buf && shr_job_idle(o)) shr_job_free_bufs(d, o);
  if (d.stage + need > kShrMaxStage) return false;
  if (!shr_buf_make(false, j.a, need)) return false;
  if (!shr_buf_make(true, j.b, need)) return shr_buf_free(false, j.a), false;
  d.stage += need;
  return true;
}
// 找一份閒著的、暫存夠大的。must：一定要補 → 等最舊的一段做完再找；等的時候放掉鎖。
// 只在送出的最前面叫（這一筆的狀態還沒開始建，in_submit 擋著別的送出），放掉鎖不會露出半成品；影像要等拿到之後再查。
// 回 nullptr 時 why 是原因
ShrJob *shr_job_get(ShrDev &d, VkDeviceSize need, bool must, int &why) {
  for (int guard = 0; guard < 4096 && !g.split_off && !g.b_failed && b_fault_now() == BFault::None; guard++) {
    ShrJob *best = nullptr, *old = nullptr;
    for (auto &j : d.job) {
      if (!shr_job_idle(j)) {
        if (!old || j.ord < old->ord) old = &j;
        continue;
      }
      const bool ok = j.a.cap >= need;
      if (!best || (ok && (best->a.cap < need || j.a.cap < best->a.cap)) || (!ok && best->a.cap < need && j.a.cap > best->a.cap)) best = &j;
    }
    if (best && shr_job_stage(d, *best, need)) return best;
    if (!old) return why = kShrError, nullptr;  // 全都閒著還配不出來
    if (!must) return why = kShrBusy, nullptr;
    d.st_waits++;
    const VkFence f = old->fb_used ? old->fb : VK_NULL_HANDLE;
    const std::atomic<bool> *done = &old->done;  // B 這一段排在背景執行緒（等第一張卡）後面：它做完之前不算 B 的時間
    const bool un = g.mu.depth == 1;
    if (un) g.mu.unlock();
    VkResult r = VK_SUCCESS;
    if (f) r = b_wait_fence(f, VK_NULL_HANDLE, done);
    if (!f || old->fa_used) usleep(500);  // B 做完而 A 還沒（背景執行緒逾時過）：隔一下再看
    if (un) g.mu.lock_outer();
    if (r != VK_SUCCESS) {
      g.s1b_wait_to++;
      logfmt("[VIPLE-DUAL-SHARED] waiting for a staging buffer failed on the second GPU: %d", (int) r);
      break;
    }
  }
  return why = kShrBusy, nullptr;
}

// ---------------------------------------------------------------- 背景執行緒

void shr_worker(ShrDev *d) {
  pthread_setname_np(pthread_self(), "viple-shared");
  for (;;) {
    ShrJob *j = nullptr;
    {
      std::unique_lock lk(d->mu);
      d->cv.wait(lk, [&] { return d->quit || !d->q.empty(); });
      if (d->q.empty()) return;  // 排著的都做完才結束：B 可能正在等
      j = d->q.front();
      d->q.pop_front();
    }
    const uint64_t end = j->t0 + j->limit, t = now_ns();  // 從送出起算：排在後面的不會再各等一次
    const VkResult r = d->wait_a(d->da, 1, &j->fa, VK_TRUE, end > t ? end - t : 0);
    if (r == VK_SUCCESS) {
      std::memcpy(j->b.ptr, j->a.ptr, (size_t) j->bytes);
      if (j->ext_wait) d->ext_to.store(0, std::memory_order_relaxed);
    } else {
      std::memset(j->b.ptr, 0, (size_t) j->bytes);
      if (j->ext_wait) d->ext_to.fetch_add(1, std::memory_order_relaxed);
      if (d->timeouts.fetch_add(1, std::memory_order_relaxed) < 16)
        logfmt("[VIPLE-DUAL-SHARED] dev#%d readback not finished after %.0f ms (result=%d%s): %zu image(s) go black on the second GPU until the next read, first %llx %ux%u", d->devno, (double) (now_ns() - j->t0) / 1e6, (int) r,
          j->ext_wait ? ", waiting for a timeline semaphore" : "", j->keys.size(), (unsigned long long) j->keys[0], j->w0, j->h0);
      j->failed.store(true);
    }
    const uint64_t ns = now_ns() - j->t0;
    d->hold_ns.fetch_add(ns, std::memory_order_relaxed);
    d->hold_n.fetch_add(1, std::memory_order_relaxed);
    uint64_t m = d->hold_max.load(std::memory_order_relaxed);
    while (ns > m && !d->hold_max.compare_exchange_weak(m, ns, std::memory_order_relaxed)) {}
    VkSemaphoreSignalInfo si {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    si.semaphore = d->tl;
    si.value = j->val;
    j->done.store(true, std::memory_order_release);  // 之後不可以再碰 j
    d->signal(d->db, &si);
  }
}

ShrDev &shr_dev() {
  if (!g.shr) g.shr = new ShrDev;
  return *g.shr;
}
// timeline 與背景執行緒：第一次真的要搬才建。回 false＝搬不了（B 只清成透明黑）
bool shr_ready(ShrDev &d) {
  if (d.tried) return d.tl != VK_NULL_HANDLE;
  d.tried = true;
  Disp &b = own_disp(true);
  if (b.gdpa) {
    d.signal = (PFN_vkSignalSemaphore) b.gdpa(g.dev_b, "vkSignalSemaphore");
    if (!d.signal) d.signal = (PFN_vkSignalSemaphore) b.gdpa(g.dev_b, "vkSignalSemaphoreKHR");
  }
  d.wait_a = g.A.wait_fences;
  d.da = devA(), d.db = g.dev_b;
  d.devno = g.devno;
  d.limit = std::min<uint64_t>(kShrWaitNs, split_wait_ns() / 3);
  VkSemaphoreTypeCreateInfo ti {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
  ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
  VkSemaphoreCreateInfo ci {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  ci.pNext = &ti;
  if (!d.signal || !d.wait_a || !b.create_sem || b.create_sem(g.dev_b, &ci, nullptr, &d.tl) != VK_SUCCESS) {
    d.tl = VK_NULL_HANDLE;
    logf("[VIPLE-DUAL-SHARED] no timeline semaphore on the second GPU: imported images stay transparent black there");
    return false;
  }
  d.th = std::thread(shr_worker, &d);
  return true;
}
// 關裝置（B 已經 wait idle、B 的物件還沒銷毀）
void shr_destroy() {
  if (!g.shr) return;
  ShrDev &d = *g.shr;
  if (d.th.joinable()) {
    {
      std::lock_guard lk(d.mu);
      d.quit = true;
    }
    d.cv.notify_all();
    d.th.join();
  }
  for (auto &j : d.job) {
    if (j.fa_used && g.A.wait_fences) g.A.wait_fences(devA(), 1, &j.fa, VK_TRUE, split_wait_ns());
    j.fa_used = j.fb_used = false;
    shr_job_free(d, j);
  }
  if (d.tl && own_disp(true).destroy_sem) own_disp(true).destroy_sem(g.dev_b, d.tl, nullptr);
  delete g.shr;
  g.shr = nullptr;
}

// ---------------------------------------------------------------- 統計

void shr_stat() {  // 每 5 秒一行；這段時間沒有人讀匯入影像就不印
  if (!g.shr) return;
  ShrDev &d = *g.shr;
  const uint64_t now = now_ns();
  if (!d.st_t) d.st_t = now;
  if (now - d.st_t < 5000000000ull) return;
  const double s = (double) (now - d.st_t) / 1e9;
  d.st_t = now;
  if (!d.reads) return;
  const uint64_t hn = d.hold_n.exchange(0), hs = d.hold_ns.exchange(0), hm = d.hold_max.exchange(0);
  std::string sk;
  for (int i = 0; i < kShrSkips; i++)
    if (d.skip[i]) sk += std::string(sk.empty() ? "" : ",") + kShrSkipName[i] + ":" + std::to_string(d.skip[i]);
  logfmt("[VIPLE-DUAL-SHARED] dev#%d images=%d reads/s=%.1f copies/s=%.1f MB/s=%.1f hold_ms avg=%.2f max=%.2f timeouts=%llu cleared=%llu staging_MB=%.0f budget_MB=%lld waits=%llu skip=%s", g.devno, g.shr_n.load(std::memory_order_relaxed), (double) d.reads / s,
    (double) d.copies / s, (double) d.bytes / s / 1e6, hn ? (double) hs / (double) hn / 1e6 : 0.0, (double) hm / 1e6, (unsigned long long) d.timeouts.load(std::memory_order_relaxed), (unsigned long long) d.cleared,
    (double) d.stage / 1048576.0, (long long) (d.cap >> 20), (unsigned long long) d.st_waits, sk.empty() ? "-" : sk.c_str());
  d.reads = d.copies = d.bytes = d.st_waits = 0;
  for (auto &x : d.skip) x = 0;
}

// ---------------------------------------------------------------- 送出

// 整張影像在暫存裡要多大（估計，含對齊）；0＝這種影像不搬（深度、多平面、多重取樣、3D、usage 沒有 transfer）
VkDeviceSize shr_size(const Img &im) {
  constexpr VkImageUsageFlags kNeed = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if ((im.usage & kNeed) != kNeed) return 0;
  if (im.samples != 1 || im.depth != 1 || vs_aspect(im.format) != VK_IMAGE_ASPECT_COLOR_BIT) return 0;
  const FmtInfo f = fmt_info(im.format, VK_IMAGE_ASPECT_COLOR_BIT);
  if (!f.bytes) return 0;
  VkDeviceSize n = 0;
  for (uint32_t m = 0; m < std::max(1u, im.mips); m++) {
    const uint32_t w = std::max(1u, im.w >> m), h = std::max(1u, im.h >> m);
    n += ((VkDeviceSize) f.bytes * ((w + f.bw - 1) / f.bw) * ((h + f.bh - 1) / f.bh) + f.bytes * 16) * std::max(1u, im.layers);
  }
  return n;
}
struct ShrPiece {
  size_t item;  // 哪一張
  VkBufferImageCopy r;
};
struct ShrSeg {
  std::vector<ShrPiece> p;
  VkDeviceSize bytes = 0;
  bool must = false;
};
// 把一張影像排進各段：一段放得下就整張放在同一段，放不下才依 mip、層、列切開
void shr_pack(std::vector<ShrSeg> &segs, size_t item, const Img &im, VkDeviceSize size, bool must) {
  const FmtInfo f = fmt_info(im.format, VK_IMAGE_ASPECT_COLOR_BIT);
  const VkDeviceSize al = (VkDeviceSize) f.bytes * 16;  // 位移要同時是一個區塊與 4 的倍數
  if (segs.empty() || (segs.back().bytes && segs.back().bytes + al + size > kShrSeg)) segs.emplace_back();
  segs.back().must |= must;
  const size_t first = segs.size() - 1;
  for (uint32_t m = 0; m < std::max(1u, im.mips); m++) {
    const uint32_t w = std::max(1u, im.w >> m), h = std::max(1u, im.h >> m), rows = (h + f.bh - 1) / f.bh;
    const VkDeviceSize row = (VkDeviceSize) f.bytes * ((w + f.bw - 1) / f.bw);
    for (uint32_t l = 0; l < std::max(1u, im.layers); l++)
      for (uint32_t y = 0; y < rows;) {
        VkDeviceSize off = (segs.back().bytes + al - 1) / al * al;
        const uint32_t left = rows - y;
        uint64_t fit = off < kShrSeg ? (kShrSeg - off) / row : 0;
        if (fit < std::min(left, 16u)) {  // 換一段。接續的一定要搬完，不然影像上下兩半不是同一張
          segs.emplace_back();
          segs[first].must = segs.back().must = true;
          off = 0;
          fit = std::max<uint64_t>(16, kShrSeg / row);
        }
        const uint32_t k = fit >= left ? left : (uint32_t) fit & ~15u;  // 傳輸專用的 queue 可能要求位置是幾個區塊的倍數
        VkBufferImageCopy r {};
        r.bufferOffset = off;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, l, 1};
        r.imageOffset = {0, (int32_t) (y * f.bh), 0};
        r.imageExtent = {w, std::min(k * f.bh, h - y * f.bh), 1};
        segs.back().p.push_back({item, r});
        segs.back().bytes = off + row * k;
        y += k;
      }
  }
}
// 兩眼分在兩張卡上、由這個裝置自己畫的：A 那張只有左眼是對的，不可以拿去蓋 B 的
bool shr_eye_split(const Img &im) {
  return im.shr_own && (im.mp_tag == 1 || im.mp_tag == 2 || im.mp_tag == 4 || im.mvs_eye == 1 || !im.rects.empty() || s1_is_eye_rt(im));
}
void shr_bar(bool on_b, VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp, VkImageLayout o, VkImageLayout n, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = sa;
  b.dstAccessMask = da;
  b.oldLayout = o;
  b.newLayout = n;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {asp, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
  own_disp(on_b).cmd_barrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

struct ShrWant {
  uint64_t key;
  VkImageLayout lay;       // 這一筆提交開始時在 A 上的 layout
  uint32_t batch;          // 最後讀它的是第幾批
  uint8_t fl;
  bool fresh, bare;        // B 上沒有內容；B 上連 layout 都還沒轉過（也沒有人寫過）
  bool data = false, must = false;
  VkDeviceSize size = 0;
};

// 收集這一筆提交裡 B 會讀的匯入影像，順便套用「這個裝置自己寫過」。照執行順序走
void shr_collect(ShrDev &d, std::vector<ShrWant> &p, uint32_t n, const VkSubmitInfo2 *si, uint64_t frame, uint64_t now) {
  for (uint32_t s = 0; s < n; s++)
    for (uint32_t i = 0; i < si[s].commandBufferInfoCount; i++) {
      const Cb *c = cb_of(si[s].pCommandBufferInfos[i].commandBuffer);
      if (!c) continue;
      for (auto &e : c->shr_rd) {
        auto it = g.images.find(e.first);
        if (it == g.images.end() || !it->second.ext || !it->second.b) continue;
        Img &im = it->second;
        if (e.second & kShrRead) {
          d.reads++;
          // 自己寫過之後別的裝置也可能再寫，看不到：只拷一次的不可以賭，除非就是同一筆提交裡前面寫的（shr_wns == now）
          const bool own = im.shr_wf && frame - im.shr_wf <= kShrOwnFrames && now - im.shr_wns < kShrOwnNs;
          if (own && (im.shr_wns == now || !(e.second & kShrCopySrc))) d.skip[kShrOwnWrite]++;
          else if (auto w = std::find_if(p.begin(), p.end(), [&](const ShrWant &x) { return x.key == e.first; }); w != p.end()) w->fl |= e.second, w->batch = s;
          else {
            const VkImageLayout l = im.sub_layout;
            p.push_back({e.first, l == VK_IMAGE_LAYOUT_UNDEFINED || l == VK_IMAGE_LAYOUT_PREINITIALIZED ? VK_IMAGE_LAYOUT_GENERAL : l, s, e.second, !im.shr_data, !im.shr_lay && !im.shr_own});
          }
        }
        if (e.second & (kShrOwnFull | kShrOwnPart)) im.shr_own = true;
        if (e.second & kShrOwnFull) im.shr_wf = frame, im.shr_wns = now, im.shr_data = im.shr_lay = true;
      }
    }
}

// 每幀額度：B 拖住遊戲（背壓等過 B）而且上一個視窗有搬東西就縮小，否則慢慢放大
void shr_budget(ShrDev &d, uint64_t frame, uint64_t now) {
  if (d.win_f == frame && now - d.win_t <= kShrWinNs) return;
  d.win_f = frame, d.win_t = now;
  const bool bp = g.s1b_bp_waits != d.bp_seen;
  d.bp_seen = g.s1b_bp_waits;
  if (bp && d.moved) d.cap = std::max(kShrCapMin, d.cap * 3 / 4);
  else d.cap = std::min(kShrCapMax, d.cap + (1 << 20));
  d.tok = std::min(d.cap, d.tok + d.cap);
  d.moved = false;
}

// 一段：錄兩張卡的 command buffer。clr＝只要清成透明黑的（只在第一段給）
bool shr_record(ShrDev &d, ShrJob &j, const ShrSeg &sg, const std::vector<ShrWant> &ws, const std::vector<size_t> &clr, uint32_t famb) {
  Disp &A = own_disp(false), &B = own_disp(true);
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if ((sg.bytes && A.begin_cb(j.cb_a, &bi) != VK_SUCCESS) || B.begin_cb(j.cb_b, &bi) != VK_SUCCESS) return j.fam_a = UINT32_MAX, false;  // 下次整組重建
  constexpr VkPipelineStageFlags kAll = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kXfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
  constexpr VkAccessFlags kRW = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  constexpr VkImageLayout kGen = VK_IMAGE_LAYOUT_GENERAL;
  if (sg.bytes) {  // 主機寫入在送出之後才發生，送出時的隱含相依不算數：自己補一個
    VkMemoryBarrier mb {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
    B.cmd_barrier(j.cb_b, VK_PIPELINE_STAGE_HOST_BIT, kXfer, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }
  j.keys.clear();
  std::vector<VkBufferImageCopy> rg;
  for (size_t i = 0; i < sg.p.size();) {
    const ShrWant &w = ws[sg.p[i].item];
    rg.clear();
    size_t e = i;
    for (; e < sg.p.size() && sg.p[e].item == sg.p[i].item; e++) rg.push_back(sg.p[e].r);
    i = e;
    auto it = g.images.find(w.key);
    if (it == g.images.end() || !it->second.b) continue;  // 等暫存時放過鎖；照規格不會發生
    const Img &im = it->second;
    if (j.keys.empty()) j.w0 = im.w, j.h0 = im.h;
    j.keys.push_back(w.key);
    const VkImage ia = as_h<VkImage>(w.key);
    const VkImageAspectFlags asp = VK_IMAGE_ASPECT_COLOR_BIT;
    const VkBufferImageCopy &r0 = rg[0];
    const bool head = !r0.imageSubresource.mipLevel && !r0.imageSubresource.baseArrayLayer && !r0.imageOffset.y;
    // B 的整張都會蓋掉，舊內容不要：這張的第一段從 UNDEFINED 開始，之後的段接著寫。每一段結束都停在應用程式以為的 layout
    shr_bar(true, j.cb_b, im.b, asp, head ? VK_IMAGE_LAYOUT_UNDEFINED : w.lay, kGen, kRW, VK_ACCESS_TRANSFER_WRITE_BIT, kAll, kXfer);
    B.cmd_b2i(j.cb_b, j.b.buf, im.b, kGen, (uint32_t) rg.size(), rg.data());
    shr_bar(true, j.cb_b, im.b, asp, kGen, w.lay, VK_ACCESS_TRANSFER_WRITE_BIT, kRW, kXfer, kAll);
    // 來源就地用 GENERAL 讀；別的 layout 先轉再轉回（DXVK 的共用影像一直是 GENERAL，碰不到）
    const VkImageLayout ar = w.lay == kGen ? kGen : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    shr_bar(false, j.cb_a, ia, asp, w.lay, ar, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, kAll, kXfer);
    A.cmd_i2b(j.cb_a, ia, ar, j.a.buf, (uint32_t) rg.size(), rg.data());
    shr_bar(false, j.cb_a, ia, asp, ar, w.lay, 0, ar == w.lay ? 0 : kRW, kXfer, kAll);
    if (head) d.copies++;
  }
  const bool can = famb < g.qprops_b.size() && (g.qprops_b[famb].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT));
  for (size_t k : clr) {
    auto it = g.images.find(ws[k].key);
    if (it == g.images.end() || !it->second.b) continue;
    Img &im = it->second;
    const VkImageAspectFlags asp = vs_aspect(im.format);
    const FmtInfo f = fmt_info(im.format, asp);
    shr_bar(true, j.cb_b, im.b, asp, VK_IMAGE_LAYOUT_UNDEFINED, kGen, kRW, VK_ACCESS_TRANSFER_WRITE_BIT, kAll, kXfer);
    if (can && (im.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) && asp == VK_IMAGE_ASPECT_COLOR_BIT && f.bytes && f.bw == 1 && f.bh == 1) {  // 壓縮、多平面、深度格式不能這樣清：只轉 layout
      const VkClearColorValue zero {};
      const VkImageSubresourceRange all {asp, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
      B.cmd_clear_color(j.cb_b, im.b, kGen, &zero, 1, &all);
      d.cleared++;
    }
    shr_bar(true, j.cb_b, im.b, asp, kGen, ws[k].lay, VK_ACCESS_TRANSFER_WRITE_BIT, kRW, kXfer, kAll);
    im.shr_lay = true;  // 只是清過，不算有內容：下一次讀再試著補
  }
  if (sg.bytes) {
    VkMemoryBarrier mb {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    A.cmd_barrier(j.cb_a, kXfer, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }
  if ((sg.bytes && A.end_cb(j.cb_a) != VK_SUCCESS) || B.end_cb(j.cb_b) != VK_SUCCESS) return j.fam_a = UINT32_MAX, false;
  return true;
}

// 把一段送到兩張卡。waits：應用程式的等待，由 A 的第一段帶走
bool shr_send(ShrDev &d, ShrJob &j, VkQueue queue, VkQueue qb, const std::vector<VkSemaphoreSubmitInfo> &waits, bool ext_wait) {
  if (b_fault_now() != BFault::None) return false;  // §DUAL-BFAIL：A 的讀出也不必送了
  j.ord = ++d.ord;
  if (j.bytes) {
    VkCommandBufferSubmitInfo ci {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    ci.commandBuffer = j.cb_a;
    VkSubmitInfo2 s {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    s.waitSemaphoreInfoCount = (uint32_t) waits.size();
    s.pWaitSemaphoreInfos = waits.empty() ? nullptr : waits.data();
    s.commandBufferInfoCount = 1;
    s.pCommandBufferInfos = &ci;
    if (const VkResult r = g.A.queue_submit2(queue, 1, &s, j.fa); r != VK_SUCCESS) {
      logfmt("[VIPLE-DUAL-SHARED] vkQueueSubmit2 for the readback failed on the first GPU: %d", (int) r);
      return false;
    }
    j.fa_used = true;
    j.val = ++d.val;
    j.t0 = now_ns();
    j.ext_wait = ext_wait;
    j.limit = ext_wait ? std::min(d.limit, kShrExtNs) : d.limit;
    j.done.store(false, std::memory_order_relaxed);
    {
      std::lock_guard lk(d.mu);
      d.q.push_back(&j);
    }
    d.cv.notify_one();
    d.bytes += j.bytes;
  }
  // B：自己一筆，應用程式那一筆之後在同一條 queue 上送，照提交順序排在後面
  VkCommandBufferSubmitInfo ci {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
  ci.commandBuffer = j.cb_b;
  VkSubmitInfo2 s {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  s.commandBufferInfoCount = 1;
  s.pCommandBufferInfos = &ci;
  std::vector<VkSemaphoreSubmitInfo> bw;
  VkSemaphoreSubmitInfo sig {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
  if (s1b_xqueue(qb, bw, sig)) {  // 別條 queue 上先送的可能還在讀這張影像
    s.signalSemaphoreInfoCount = 1;
    s.pSignalSemaphoreInfos = &sig;
  }
  if (j.bytes) {
    VkSemaphoreSubmitInfo x {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    x.semaphore = d.tl;
    x.value = j.val;
    x.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    bw.push_back(x);
  }
  s.waitSemaphoreInfoCount = (uint32_t) bw.size();
  s.pWaitSemaphoreInfos = bw.empty() ? nullptr : bw.data();
  if (const VkResult r = b_submit2(qb, s, j.fb, false); r != VK_SUCCESS) {  // §DUAL-BFAIL：旗標立起來，第一張卡接手
    logfmt("[VIPLE-DUAL-SHARED] vkQueueSubmit2 for the upload failed on the second GPU: %d", (int) r);
    return false;
  }
  return j.fb_used = true;
}

// 應用程式那一筆最後沒有送給 B（沒有東西可畫、送出失敗）：沒有 fence 代表補的那幾段，這裡直接等完，B 的影像之後才可以銷毀
void shr_orphan() {
  if (!g.shr || !g.shr->sent || g.b_failed || b_dead()) return;  // B 已經失敗：fence 可能永遠不會觸發
  for (auto &j : g.shr->job)
    if (j.fb_used) b_wait_fence(j.fb, VK_NULL_HANDLE, &j.done);
}

// 送出的最前面叫（layout 還沒套用、這一筆的狀態還沒開始建）：B 會讀到的匯入影像先補好。
// wait_first：s1b_wait_first 的結果。回傳前面幾批的等待已經由 A 的第一段帶走，呼叫端要從那幾批拿掉
uint32_t shr_sync(VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, bool wait_first) {
  shr_stat();
  if (g.split_off || g.b_failed || b_fault_now() != BFault::None) return shr_release_idle(), 0;  // 不再送 B：暫存還回去
  bool any = false;
  for (uint32_t s = 0; s < n && !any; s++)
    for (uint32_t i = 0; i < si[s].commandBufferInfoCount && !any; i++)
      if (const Cb *c = cb_of(si[s].pCommandBufferInfos[i].commandBuffer)) any = !c->shr_rd.empty();
  if (!any) return 0;
  ShrDev &d = shr_dev();
  d.sent = false;
  for (auto &j : d.job)
    if (j.failed.load(std::memory_order_acquire) && j.done.load(std::memory_order_acquire) && j.failed.exchange(false)) shr_undo(j);
  const uint64_t now = now_ns(), frame = g.present_calls + 1;
  shr_budget(d, frame, now);
  std::vector<ShrWant> ws;
  shr_collect(d, ws, n, si, frame, now);
  if (ws.empty()) return 0;
  Disp &A = own_disp(false), &B = own_disp(true);
  const VkQueue qb = s1b_map_queue(queue);
  if (!qb || !A.cmd_barrier || !A.cmd_i2b || !A.queue_submit2 || !B.cmd_barrier || !B.cmd_b2i || !B.cmd_clear_color || !B.queue_submit2 || !B.wait_fences) return 0;

  // 讀出排在整筆的最前面，所以讀它的那一批之前的等待都要搬過來。前面的批次會觸發東西時不可以搬：
  // 後面那個等待可能正是靠它才會被觸發，搬到前面 A 自己就卡死
  uint32_t mov = 0;
  for (bool sig = false; mov < n; mov++) {
    if (sig && si[mov].waitSemaphoreInfoCount) break;
    sig = sig || si[mov].signalSemaphoreInfoCount;
  }
  bool order = false;
  if (d.ext_to.load(std::memory_order_relaxed) < kShrExtMax) d.ext_next = d.ext_gap = 0;
  else if (wait_first) {
    if (!d.ext_next) d.ext_gap = kShrExtRetryNs, d.ext_next = now + d.ext_gap, order = true;
    else if (now < d.ext_next) order = true;
    else d.ext_gap = std::min(d.ext_gap * 2, kShrExtRetryNs * 32), d.ext_next = now + d.ext_gap;
  }
  for (uint32_t s = 0; s < n; s++)
    for (auto *x = (const VkBaseInStructure *) si[s].pNext; x; x = x->pNext)
      if ((int) x->sType == 1000075000) order = true;  // VkWin32KeyedMutexAcquireReleaseInfoKHR：取得鎖之前不可以讀

  std::sort(ws.begin(), ws.end(), [](const ShrWant &a, const ShrWant &b) {  // 搬不完時最久沒補的先
    return g.images.find(a.key)->second.shr_ns < g.images.find(b.key)->second.shr_ns;
  });
  std::vector<size_t> clr;
  uint32_t batches = 0;
  for (size_t k = 0; k < ws.size(); k++) {
    ShrWant &w = ws[k];
    Img &im = g.images.find(w.key)->second;
    const bool steady = im.shr_rf && frame - im.shr_rf <= 2;  // 連續每幀在讀：這次沒補到，下一幀還有機會
    im.shr_rf = frame;
    if (shr_eye_split(im)) {
      d.skip[kShrEyeSplit]++;
      continue;
    }
    w.size = shr_size(im);
    w.must = w.fresh || !steady || (w.fl & kShrCopySrc);
    int why = -1;
    if (!w.size) why = kShrFormat;
    else if (!w.fresh && !(w.fl & kShrCopySrc) && im.shr_f == frame && now - im.shr_ns < kShrDupNs) {
      d.skip[kShrDup]++;
      continue;
    } else if (order || w.batch >= mov) why = kShrOrder;
    else if (!w.must && d.tok <= 0) why = kShrBudget;
    else if (!shr_ready(d)) why = kShrError;
    if (why < 0) {
      w.data = true;
      d.tok = std::max(d.tok - (int64_t) w.size, -2 * d.cap);
      batches = std::max(batches, w.batch + 1);
      continue;
    }
    d.skip[why]++;
    if (w.bare) clr.push_back(k);
    if (d.why_logs++ < 12)
      logfmt("[VIPLE-DUAL-SHARED] not copied: image %llx %ux%u fmt=%d samples=%d reason=%s%s", (unsigned long long) w.key, im.w, im.h, (int) im.format, (int) im.samples, kShrSkipName[why],
        w.fresh ? (w.bare ? " (transparent black on the second GPU)" : "") : " (the second GPU keeps its last content)");
  }
  std::vector<ShrSeg> segs;
  for (int pass = 0; pass < 2; pass++)  // 一定要搬的排前面
    for (size_t k = 0; k < ws.size(); k++)
      if (ws[k].data && ws[k].must == (pass == 0)) shr_pack(segs, k, g.images.find(ws[k].key)->second, ws[k].size, ws[k].must);
  if (segs.empty() && clr.empty()) return 0;
  if (segs.empty()) segs.emplace_back().must = true;

  std::vector<VkSemaphoreSubmitInfo> waits;
  for (uint32_t s = 0; s < batches; s++)
    for (uint32_t i = 0; si[s].pWaitSemaphoreInfos && i < si[s].waitSemaphoreInfoCount; i++) {
      waits.push_back(si[s].pWaitSemaphoreInfos[i]);
      waits.back().stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    }
  const uint32_t fam = g.qfam_of.count(K(queue)) ? g.qfam_of[K(queue)] : g.qfam_a, famb = map_fam_b(fam);
  uint32_t taken = 0;
  for (size_t q = 0; q < segs.size(); q++) {
    ShrSeg &sg = segs[q];
    int why = kShrError;
    ShrJob *j = shr_job_get(d, sg.bytes, sg.must, why);
    if (j && !shr_job_cmds(*j, fam, famb)) j = nullptr, why = kShrError;
    if (j) j->bytes = sg.bytes;
    if (j && !shr_record(d, *j, sg, ws, q ? std::vector<size_t> {} : clr, famb)) j = nullptr, why = kShrError;
    const bool ok = j && shr_send(d, *j, queue, qb, taken ? std::vector<VkSemaphoreSubmitInfo> {} : waits, wait_first);
    if (j && j->fa_used) taken = batches;
    d.sent = d.sent || (j && j->fb_used);
    for (size_t i = 0; i < sg.p.size(); i++) {
      if (i && sg.p[i].item == sg.p[i - 1].item) continue;
      auto it = g.images.find(ws[sg.p[i].item].key);
      if (it == g.images.end()) continue;
      Img &im = it->second;
      if (ok) im.shr_data = im.shr_lay = true, im.shr_f = frame, im.shr_ns = now;
      else d.skip[why]++;
    }
    if (ok) {
      d.moved = d.moved || sg.bytes;
      if (!d.first && sg.bytes) {
        d.first = true;
        logfmt("[VIPLE-DUAL-SHARED] enabled: dev#%d reads images imported from another device; the second GPU gets their content through host memory (%.1f MB in %zu part(s) in the first submit)", g.devno, (double) sg.bytes / 1e6, segs.size());
      }
      continue;
    }
    if (!sg.must && !g.b_failed) continue;  // 只是這次沒有空的暫存：沿用舊內容
    // 一定要補的搬不了：後面的也不用試。這幾張（可能只補了一部分）下一次讀再補
    for (size_t r = q; r < segs.size(); r++)
      for (auto &x : segs[r].p)
        if (auto it = g.images.find(ws[x.item].key); it != g.images.end()) it->second.shr_data = false, it->second.shr_f = it->second.shr_ns = 0;
    if (d.why_logs++ < 24) logfmt("[VIPLE-DUAL-SHARED] part %zu of %zu not copied: reason=%s", q + 1, segs.size(), kShrSkipName[why]);
    break;
  }
  return taken;
}
