// SPDX-License-Identifier: GPL-3.0-only
// 第 1b／1c 階段（VIPLE_MIRROR_OUT=local）：主機可見記憶體的讀回語意＋第二張卡非同步＋背壓。
// 這個檔在 viple_layer.cpp 的匿名命名空間裡、viple_layer_s1.inc 之後被引入；屬主表在 viple_layer_own.inc。
//
// 主機記憶體（第 1c 階段重做）：
//   (1) 應用程式第一次 Map 時，A 與 B 那塊記憶體整塊映射，一直留到 vkFreeMemory；應用程式拿到的是 CPU 影子 shadow
//       （整塊記憶體的大小），另有一份 last＝兩張卡已知的內容。應用程式的 Map／Unmap 只改「看得到的範圍」。
//       這樣不論應用程式在提交時有沒有映射，讀回都落得進影子。
//   (2) 提交（Flush／Unmap）時先上傳，再登記這一筆的 GPU 寫入：GPU 在同一筆提交裡先讀 CPU 剛寫的資料、
//       再寫回同一段，讀到的一定是新資料。
//   (3) 上傳只送 CPU 改過的位元組。那 4 KiB 裡有 GPU 寫過的資料時逐位元組比對，
//       剛讀回的像素不會被一起寫進另一張卡（否則就是經主機跨卡）。
//       先把影子抄進 last、再從 last 寫進兩張卡：別的執行緒同時在改影子時，兩張卡與 last 仍然一致，不會漏送。
//   (4) 錄製時記下每條 command buffer 對 buffer 的寫入（copy／image→buffer／query 結果／fill／update），
//       提交時依序套用到屬主表，資料屬於哪張卡會沿中間的 buffer 傳下去。
//       A 做完 → 影子從 A 拿屬於 A 或兩邊都有的段；屬於 B 的段等 B 做完同一筆提交，從 B 的映射拿。
//   (5) 寫進 B 的 CPU 資料，先等 B 做完「應用程式已經確認 A 做完的那些提交」（上傳區依 A 的 fence 重用）。
//   限制：CPU 把「只屬於一張卡」的讀回區重寫成一模一樣的內容時比對不出來，另一張卡不會收到
//   （要頁面寫入追蹤才分得出來）；shader 直接寫主機可見記憶體（storage buffer）不在屬主表裡，只有 HOST_CACHED 的記憶體在 Map 時從 A 重讀。
//
// 非同步（預設；VIPLE_MIRROR_BSYNC=1 退回同步）：
//   應用程式的 fence／semaphore 只由 A 觸發；每筆提交在 A、B 各掛 layer 自己的 fence；
//   B 的影子 command buffer 等 B 的 fence 才回收；A 的 present 前若 B 落後超過 2 幀就在 CPU 上等。
//   擷取：present 時兩張卡各送一條拷貝，不在 present 裡等；兩條背景執行緒各自等自己那張卡的 fence，
//   記下完成時刻，兩眼都好才送 FrameMsg（兩眼就緒時間差因此量得到兩眼繪圖的差）。
//
// 多執行緒：全部狀態由 g.mu 保護。放掉 g.mu 去等 fence 的地方一律先把那筆提交 pin 住（S1bSub::pin），
// s1b_poll 不會回收被 pin 的提交，fence 不會在等待中被重設、放回池子。


// 統計
// B 的 queue 之間：應用程式的 semaphore 不鏡像到 B，跨 queue 的先後用 layer 自己的 timeline 維持（等於提交順序）
// 每一幀的時間點（診斷用；和接收端的 slot_trace.csv 同一個時鐘，可以對起來看那張卡當時在不在畫圖）
// 擷取背景執行緒

bool s1b_bsync() {
  if (g.s1b_mode < 0) {
    const char *e = vcfg("VIPLE_MIRROR_BSYNC");
    g.s1b_mode = (e && e[0] == '1') ? 1 : 0;
    logfmt("第 1b 階段：B %s（VIPLE_MIRROR_BSYNC=%s）", g.s1b_mode ? "同步（每筆提交等 A 與 B）" : "非同步＋落後 2 幀背壓", e ? e : "");
  }
  return g.s1b_mode == 1;
}

void s1b_env() {
  if (g.s1b_env_done) return;
  g.s1b_env_done = true;
  {
    const char *rbe = vcfg("VIPLE_MIRROR_RB_GPU");
    g.rb_gpu_on = !(rbe && rbe[0] == '0');
    const char *cme = vcfg("VIPLE_MIRROR_CMP_OUT");
    g.cmp_out_on = !(cme && cme[0] == '0');
    logfmt("§DUAL-READBACK：GPU 抄回=%s（VIPLE_MIRROR_RB_GPU=%s）、鎖外比對=%s（VIPLE_MIRROR_CMP_OUT=%s）", g.rb_gpu_on ? "開" : "關", rbe ? rbe : "",
      g.cmp_out_on ? "開" : "關", cme ? cme : "");
  }
  if (mp_mode() == 2 && !g.split_off) {
    g.split_off = true;
    g.split_off_why = "VIPLE_MIRROR_MP=probe";
    cap_status_deactivate();  // §VR-CAP-WAIT：單卡直通，不等
    logf("多 pass 立體只記錄：這個裝置單卡直通（所有 draw 只在第一張卡），不擷取");
  }
  const char *ce = vcfg("VIPLE_MIRROR_CSEYE");
  g.cseye = ce && ce[0] == '1';
  if (g.cseye) logf("compute 後處理分眼：開");
  const char *np = vcfg("VIPLE_MIRROR_NOPRESENT");
  g.s1b_nopresent = np && np[0] == '1';
  const char *er = vcfg("VIPLE_MIRROR_EYE_RT");
  if (er && er[0] && g.eye_rt_w == 0) {
    unsigned w = 0, h = 0;
    if (sscanf(er, "%ux%u", &w, &h) == 2 && w && h) {
      g.eye_rt_w = w;
      g.eye_rt_h = h;
      logfmt("眼睛 RT 尺寸由 VIPLE_MIRROR_EYE_RT 預設為 %ux%u", w, h);
    }
  }
  if (const char *x = vcfg("VIPLE_MIRROR_EYE_RT_EXTRA")) {
    unsigned w = 0, h = 0;
    int n = 0;
    while (sscanf(x, "%ux%u%n", &w, &h, &n) == 2 && w && h) {
      g.eye_extra.push_back({w, h});
      logfmt("另外也當成眼睛 RT 的尺寸：%ux%u", w, h);
      x += n;
      if (*x == ',') x++;
    }
  }
  if (g.s1b_nopresent) logf("不 present 模式：每筆含繪圖的提交後當成一次 present（擷取、背壓、tick 都在這裡）");
}

// ---------------------------------------------------------------- 錄製：GPU 對 buffer 的寫入

void s1b_note_buf(VkBuffer b, VkDeviceSize sz, VkBufferUsageFlags use) {
  g.s1b_bufsz[K(b)] = sz;
  g.s1b_bufuse[K(b)] = use;
}
void s1b_note_bind(VkBuffer b, VkDeviceMemory m, VkDeviceSize off) { g.s1b_bind[K(b)] = {K(m), off}; }
void s1b_forget_buf(VkBuffer b) {
  g.s1b_bind.erase(K(b));
  g.s1b_bufsz.erase(K(b));
  g.s1b_bufuse.erase(K(b));
}
void s1b_forget_cbs(uint32_t n, const VkCommandBuffer *cbs) {
  for (uint32_t i = 0; cbs && i < n; i++) g.s1b_cbw.erase(K(cbs[i]));
}
void s1b_cb_reset(VkCommandBuffer cb) {
  auto it = g.s1b_cbw.find(K(cb));
  if (it != g.s1b_cbw.end()) it->second.clear();
}

void s1b_add(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize sz, uint8_t owner) {
  if (!g.out_local || !dst || sz == 0) return;
  auto bi = g.s1b_bind.find(K(dst));
  if (bi == g.s1b_bind.end()) return;
  if (sz == VK_WHOLE_SIZE) {
    auto si = g.s1b_bufsz.find(K(dst));
    sz = (si != g.s1b_bufsz.end() && si->second > off) ? si->second - off : 0;
    if (!sz) return;
  }
  g.s1b_cbw[K(cb)].push_back({false, owner, bi->second.mem, bi->second.off + off, sz, 0, 0, K(dst)});
}
void s1b_add_copy(VkCommandBuffer cb, VkBuffer src, VkDeviceSize soff, VkBuffer dst, VkDeviceSize doff, VkDeviceSize sz) {
  if (!g.out_local || !dst || sz == 0) return;
  auto di = g.s1b_bind.find(K(dst));
  if (di == g.s1b_bind.end()) return;
  auto si = g.s1b_bind.find(K(src));
  if (si == g.s1b_bind.end()) {
    g.s1b_cbw[K(cb)].push_back({false, OWN_BOTH, di->second.mem, di->second.off + doff, sz, 0, 0, K(dst)});
    return;
  }
  g.s1b_cbw[K(cb)].push_back({true, OWN_BOTH, di->second.mem, di->second.off + doff, sz, si->second.mem, si->second.off + soff, K(dst)});
}

void s1b_note_copy_buf(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *r) {
  for (uint32_t i = 0; r && i < n; i++) s1b_add_copy(cb, src, r[i].srcOffset, dst, r[i].dstOffset, r[i].size);
}
void s1b_note_copy_buf2(VkCommandBuffer cb, const VkCopyBufferInfo2 *info) {
  if (!info) return;
  for (uint32_t i = 0; info->pRegions && i < info->regionCount; i++) s1b_add_copy(cb, info->srcBuffer, info->pRegions[i].srcOffset, info->dstBuffer, info->pRegions[i].dstOffset, info->pRegions[i].size);
}

#include "viple_layer_img.inc"

void s1b_note_i2b(VkCommandBuffer cb, VkImage src, VkBuffer dst, uint32_t n, const VkBufferImageCopy *r) {
  for (uint32_t i = 0; r && i < n; i++)
    s1b_note_i2b_one(cb, src, dst, r[i].bufferOffset, r[i].bufferRowLength, r[i].bufferImageHeight, r[i].imageOffset, r[i].imageExtent, r[i].imageSubresource);
}
void s1b_note_i2b2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *info) {
  if (!info) return;
  for (uint32_t i = 0; info->pRegions && i < info->regionCount; i++) {
    const VkBufferImageCopy2 &r = info->pRegions[i];
    s1b_note_i2b_one(cb, info->srcImage, info->dstBuffer, r.bufferOffset, r.bufferRowLength, r.bufferImageHeight, r.imageOffset, r.imageExtent, r.imageSubresource);
  }
}

// 提交時依序套用一條 command buffer 的寫入；寫進主機可見記憶體的範圍記進 sub.ranges。
void s1b_apply(S1bSub &sub, const std::vector<S1bOp> &ops) {
  std::vector<std::pair<std::pair<uint64_t, uint64_t>, uint8_t>> segs;
  for (auto &op : ops) {
    auto mi = g.mems.find(op.mem);
    bool host = mi != g.mems.end() && mi->second.host;
    const OwnMap *sm = op.copy ? own_find(op.smem) : nullptr;
    const OwnMap *dm0 = own_find(op.mem);
    uint8_t plain = host ? OWN_BOTH : OWN_CPU;  // 不是主機可見的記憶體只需要記單邊的段
    if (!op.copy || !sm || sm->empty()) {
      uint8_t o = op.copy ? (uint8_t) OWN_BOTH : op.owner;
      if (o == OWN_BOTH) o = plain;
      if (o != OWN_CPU || (dm0 && !dm0->empty())) own_set(g.own[op.mem], op.off, op.off + op.size, o);
    } else {
      segs.clear();
      own_each(sm, op.soff, op.soff + op.size, [&](uint64_t a, uint64_t b, uint8_t o) { segs.push_back({{a, b}, o}); });
      OwnMap &dm = g.own[op.mem];
      for (auto &s : segs) {
        uint8_t o = (s.second == OWN_A || s.second == OWN_B) ? s.second : plain;
        own_set(dm, op.off + (s.first.first - op.soff), op.off + (s.first.second - op.soff), o);
      }
    }
    if (host) {
      if (!sub.ranges.empty() && sub.ranges.back().mem == op.mem && sub.ranges.back().buf == op.buf &&
          sub.ranges.back().off + sub.ranges.back().size == op.off) sub.ranges.back().size += op.size;
      else sub.ranges.push_back({op.mem, op.off, op.size, op.buf});
    }
  }
}

// ---------------------------------------------------------------- fence 池

VkFence s1b_fence_get(bool on_b) {
  auto &pool = g.s1b_fpool[on_b ? 1 : 0];
  if (!pool.empty()) {
    VkFence f = pool.back();
    pool.pop_back();
    return f;
  }
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence f = VK_NULL_HANDLE;
  if (!d.create_fence || d.create_fence(dev, &fi, nullptr, &f) != VK_SUCCESS) return VK_NULL_HANDLE;
  return f;
}
void s1b_fence_put(bool on_b, VkFence f) {
  if (!f) return;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (d.reset_fences) d.reset_fences(dev, 1, &f);
  g.s1b_fpool[on_b ? 1 : 0].push_back(f);
}

// ---------------------------------------------------------------- 讀回

void s1b_inval(const Mem &m, bool on_b) {
  if (m.coherent) return;
  if (on_b) upload_wait_all();  // §UPLOAD-PAR：B 的 invalidate／之後讀映射之前等拷貝做完
  VkMappedMemoryRange mr {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  mr.memory = on_b ? m.b : as_h<VkDeviceMemory>(m.key);
  mr.offset = 0;
  mr.size = VK_WHOLE_SIZE;
  if (on_b && g.s1b_inval_b) g.s1b_inval_b(g.dev_b, 1, &mr);
  if (!on_b && g.s1b_inval_a) g.s1b_inval_a(devA(), 1, &mr);
}

// 從一張卡的映射（或 §DUAL-READBACK 的 GPU 抄回暫存）抄一段進影子。應用程式已經改過、還沒上傳的位元組不蓋掉。
// base／base_off：base 指向記憶體位移 base_off 的位元組（CPU 讀映射時省略，用 ptr_a／ptr_b）；from_stage＝來源是 HOST_CACHED 的暫存。
void s1b_pull(Mem &m, uint64_t lo, uint64_t hi, bool on_b, const uint8_t *base = nullptr, uint64_t base_off = 0, bool from_stage = false) {
  upload_wait_range(m.last, lo, hi);  // §UPLOAD-PAR：讀回要改到 last 的這段，先等第二張卡的拷貝做完
  // §DUAL-READBACK 工作 2：鎖外比對正在讀影子／last 時，寫入要跟它互斥（只有 prescan_busy > 0 才拿，平常零成本）
  std::unique_lock<std::mutex> snap_lk(g.rb_snap_mu, std::defer_lock);
  if (g.prescan_busy.load(std::memory_order_acquire) > 0) snap_lk.lock();
  const uint8_t *src = base ? base : (const uint8_t *) (on_b ? m.ptr_b : m.ptr_a);
  const uint64_t soff = base ? base_off : 0;
  auto *sh = (uint8_t *) m.shadow, *ls = (uint8_t *) m.last;
  const uint64_t t0 = now_ns();
  struct PullTime {
    uint64_t t0;
    ~PullTime() { g.up.pull_ns += now_ns() - t0; }
  } pull_time {t0};
  if (!from_stage) (m.cached ? g.up.pull_cached : g.up.pull_wc) += hi > lo ? hi - lo : 0;
  if (!from_stage && !m.cached && wc_read_on()) {
    // §WC-READ：這種記憶體 CPU 直接讀很慢。每個位元組只讀一次：先用串流讀進暫存，再跟 last 比、寫進影子
    alignas(64) uint8_t tmp[16384];
    for (uint64_t a = lo; a < hi;) {
      const uint64_t b = std::min(hi, (a / sizeof tmp + 1) * sizeof tmp);
      const size_t n = (size_t) (b - a);
      viple_dual_wc::read(tmp, src + a, n);
      viple_dual_rb::fuse_block(sh + a, ls + a, tmp, n, &g.s1b_kept);
      a = b;
    }
    return;
  }
  for (uint64_t a = lo; a < hi;) {
    uint64_t b = std::min(hi, (a / 65536 + 1) * 65536);
    size_t n = (size_t) (b - a);
    viple_dual_rb::fuse_block(sh + a, ls + a, src + (a - soff), n, &g.s1b_kept);
    a = b;
  }
}

void s1b_rb_fb(viple_dual_rb::Fallback f, uint64_t n = 1) {
  const size_t i = static_cast<size_t>(f);
  if (i < static_cast<size_t>(viple_dual_rb::Fallback::Count)) g.up.rb_fb_n[i] += n;
}
void s1b_rb_release_gpu(S1bSub &s, bool on_b) {
  if (s.rb_res[on_b]) {
    g.rb_stage[on_b].ring.release(s.seq);
    s.rb_res[on_b] = false;
  }
  s.stage[on_b].clear();
}
// 這塊記憶體有沒有還沒讀回的暫存
bool s1b_rb_pending(uint64_t mem) {
  for (auto &s : g.s1b_subs)
    for (auto &v : s.stage)
      for (auto &p : v)
        if (p.mem == mem) return true;
  return false;
}
// [lo,hi) 剛被 CPU 改寫進兩張卡：還沒讀回的暫存對這段都過期了
void s1b_rb_stale(uint64_t mem, uint64_t lo, uint64_t hi) {
  for (auto &s : g.s1b_subs)
    for (auto &v : s.stage) viple_dual_rb::cut_pieces(v, mem, lo, hi);
}
void s1b_rb_abort_gpu(bool on_b) {
  for (auto &s : g.s1b_subs) {
    s.rb_res[on_b] = false;
    s.stage[on_b].clear();
    s.rb_cb[on_b] = VK_NULL_HANDLE;
  }
  g.rb_stage[on_b].ring.reset();
}
void s1b_rb_stage_inval(bool on_b, int slot) {
  if (slot < 0 || slot >= (int) viple_dual_rb::kSlotCount) return;
  RbStageSlot &sl = g.rb_stage[on_b].slot[slot];
  if (!sl.ptr || sl.coherent || !sl.mem) return;
  VkMappedMemoryRange mr {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  mr.memory = sl.mem;
  mr.offset = 0;
  mr.size = VK_WHOLE_SIZE;
  if (on_b) {
    if (g.B.inval_mem) g.B.inval_mem(g.dev_b, 1, &mr);
  } else {
    if (!g.s1b_inval_a && g.next_gdpa && devA()) g.s1b_inval_a = (PFN_vkInvalidateMappedMemoryRanges) g.next_gdpa(devA(), "vkInvalidateMappedMemoryRanges");
    if (g.s1b_inval_a) g.s1b_inval_a(devA(), 1, &mr);
  }
}

void s1b_sync_range(const S1bSub &s, const S1bRange &r, bool on_b) {
  auto it = g.mems.find(r.mem);
  if (it == g.mems.end()) return;
  Mem &m = it->second;
  if (!m.shadow || !m.last || !m.ptr_a || !m.ptr_b) return;  // 從來沒 Map 過：第一次 Map 時依屬主表初始化
  uint64_t lo = r.off, hi = std::min<uint64_t>(r.off + r.size, m.size_a);
  if (lo >= hi) return;
  bool inv = false;
  own_each(own_find(r.mem), lo, hi, [&](uint64_t a, uint64_t b, uint8_t o) {
    // 屬主以「現在」為準：後面的提交已經把這段改成另一張卡的，就由那一筆來讀
    if ((o == OWN_B) != on_b) return;
    if (!inv) inv = true, s1b_inval(m, on_b);
    {
      const uint64_t x = a, y = b;
      uint64_t cur = x;
      for (const auto &pc : s.stage[on_b]) {
        if (pc.mem != r.mem || pc.slot < 0) continue;
        const uint64_t ps = pc.off, pe = pc.off + pc.size;
        if (pe <= cur) continue;
        if (ps >= y) break;
        if (ps > cur) {
          const uint64_t ge = std::min(y, ps);
          s1b_pull(m, cur, ge, on_b);
          if (!m.cached) g.up.rb_cpu_bytes += ge - cur;
          cur = ge;
          if (cur >= y) break;
        }
        if (ps <= cur && pe > cur) {
          const uint64_t end = std::min(y, pe);
          RbStageSlot &sl = g.rb_stage[on_b].slot[pc.slot];
          if (sl.ptr) {
            s1b_rb_stage_inval(on_b, pc.slot);
            const uint8_t *base = (const uint8_t *) sl.ptr + pc.slot_off + (cur - pc.off);
            s1b_pull(m, cur, end, on_b, base, cur, true);
            g.up.rb_gpu_bytes += end - cur;
          } else {
            s1b_pull(m, cur, end, on_b);  // 不該發生；不可漏讀
            if (!m.cached) g.up.rb_cpu_bytes += end - cur;
          }
          cur = end;
          if (cur >= y) break;
        }
      }
      if (cur < y) {
        s1b_pull(m, cur, y, on_b);
        if (!m.cached) g.up.rb_cpu_bytes += y - cur;
      }
      // 比較早的送出如果還沒讀回，它的暫存對這段已經是舊內容：切掉，輪到它時改讀映射的現值
      for (auto &o2 : g.s1b_subs) {
        if (o2.seq >= s.seq) break;
        viple_dual_rb::cut_pieces(o2.stage[on_b], r.mem, x, y);
      }
      if (on_b) g.s1b_rb_b += y - x, g.s1b_rb_b_ranges++;
      else g.s1b_rb_a += y - x;
      g.s1b_rb_ranges++;
    }
  });
}

void s1b_retire_slots(S1bSub &s) {
  for (auto &sl : s.slots) {
    auto it = g.cbs.find(sl.first);
    if (it == g.cbs.end()) continue;
    Cb &c = it->second;
    if (sl.second < 0 || sl.second >= c.ring_n || c.ring_st[sl.second] != 4) continue;
    if (c.ring_ref[sl.second]) c.ring_ref[sl.second]--;
    if (!c.ring_ref[sl.second]) c.ring_st[sl.second] = 0;
  }
  s.slots.clear();
}

void s2b_recycle();
void s2b_finish_copies(S1bSub &s);
void s2b_submit_ops(S1bSub &sub, Cb *c);
void s2b_resend(Cb *c);
// 查完成、讀回、回收（不等待）。會刪掉佇列開頭做完的提交：走訪 g.s1b_subs 的途中不可以呼叫。
void s1b_run_dead() {
  if (g.s1b_dead.empty() || g.b_gone) return;
  uint64_t lim = UINT64_MAX;  // 最舊一筆 B 還沒做完的提交
  for (auto &s : g.s1b_subs)
    if (!s.b_done) {
      lim = s.seq;
      break;
    }
  while (!g.s1b_dead.empty() && g.s1b_dead.front().seq < lim && bq_passed(g.s1b_dead.front().pos)) {
    auto f = std::move(g.s1b_dead.front().f);
    g.s1b_dead.pop_front();
    f();
  }
}

void s1b_poll() {
  if (b_dead()) b_cut();  // §DUAL-BFAIL：拿得到外層鎖的第一個地方就切斷
  for (auto &s : g.s1b_subs) {
    if (!s.sent) continue;
    if (!s.a_done) {
      if (!s.fa) s.a_done = true;
      else if (g.A.fence_status && g.A.fence_status(devA(), s.fa) == VK_SUCCESS) s.a_done = true;
    }
    if (s.a_done && !s.rp_a.empty()) rptime_enqueue_done(0, s.frame, s.rp_a);
    if (!s.b_done) {
      if (!s.fb) s.b_done = true;
      else if (g.B.fence_status) {
        const VkResult r = g.B.fence_status(g.dev_b, s.fb);
        if (r == VK_SUCCESS) s.b_done = true;
        else if (r != VK_NOT_READY) b_fault_raise_result("vkGetFenceStatus", r);  // 不處理的話這一筆永遠「還沒好」；下一次 poll 切斷
      }
      if (s.b_done) s1b_retire_slots(s);
    }
    if (s.b_done && !s.rp_b.empty()) rptime_enqueue_done(1, s.frame, s.rp_b);
    if (s.a_done && !s.a_synced) {
      for (auto &r : s.ranges) s1b_sync_range(s, r, false);
      s.a_synced = true;
      s1b_rb_release_gpu(s, false);  // §DUAL-READBACK：送出做完、讀完才回收 A 的暫存槽
    }
    if (s.b_done && !s.b_synced) {
      if (s.has_b_ranges)
        for (auto &r : s.ranges) s1b_sync_range(s, r, true);
      s.b_synced = true;
      s1b_rb_release_gpu(s, true);
    }
    if (s.a_synced && s.b_synced && !s.qcopies.empty()) s2b_finish_copies(s);
  }
  s2b_recycle();
  while (!g.s1b_subs.empty()) {
    S1bSub &f = g.s1b_subs.front();
    if (f.pin || !(f.a_done && f.b_done && f.a_synced && f.b_synced)) break;
    s1b_rb_release_gpu(f, false);
    s1b_rb_release_gpu(f, true);
    s1b_fence_put(false, f.fa);
    s1b_fence_put(true, f.fb);
    g.s1b_subs.pop_front();
  }
  s1b_run_dead();
  if (rptime_cfg()) rptime_poll(false);
}

// 呼叫端一直持有 g.mu。照順序從最舊的一筆等起：B 有沒有進度是一筆一筆算的（b_wait_fence），直接等後面那一筆會把前面排隊的時間也算進去
bool s1b_wait_fb(VkFence f, const char *why) {
  VkResult r = VK_SUCCESS;
  bool hit_f = false;
  for (auto &s : g.s1b_subs) {
    if (s.b_done || !s.fb) continue;
    r = b_wait_fence(s.fb, s.fa);
    hit_f = s.fb == f;
    if (r != VK_SUCCESS || hit_f) break;
  }
  if (r == VK_SUCCESS && !hit_f) r = b_wait_fence(f, VK_NULL_HANDLE);
  if (r == VK_SUCCESS) return true;
  g.s1b_wait_to++;
  if (g.s1b_wait_to <= 8) logfmt("等 B 失敗（%s）%d", why, (int) r);
  return false;
}

enum { WB_ALL, WB_SEEN, WB_SEEN_RB };
bool s1b_wb_match(const S1bSub &s, int which) {
  if (s.b_done || !s.fb) return false;
  if (which == WB_ALL) return true;
  return s.seen && (which == WB_SEEN || s.has_b_ranges);
}
// 最舊一筆 B 還沒做完的：放掉鎖等它（深度 1）。沒有就回 VK_SUCCESS
VkResult s1b_wait_oldest_unlocked() {
  S1bSub *o = nullptr;
  for (auto &s : g.s1b_subs)
    if (!s.b_done && s.fb) {
      o = &s;
      break;
    }
  if (!o) return VK_SUCCESS;
  const VkFence f = o->fb, fa = o->fa;
  o->pin++;  // 放掉鎖之後別的執行緒會呼叫 s1b_poll：這筆不可以被回收，fence 才不會在等待中被重設
  const bool inner = g.mu.has_inner;
  g.mu.unlock();
  const VkResult r = b_wait_fence(f, fa);
  if (inner) g.mu.lock();
  else g.mu.lock_outer();
  o->pin--;  // deque 只在兩端增刪，被 pin 的元素不會搬動也不會刪掉，指標仍有效
  s1b_poll();
  return r;
}
// 等 B 做完：全部／應用程式已確認 A 做完的／其中帶有「屬於 B 的讀回」的。全程持有 g.mu，走訪途中佇列不會變。
void s1b_wait_b(int which, std::vector<double> *ms) {
  TwWait _tw(TwKind::WaitB, tw_table());  // §THREAD-WAIT（內層）：等第二張卡做完已送出的提交
  uint64_t t0 = now_ns();
  VkFence last = VK_NULL_HANDLE;
  for (auto &s : g.s1b_subs)
    if (s1b_wb_match(s, which)) last = s.fb;
  if (last) s1b_wait_fb(last, "已確認的提交");  // 從最舊的依序等到它，前面的都包含在內
  if (last && ms) keep_recent(*ms, (now_ns() - t0) / 1e6);
  s1b_poll();
}

void s1b_pt_add(S1bPts &v, uint64_t q, uint64_t seq) {
  if (!seq) return;
  for (auto &p : v)
    if (p.q == q) {
      p.seq = std::max(p.seq, seq);
      return;
    }
  v.push_back({q, seq});
}

// 應用程式確認了 need 代表的提交在 A 做完。
void s1b_observe(S1bPts need) {
  if (need.empty()) {
    s1b_poll();
    return;
  }
  // 由新到舊走一遍就夠：相依的提交一定比較早送出
  for (auto it = g.s1b_subs.rbegin(); it != g.s1b_subs.rend(); ++it) {
    S1bSub &s = *it;
    bool m = false;
    for (auto &p : need)
      if (p.q == s.q && s.seq <= p.seq) m = true;
    if (!m) continue;
    if (!s.seen) {
      s.seen = true;
      // 應用程式看到 semaphore 觸發時，同一筆提交的 fence 可能還差一點點才觸發。GPU 已經做完，這裡等到它觸發，
      // 否則 s1b_poll 會以為還沒做完而不讀回，應用程式就讀到舊資料（壓力測試 15.7 萬筆遇到 1 次）。
      if (!s.a_done && s.fa && g.A.fence_status && g.A.fence_status(devA(), s.fa) != VK_SUCCESS) {
        g.s1b_fa_waits++;
        if (g.A.wait_fences) g.A.wait_fences(devA(), 1, &s.fa, VK_TRUE, split_wait_ns());
      }
    }
    for (auto &d : s.deps) s1b_pt_add(need, d.q, d.seq);
  }
  s1b_poll();
  // 其中屬於 B 的讀回要等 B 做完同一筆提交才交給應用程式。等的時候放掉鎖，錄製與送出才不會跟著停。
  for (int guard = 0; guard < 4096; guard++) {
    bool any = false;
    for (auto &s : g.s1b_subs) any = any || s1b_wb_match(s, WB_SEEN_RB);
    if (!any) break;
    if (!guard) g.s1b_rb_b_waits++;
    if (g.mu.depth != 1) {
      s1b_wait_b(WB_SEEN_RB, nullptr);
      break;
    }
    const VkResult r = s1b_wait_oldest_unlocked();  // 從最舊的等起，輪到那一筆為止
    if (r != VK_SUCCESS) {
      g.s1b_wait_to++;
      break;
    }
  }
}

// 這批提交等過哪些 semaphore → 相依的提交
S1bPts s1b_deps_of(uint32_t n, const VkSubmitInfo2 *si) {
  S1bPts out;
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t k = 0; si[i].pWaitSemaphoreInfos && k < si[i].waitSemaphoreInfoCount; k++) {
      auto it = g.s1b_sem.find(K(si[i].pWaitSemaphoreInfos[k].semaphore));
      if (it == g.s1b_sem.end()) continue;
      uint64_t v = si[i].pWaitSemaphoreInfos[k].value;
      for (auto &g0 : it->second)
        if (g0.val == 0 || g0.val >= v) {
          for (auto &p : g0.pts) s1b_pt_add(out, p.q, p.seq);
          break;
        }
    }
  return out;
}
void s1b_note_signals(uint32_t n, const VkSubmitInfo2 *si, const S1bPts &pts) {
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t k = 0; si[i].pSignalSemaphoreInfos && k < si[i].signalSemaphoreInfoCount; k++) {
      auto &sg = si[i].pSignalSemaphoreInfos[k];
      if (auto tl = g.timeline.find(K(sg.semaphore)); tl != g.timeline.end()) tl->second = std::max(tl->second, sg.value);
      auto &v = g.s1b_sem[K(sg.semaphore)];
      // binary semaphore 的 value 會被忽略，驅動沒有說它是哪一種；沒有遞增的值一律當成重新開始
      if (!v.empty() && (sg.value == 0 || v.back().val >= sg.value)) v.clear();
      v.push_back({sg.value, pts});
      if (v.size() > 256) v.erase(v.begin(), v.begin() + 128);
    }
}
// 沒有 command buffer 的提交（只有 semaphore 或 fence）：代表同一條 queue 之前的全部，加上它等過的
void s1b_note_empty(VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence) {
  S1bPts pts = n ? s1b_deps_of(n, si) : S1bPts {};
  s1b_pt_add(pts, K(queue), g.s1b_qlast[K(queue)]);
  if (fence) g.s1b_fence[K(fence)] = pts;
  if (n) s1b_note_signals(n, si, pts);
}
uint64_t s1b_queue_last(VkQueue queue) { return g.s1b_qlast[K(queue)]; }
void s1b_queue_done(VkQueue queue, uint64_t upto) {
  S1bPts pts;
  s1b_pt_add(pts, K(queue), upto);
  s1b_observe(std::move(pts));
}

// ---------------------------------------------------------------- 映射

void s1b_free_shadow(Mem &m) {
  upload_wait_key(m.last);  // §UPLOAD-PAR：影子／last 釋放之前等輔助執行緒做完
  if (m.shadow) vos::shadow_free(m.shadow, (size_t) m.size_a);
  if (m.last) vos::shadow_free(m.last, (size_t) m.size_a);
  m.shadow = m.last = nullptr;
}

// 第一次用到時把 A、B 整塊映射起來並留著，另外配置影子。失敗時 *res 是要回給應用程式的錯誤（VK_SUCCESS＝改走舊路徑）
bool s1b_ensure_shadow(Mem &m, VkMemoryMapFlags fl = 0, VkResult *res = nullptr) {
  if (m.shadow) return true;
  VkDeviceMemory h = as_h<VkDeviceMemory>(m.key);
  if (!m.host || !m.b || g.b_gone || !g.B.map_mem || !g.A.map_mem || !m.size_a) return false;
  void *pa = nullptr, *pb = nullptr;
  VkResult r = g.A.map_mem(devA(), h, 0, VK_WHOLE_SIZE, fl, &pa);
  if (r != VK_SUCCESS) {
    if (res) *res = r;
    return false;
  }
  if (g.B.map_mem(g.dev_b, m.b, 0, VK_WHOLE_SIZE, fl, &pb) != VK_SUCCESS) {
    miss("vkMapMemory.B");
    if (g.A.unmap_mem) g.A.unmap_mem(devA(), h);
    return false;
  }
  // 影子帶髒頁追蹤（Windows 要在配置時就帶寫入監看；Linux 在下面 wp_reg 註冊），last 不用
  void *sh = vos::shadow_alloc((size_t) m.size_a, true);
  void *ls = vos::shadow_alloc((size_t) m.size_a, false);
  if (!sh || !ls) {
    if (sh) vos::shadow_free(sh, (size_t) m.size_a);
    if (ls) vos::shadow_free(ls, (size_t) m.size_a);
    if (g.A.unmap_mem) g.A.unmap_mem(devA(), h);
    if (g.B.unmap_mem) g.B.unmap_mem(g.dev_b, m.b);
    logfmt("影子配置失敗（%llu 位元組）", (unsigned long long) m.size_a);
    return false;
  }
  m.shadow = sh;
  m.last = ls;
  m.wp = wp_reg(sh, (size_t) m.size_a);
  m.ptr_a = pa;
  m.ptr_b = pb;
  return true;
}

// 應用程式 Map。回傳 false＝不走影子（照舊路徑）。
bool s1b_map(VkDevice dev, VkDeviceMemory h, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags fl, void **pp, VkResult *res) {
  (void) dev;
  auto it = g.mems.find(K(h));
  if (!g.out_local || it == g.mems.end()) return false;
  Mem &m = it->second;
  *res = VK_SUCCESS;
  if (!s1b_ensure_shadow(m, fl, res)) return *res != VK_SUCCESS;
  m.mapped = true;
  m.map_off = off;
  m.map_size = sz == VK_WHOLE_SIZE ? (m.size_a > off ? m.size_a - off : 0) : sz;
  // 先把已經做完的提交收進來，再補這次看得到的範圍：
  //   GPU 寫過的段依屬主從對的那張卡拿；HOST_CACHED 的記憶體（讀回用）其餘部分也從 A 重讀，
  //   接住屬主表看不到的 shader 寫入。非 cached 的映射讀起來很慢（BAR／write-combined），只讀登記過的段。
  s1b_poll();
  s1b_inval(m, false);
  s1b_inval(m, true);
  own_each(own_find(m.key), off, off + m.map_size, [&](uint64_t a, uint64_t b, uint8_t o) {
    if (o == OWN_CPU && !m.cached) return;
    s1b_pull(m, a, b, o == OWN_B);
    g.s1b_map_init += b - a;
  });
  *pp = (uint8_t *) m.shadow + off;
  *res = VK_SUCCESS;
  return true;
}

// 應用程式 Unmap：上傳改過的部分，驅動的映射與影子留著。
bool s1b_unmap(Mem &m) {
  if (!m.shadow || !m.last) return false;
  copy_one_mem(m, "unmap");
  upload_wait_key(m.last);  // §UPLOAD-PAR：Unmap 之前等第二張卡的拷貝做完
  m.mapped = false;
  return true;
}
void s1b_free_mem(VkDeviceMemory h, Mem &m) {
  upload_wait_key(m.last);  // §UPLOAD-PAR：解除 B 映射之前等輔助執行緒做完
  if (m.shadow && m.ptr_b && g.B.unmap_mem) g.B.unmap_mem(g.dev_b, m.b);  // A 的映射隨 vkFreeMemory 解除
  if (m.shadow) m.ptr_b = nullptr;
  s1b_free_shadow(m);
  g.own.erase(K(h));
}

// ---------------------------------------------------------------- 上傳：只送 CPU 改過的範圍

void s1b_copy_mem(Mem &m, WpPre *pre, bool own) {
  if (!m.shadow || !m.last || !m.ptr_a || !m.ptr_b || !m.map_size) return;
  const uint64_t lock_t0 = now_ns();
  struct LockTime {
    uint64_t t0;
    uint64_t *acc;
    ~LockTime() { *acc += now_ns() - t0; }
  } lock_time {lock_t0, &g.up.lock_ns};  // §UPLOAD-STAT：因抄寫持有外層鎖的時間
  g.up.calls++;
  const uint64_t BLK = 4096, lo = m.map_off, hi = std::min<uint64_t>(m.map_off + m.map_size, m.size_a);
  auto *sh = (uint8_t *) m.shadow, *ls = (uint8_t *) m.last, *pa = (uint8_t *) m.ptr_a, *pb = (uint8_t *) m.ptr_b;
  bool waited = false;
  std::vector<std::pair<uint64_t, uint64_t>> rgs;  // 要比對的範圍：有髒頁追蹤就只看寫過的頁
  uint64_t fb_t0 = 0;  // §LOCK-PRESCAN：因為別的送出正在鎖外掃描而整段比對（計時）
  if (pre) {
    // 鎖外掃過（那些頁的寫入狀態已清掉）：影子或映射範圍在放鎖期間變了就整段比對，不能再掃一次。
    // §DUAL-READBACK 工作 2：鎖外也比對好了「真的不同的 4 KB 塊」，拿回鎖之後只對這些塊重新比對／判斷／寫。
    if (pre->ok && pre->shadow == m.shadow && pre->last == m.last && pre->lo == lo && pre->hi == hi) {
      if (pre->diff_ok) {
        std::vector<std::pair<uint64_t, uint64_t>> br;
        viple_dual_cmp::blocks_to_ranges(pre->blocks, lo, hi, br);
        rgs.swap(br);
      } else {
        rgs.swap(pre->rgs);
      }
    } else {
      rgs.assign(1, {lo, hi});
    }
  } else if (m.wp && !own && g.prescan_busy.load(std::memory_order_acquire) > 0) {
    fb_t0 = now_ns();
    rgs.assign(1, {lo, hi});
  } else if (!m.wp) {
    rgs.assign(1, {lo, hi});
  } else {
    const uint64_t ts0 = now_ns();
    const bool ok = wp_scan(m.shadow, lo, hi, rgs);
    g.up.scan_ns += now_ns() - ts0;
    if (!ok) rgs.assign(1, {lo, hi});
  }
  g.up.ranges += rgs.size();
  // §UPLOAD-PAR：改過的段先定格到 last、寫第一張卡，第二張卡那一份整批交給輔助執行緒從 last 寫。
  // 比對與寫入照舊逐塊交錯：中途會讓出外層鎖，屬主（GPU 寫過沒有）可能變，不可以先列好整份清單再寫。
  static std::atomic<uint64_t> s_tag {0};
  const uint64_t tag = ++s_tag;
  upload_wait_key(m.last);  // 上一次抄這塊的還沒寫完：等它，之後才可以改 last
  const bool par = upload_par_on();
  uint64_t wrote = 0, since = 0, pend = 0, wns = 0;
  bool sent = false;  // 這次已經有交給輔助執行緒的
  std::vector<viple_dual_upload::Span> spans;
  auto flush_b = [&](bool last_one) {
    if (spans.empty()) return;
    if (g.b_gone) {
      spans.clear(), pend = 0;
      return;
    }
    g.up.wb_bytes += pend;
    (m.local_b ? g.up.wb_local : g.up.wb_nonlocal) += pend;
    // 整次都很少：不值得叫醒別的執行緒
    if (par && !(last_one && !sent && !viple_dual_upload::should_parallelize(true, pend))) {
      upload_worker().copy_async(pb, ls, spans, m.last, tag);
      sent = true;
    } else {
      const uint64_t t0 = now_ns();
      for (auto &x : spans) memcpy(pb + x.off, ls + x.off, (size_t) x.len);
      const uint64_t dt = now_ns() - t0;
      g.up.wb_ns += dt, wns += dt;
      spans.clear();
    }
    pend = 0;
  };
  bool staged = s1b_rb_pending(m.key);
  auto put = [&](uint64_t p, uint64_t q) {  // 影子可能同時被別的執行緒改：兩張卡都從定格的 last 寫
    const uint64_t t0 = now_ns(), n = q - p;
    {
      std::unique_lock<std::mutex> snap_lk(g.rb_snap_mu, std::defer_lock);
      if (g.prescan_busy.load(std::memory_order_acquire) > 0) snap_lk.lock();
      memcpy(ls + p, sh + p, (size_t) n);
      memcpy(pa + p, ls + p, (size_t) n);
    }
    if (staged) s1b_rb_stale(m.key, p, q);
    const uint64_t dt = now_ns() - t0;
    g.up.wa_ns += dt, wns += dt;
    g.up.wa_bytes += n;
    (m.local_a ? g.up.wa_local : g.up.wa_nonlocal) += n;
    g.up.puts++;
    if (!spans.empty() && spans.back().off + spans.back().len == p) spans.back().len += n;
    else spans.push_back({p, n});
    pend += n;
    wrote += n;
    if (pend >= viple_dual_upload::kChunkBytes) flush_b(false);
  };
  const uint64_t tc0 = now_ns();
  for (auto &rg : rgs)
  for (uint64_t b0 = rg.first; b0 < rg.second;) {
    if (wrote - since >= 128 * 1024) {
      since = wrote;
      flush_b(false);
      const uint64_t t0 = now_ns();
      g.mu.yield_outer();
      upload_worker().wait_key_except(m.last, tag);  // 讓出期間別的路徑可能也抄了這塊
      staged = s1b_rb_pending(m.key);                // 別的執行緒可能送出了新的一筆
      wns += now_ns() - t0;
    }
    uint64_t b1 = std::min(rg.second, (b0 / BLK + 1) * BLK);
    g.up.cmp_bytes += b1 - b0;
    if (memcmp(sh + b0, ls + b0, (size_t) (b1 - b0)) == 0) {
      b0 = b1;
      continue;
    }
    if (!waited) {
      // B 可能還在讀應用程式剛重用的上傳區：先等 B 做完應用程式已確認 A 做完的提交。
      // 等的時候會讀回（s1b_poll），影子可能變，所以等完重新比對這一塊。
      waited = true;
      bool need = false;
      for (auto &s : g.s1b_subs)
        if (s1b_wb_match(s, WB_SEEN)) need = true;
      if (need) {
        g.s1b_up_waits++;
        const uint64_t t0 = now_ns();
        s1b_wait_b(WB_SEEN, &g.s1b_up_ms);
        upload_worker().wait_key_except(m.last, tag);
        staged = s1b_rb_pending(m.key);
        const uint64_t dt = now_ns() - t0;
        g.up.wait_b_ns += dt, wns += dt;
        continue;
      }
    }
    bool gpu = false;
    own_each(own_find(m.key), b0, b1, [&](uint64_t, uint64_t, uint8_t o) {
      if (o != OWN_CPU) gpu = true;
    });
    if (!gpu) {
      // 整塊都是 CPU 的資料：送「第一個不同到最後一個不同」
      const uint64_t p = viple_dual_cmp::first_diff(sh, ls, b0, b1);
      const uint64_t q = viple_dual_cmp::last_diff_end(sh, ls, p, b1);
      if (q > p) put(p, q);
    } else {
      // 這一塊有 GPU 寫過的資料：只送真的改過的段。中間相同不到 32 位元組的小洞當成同一段（CPU 寫進去剛好一樣的值），
      // 改過的段就是 CPU 的資料了：屬主改回 OWN_CPU，同一塊記憶體之後拿去上傳別的東西時不會一直走這條慢路。
      g.s1b_exact_blk++;
      uint64_t p = b0;
      while (p < b1) {
        p = viple_dual_cmp::first_diff(sh, ls, p, b1);
        if (p >= b1) break;
        uint64_t e = p + 1;
        for (uint64_t q = p + 1; q < b1 && q - e < 32; q++)
          if (sh[q] != ls[q]) e = q + 1;
        put(p, e);
        own_set(g.own[m.key], p, e, OWN_CPU);
        p = e;
      }
    }
    b0 = b1;
  }
  flush_b(true);
  g.up.cmp_ns += now_ns() - tc0 - wns;
  g.host_write_a += wrote;
  g.host_write_b += wrote;
  g.copy_bytes += wrote;
  g.stat_copy += wrote;
  if (wrote) g.copy_ops++;
  if (fb_t0) g.prescan_fb_n++, g.prescan_fb_ns += now_ns() - fb_t0;
  if (wrote && !m.coherent) {
    VkMappedMemoryRange r {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    r.size = VK_WHOLE_SIZE;
    r.memory = as_h<VkDeviceMemory>(m.key);
    if (g.A.flush_mem) g.A.flush_mem(devA(), 1, &r);
    upload_wait_all();  // §UPLOAD-PAR：輔助執行緒寫進 B 的資料在 flush 之前一定要寫完
    r.memory = m.b;
    if (g.B.flush_mem) g.B.flush_mem(g.dev_b, 1, &r);
  }
}

// ---------------------------------------------------------------- 物件生命週期（B 可能還在用）

void s1b_drain_b() {
  TwWait _tw(TwKind::WaitB, tw_table());  // §THREAD-WAIT（內層）：經 s1b_wait_b 等全部，巢狀時只算這一層
  if (!g.out_local || g.s1b_subs.empty()) return;
  s1b_wait_b(WB_ALL, nullptr);
}
// B 上的銷毀延後到 B 做完目前已送出的提交；A 上照常立刻銷毀。順序和呼叫順序相同。
void s1b_defer(std::function<void()> f) {
  if (g.b_gone) return;  // §DUAL-BFAIL：B 的物件留到行程結束
  const uint64_t pos = bq_pos();  // 另一條執行緒還沒錄完的也算在用
  if (!g.out_local || (g.s1b_subs.empty() && g.s1b_dead.empty() && bq_passed(pos))) {
    f();
    return;
  }
  g.s1b_deferred++;
  g.s1b_dead.push_back({g.s1b_seq, std::move(f), pos});
}
// 驅動裡很慢的釋放（vkFreeMemory 一次 7～16 ms）交給一條背景執行緒做：不拿裝置的鎖，遊戲的錄製執行緒不會被它擋住。
// 整個行程共用一條；關裝置前用 slow_free_flush 等它做完。
struct SlowFreeQ {
  std::mutex mu;
  std::condition_variable cv, idle;
  std::deque<std::function<void()>> q;
  bool started = false, busy = false;
  std::atomic<int> hurry {0};  // 有人在等它做完（關裝置、配置失敗要重試）：不要再刻意隔開
  std::atomic<int> backlog {0};
};
SlowFreeQ &slow_free_q() {
  static SlowFreeQ *p = new SlowFreeQ;  // 故意不釋放：行程結束時背景執行緒可能還在用
  return *p;
}
// 影子在背景執行緒釋放（Linux 分小段 munmap，見 vos::shadow_free_slow）
void slow_munmap(void *p, size_t n) { vos::shadow_free_slow(p, n); }
std::string wall_hms() {
  timespec w {};
  clock_gettime(CLOCK_REALTIME, &w);
  tm t {};
  vos::local_time(w.tv_sec, &t);
  char b[32];
  snprintf(b, sizeof b, "%02d:%02d:%02d.%03ld", t.tm_hour, t.tm_min, t.tm_sec, w.tv_nsec / 1000000);
  return b;
}
// 背景釋放之間刻意隔開用的等待：平常照等；有人在等結果、或一次進來很多筆（載入場景）時不等，免得顯示記憶體還得太慢
void slow_free_pause(int us) {
  SlowFreeQ &Q = slow_free_q();
  if (Q.hurry.load(std::memory_order_relaxed) > 0 || Q.backlog.load(std::memory_order_relaxed) > 6) return;
  usleep(us);
}
void slow_free_post(std::function<void()> f) {
  SlowFreeQ &Q = slow_free_q();
  std::lock_guard lk(Q.mu);
  if (!Q.started) {
    Q.started = true;
    std::thread([] {
      pthread_setname_np(pthread_self(), "viple-free");
      SlowFreeQ &Q = slow_free_q();
      for (;;) {
        std::function<void()> f;
        {
          std::unique_lock lk(Q.mu);
          Q.busy = false;
          if (Q.q.empty()) Q.idle.notify_all();
          Q.cv.wait(lk, [&] { return !Q.q.empty(); });
          f = std::move(Q.q.front());
          Q.q.pop_front();
          Q.busy = true;
        }
        f();
        Q.backlog.fetch_sub(1, std::memory_order_relaxed);
        slow_free_pause(30000);  // 兩筆之間隔兩幀：驅動的釋放各自會讓別的呼叫等幾毫秒，不要疊在同一幀
      }
    }).detach();
  }
  Q.q.push_back(std::move(f));
  Q.backlog.fetch_add(1, std::memory_order_relaxed);
  Q.cv.notify_one();
}
void slow_free_flush(int timeout_ms) {
  SlowFreeQ &Q = slow_free_q();
  std::unique_lock lk(Q.mu);
  if (!Q.started) return;
  Q.hurry.fetch_add(1);
  Q.idle.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return Q.q.empty() && !Q.busy; });
  Q.hurry.fetch_sub(1);
}
// 等 B 上提交、錄製佇列、延後銷毀與背景釋放全數完成，讓 B 真正歸還已釋放的 GPU 位址（呼叫端持有 g.mu）
void s1b_flush_all_frees() {
  s1b_drain_b();
  bq_drain();
  s1b_run_dead();
  slow_free_flush(2000);
}
// 應用程式依 A 的完成時機改寫（descriptor set 等）：B 可能還在讀，先等 B 做完應用程式已確認的提交
void s1b_wait_seen() {
  if (!g.out_local) return;
  for (auto &s : g.s1b_subs)
    if (s1b_wb_match(s, WB_SEEN)) {
      if (g.B.fence_status && g.B.fence_status(g.dev_b, s.fb) == VK_SUCCESS) continue;
      g.s1b_desc_waits++;
      s1b_wait_b(WB_SEEN, nullptr);
      return;
    }
}
// 記憶體釋放：還沒讀回的範圍作廢（handle 之後可能被重用）
void s1b_forget_mem(VkDeviceMemory h) {
  for (auto &s : g.s1b_subs) {
    std::erase_if(s.ranges, [&](const S1bRange &r) { return r.mem == K(h); });
    std::erase_if(s.stage[0], [&](const S1bStagePiece &p) { return p.mem == K(h); });
    std::erase_if(s.stage[1], [&](const S1bStagePiece &p) { return p.mem == K(h); });
  }
}

// 影子槽用完時等 B 回收
void s1b_free_slot(Cb *c, VkCommandBuffer app) {
  if (!g.out_local || !c || c->ring_n == 0) return;
  auto any = [&] {
    for (int i = 0; i < c->ring_n; i++)
      if (c->ring_st[i] == 0) return true;
    return false;
  };
  s1b_poll();
  if (any()) return;
  g.s1b_slot_waits++;
  // 每等完一筆就重新找一次：s1b_poll 會刪佇列開頭，不可以邊走訪邊呼叫
  for (int guard = 0; guard < 64 && !any(); guard++) {
    VkFence f = VK_NULL_HANDLE;
    for (auto &s : g.s1b_subs) {
      if (s.b_done || !s.fb) continue;
      for (auto &sl : s.slots)
        if (sl.first == K(app)) f = s.fb;
      if (f) break;
    }
    if (!f || !s1b_wait_fb(f, "影子槽")) return;
    s1b_poll();
  }
}

// ---------------------------------------------------------------- 背壓與擷取

void s1b_capture_present(std::unique_lock<DevMu> &lk, VkQueue queue);

void s1b_backpressure(std::unique_lock<DevMu> &lk) {
  uint64_t N = g.present_calls;
  auto lag_of = [&](bool b) -> uint64_t {
    for (auto &s : g.s1b_subs)
      if (!(b ? s.b_done : s.a_done)) return N >= s.frame - 1 ? N - (s.frame - 1) : 0;
    return 0;
  };
  s1b_poll();
  uint64_t lag = lag_of(true), alag = lag_of(false);
  if (lag > g.s1b_lag_raw_max) g.s1b_lag_raw_max = lag;
  if (alag > g.s1b_a_lag_max) g.s1b_a_lag_max = alag;
  if (N > 90) keep_recent(g.s1b_lag_hist, (double) lag);
  static uint64_t lim = 0;
  if (!lim) {
    const char *e = vcfg("VIPLE_MIRROR_BLAG");  // 診斷用：背壓門檻（預設 2 幀）
    lim = (e && atoi(e) > 0) ? (uint64_t) atoi(e) : 2;
  }
  if (lag > lim) {
    uint64_t t0 = now_ns();
    g.s1b_bp_waits++;
    while (lag > lim) {
      bool any = false;
      for (auto &s : g.s1b_subs) any = any || (!s.b_done && s.fb);
      if (!any) break;
      const VkResult r = s1b_wait_oldest_unlocked();
      if (r != VK_SUCCESS) {
        logfmt("背壓：等 B 失敗 %d", (int) r);
        break;
      }
      lag = lag_of(true);
    }
    keep_recent(g.s1b_bp_ms, (now_ns() - t0) / 1e6);
  }
  if (lag > g.s1b_lag_max) g.s1b_lag_max = lag;
  g.b_lag_max = g.s1b_lag_max;
}

// 由 s1_capture_present 轉進來（非同步時）
void s1b_present(std::unique_lock<DevMu> &lk, VkQueue queue) {
  s1b_backpressure(lk);
  s1b_capture_present(lk, queue);
}

void s1b_cap_finish(uint64_t tick, int e, VkResult r, uint64_t t) {
  State::CapFrame *cf = cap_find(tick);
  if (!cf || cf->skip) return;
  if (r != VK_SUCCESS) {
    logfmt("擷取等 fence 失敗 eye=%d %d", e, (int) r);
    cf->t_sub[e] = -1;
    if (cap_status_enabled()) cap_status_note_drop(tick);  // §VR-CAP-WAIT：等 fence 出錯，立刻讓 runtime 的等待取消
  } else {
    cf->t_sub[e] = (int64_t) t;
    if (cap_status_enabled()) cap_status_note_done(tick, e);  // §VR-CAP-WAIT：這一張卡的擷取完成
    if (e == 0) cf->diag_done_a = t;
    else {
      cf->diag_done_b = t;
      if (std::strcmp(g.timing_b_wait, "none") == 0) g.timing_b_wait = cap_on_b(1) ? "worker_b_wait_fence" : "worker_wait_a";
    }
  }
  if (e == 0) cf->left_done = true;
  else cf->right_done = true;
  if (!(cf->left_done && cf->right_done)) return;
  if (cf->t_sub[0] < 0 || cf->t_sub[1] < 0) {
    // 兩眼都結束等待才放掉槽：另一眼的背景執行緒可能還在等這一格的 fence，提早放會被下一幀重設
    g.slot_state[cf->slot] = 0;
    cf->skip = true;
    cf->live = false;
    note_cap_drop(tick);
    return;
  }
  if (tick > 90) {
    if (g.s1b_capt.size() < 100000) g.s1b_capt.push_back({tick, cf->t_app, cf->t_claim, {cf->t_sub[0], cf->t_sub[1]}});
    int64_t d = cf->t_sub[1] - cf->t_sub[0];
    keep_recent(g.s1_ready_diff, (double) (d < 0 ? -d : d) / 1e6);
  }
  s1_parse_dump();
  for (uint64_t dt : g.s1_dump_ticks)
    if (dt == tick) s1_dump(tick, cf->slot);
  send_cap(cf);
}

void s1b_cap_worker(int e) {
  for (;;) {
    S1bCapJob j;
    {
      std::unique_lock ck(g.s1b_cmu);
      g.s1b_ccv.wait(ck, [&] { return !g.s1b_cjobs[e].empty() || g.s1b_cquit; });
      if (g.s1b_cjobs[e].empty()) return;
      j = g.s1b_cjobs[e].front();
      g.s1b_cjobs[e].pop_front();
      g.s1b_cbusy[e] = 1;
    }
    // §VR-DUALGPU B5：停分眼之後右眼的擷取也在第一張卡。哪一張卡照送出當時記的，不看現在（§DUAL-BFAIL：B 壞掉時不等這裡就切過去）。
    // 不在這裡判斷 B 卡住：這條拷貝前面還排著遊戲的工作，送出那邊知道得比較清楚；旗標一立這裡 50 ms 內就回來
    VkResult r = j.on_b ? b_wait_fence(j.fen, VK_NULL_HANDLE, nullptr, false) :
                 g.A.wait_fences ? g.A.wait_fences(devA(), 1, &j.fen, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
    uint64_t t = now_ns();
    {
      std::lock_guard lk(g.mu);
      s1b_cap_finish(j.tick, e, r, t);
    }
    {
      std::lock_guard ck(g.s1b_cmu);
      g.s1b_cbusy[e] = 0;
    }
    g.s1b_ccv.notify_all();
  }
}

bool s1b_cap_res(int e, uint32_t s) {
  if (g.s1b_capcb[e][s] && g.s1b_capfen[e][s]) return true;
  bool on_b = cap_on_b(e);
  if (!split_ensure_pool(on_b)) return false;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = on_b ? g.split_pool_b : g.split_pool_a;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  if (d.alloc_cb(dev, &ai, &g.s1b_capcb[e][s]) != VK_SUCCESS) return false;
  VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (d.create_fence(dev, &fi, nullptr, &g.s1b_capfen[e][s]) != VK_SUCCESS) return false;
  return true;
}

// 非同步時 B 會晚 1～2 幀才拷完，同一個 tick%3 槽常常還在等 ack；改成哪個槽空就用哪個（接收端照 FrameMsg 的 slot 走）。
State::CapFrame *s1b_cap_claim(uint64_t tick) {
  if (State::CapFrame *old = cap_find(tick)) return old;
  drain_acks();
  State::CapFrame *f = nullptr;
  for (auto &c : g.capq)
    if (!c.live) {
      f = &c;
      break;
    }
  if (!f) {
    g.cap_drop_full++;
    note_cap_drop(tick);
    return nullptr;
  }
  int s = -1;
  for (int k = 0; k < 3; k++) {
    int cand = (int) ((tick + k) % 3);
    if (g.slot_state[cand] == 0) {
      s = cand;
      break;
    }
  }
  if (s < 0) {
    g.cap_drop_busy++;
    note_cap_drop(tick);
    return nullptr;
  }
  *f = {};
  f->live = true;
  f->tick = tick;
  f->slot = (uint32_t) s;
  const uint64_t tc = now_ns();
  f->t_claim = (int64_t) tc;
  f->diag_claim = tc;
  f->t_app = g.s1b_last_sub;
  g.slot_state[s] = 1;
  return f;
}

VkQueue s1b_queue_b(VkQueue queue) {
  auto qit = g.queues.find(K(queue));
  if (qit != g.queues.end()) return as_h<VkQueue>(qit->second);
  return g.queue_b;
}

void s1b_capture_present(std::unique_lock<DevMu> &lk, VkQueue queue) {
  if (!g.out_local || !g.present_src || !g.dev_b || g.b_failed || g.split_off || b_fault_now() != BFault::None) return;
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
  // 擷取背壓：三個槽都在等編碼端 ack 時，在 present 前等一下（上限 VIPLE_MIRROR_CAP_WAIT_MS，預設 30），
  // 不要直接丟。負載不對稱時某張卡吃滿，接收端在那張卡上的 CUDA 轉換與 NVENC 會被拖慢到 14 ms 以上，
  // 不等的話三分之二的幀畫了卻沒送出去（第 1b 階段 f3：sent 1810／5112）。
  {
    static uint64_t lim = 0;
    if (!lim) {
      const char *e = vcfg("VIPLE_MIRROR_CAP_WAIT_MS");
      lim = (uint64_t) ((e && e[0]) ? atoi(e) : 30) * 1000000ull;
      if (!lim) lim = 1;
    }
    uint64_t tw0 = now_ns();
    bool waited = false;
    for (;;) {
      bool any = false;
      for (int k = 0; k < 3; k++)
        if (g.slot_state[k] == 0) any = true;
      if (any || now_ns() - tw0 >= lim) break;
      waited = true;
      lk.unlock();
      usleep(200);
      lk.lock();
      drain_acks();
    }
    if (waited) keep_recent(g.s1b_capwait_ms, (now_ns() - tw0) / 1e6);
  }
  uint64_t tick = g.present_calls;
  State::CapFrame *cf = s1b_cap_claim(tick);
  if (!cf || cf->skip) return;
  uint32_t s = cf->slot;
  if (!s1b_cap_res(0, s) || !s1b_cap_res(1, s)) {
    logf("擷取的 command buffer／fence 建立失敗");
    return;
  }
  if (!g.s1b_cthr) {
    g.s1b_cthr = true;
    g.s1b_cquit = false;
    g.s1b_calive = 2;
    for (int e = 0; e < 2; e++) {
      std::thread([st = t_dev, e] {
        t_dev = st;  // 背景執行緒一輩子只服務這個裝置
        s1b_cap_worker(e);
        std::lock_guard ck(g.s1b_cmu);
        g.s1b_calive--;
        g.s1b_ccv.notify_all();
      }).detach();
    }
    logf("擷取完成改由兩條背景執行緒各等自己那張卡的 fence");
  }
  uint64_t t0 = now_ns();
  uint32_t xa = g.verify == 1 ? hw : 0;
  uint32_t xb = g.verify == 2 ? 0 : hw;
  for (int e = 0; e < 2; e++) {
    bool on_b = e == 1;
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    VkFence fen = g.s1b_capfen[e][s];
    VkCommandBuffer cb = g.s1b_capcb[e][s];
    if (d.reset_fences) d.reset_fences(dev, 1, &fen);
    if (d.reset_cb) d.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d.begin_cb(cb, &bi) != VK_SUCCESS) return;
    s1_record_half(on_b, cb, on_b ? im.b : g.present_src, im.sub_layout != VK_IMAGE_LAYOUT_UNDEFINED ? im.sub_layout : im.layout, im.format, on_b ? xb : xa, hw, im.h, g.cap_img[e][s], g.cap_layout[e][s], ring_fmt);
    g.cap_layout[e][s] = VK_IMAGE_LAYOUT_GENERAL;
    if (d.end_cb(cb) != VK_SUCCESS) return;
    const uint64_t ts = now_ns();
    if (e == 0) cf->diag_sub_a = ts;
    else cf->diag_sub_b = ts;
    if (std::strcmp(g.timing_cap_path, "unknown") == 0) g.timing_cap_path = "s1b_async";
    if (std::strcmp(g.timing_b_hook, "none") == 0) g.timing_b_hook = "s1b_capture_present";
    VkResult r = s1_submit_one(on_b, on_b ? s1b_queue_b(queue) : queue, cb, fen);
    if (r != VK_SUCCESS) {
      logfmt("擷取提交失敗 eye=%d %d", e, (int) r);
      g.slot_state[s] = 0;
      cf->skip = true;
      cf->live = false;
      note_cap_drop(tick);
      return;
    }
  }
  cf->left_copied = cf->right_copied = true;
  if (tick > 90) keep_recent(g.s1_cap_ms, (now_ns() - t0) / 1e6);  // 非同步：只是錄製＋送出的 CPU 時間
  {
    std::lock_guard ck(g.s1b_cmu);
    g.s1b_cjobs[0].push_back({tick, s, g.s1b_capfen[0][s], false});
    g.s1b_cjobs[1].push_back({tick, s, g.s1b_capfen[1][s], true});
  }
  g.s1b_ccv.notify_all();
  (void) lk;
}

// 擷取背景工作都做完（收場用）
void s1b_cap_drain(std::unique_lock<DevMu> *lk) {
  qd_release();  // §DUAL-QUAD：留著等平面層的那一對也算在路上
  if (!g.s1b_cthr) return;
  struct CutDead {  // §DUAL-BFAIL：B 一壞，背景執行緒不等它的拷貝做完就回來，佇列空了不代表 B 用完了。呼叫端接著會放環與暫存圖：先切斷，B 的就不會真的放
    ~CutDead() {
      if (b_dead()) b_cut();
    }
  } cut_dead;
  for (int i = 0; i < 400; i++) {
    bool empty;
    {
      std::lock_guard ck(g.s1b_cmu);
      empty = g.s1b_cjobs[0].empty() && g.s1b_cjobs[1].empty() && !g.s1b_cbusy[0] && !g.s1b_cbusy[1];
    }
    if (empty) return;
    if (lk) lk->unlock();
    usleep(5000);
    if (lk) lk->lock();
  }
}

// ---------------------------------------------------------------- 提交

// 應用程式用兩條以上的 queue 時（DXVK 的上傳 queue），它的 semaphore 只在 A 上生效。
// B 上改成每筆提交都等「其他 queue 上一筆」做完，維持和提交順序一樣的先後；只有一條 queue 時不加任何東西。
bool s1b_xqueue(VkQueue qb, std::vector<VkSemaphoreSubmitInfo> &waits, VkSemaphoreSubmitInfo &sig) {
  static bool off = false;
  S1bBq &me = g.s1b_bq[K(qb)];
  if (off || g.s1b_bq.size() < 2) return false;
  for (auto &kv : g.s1b_bq) {
    if (kv.second.sem) continue;
    static PFN_vkCreateSemaphore mk = nullptr;
    if (!mk && g.B.gdpa) mk = (PFN_vkCreateSemaphore) g.B.gdpa(g.dev_b, "vkCreateSemaphore");
    VkSemaphoreTypeCreateInfo ti {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo ci {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    ci.pNext = &ti;
    s1b_wait_b(WB_ALL, nullptr);  // 在這之前送出的都沒帶 timeline：用 CPU 等一次
    if (!mk || mk(g.dev_b, &ci, nullptr, &kv.second.sem) != VK_SUCCESS) {
      off = true;
      logf("GPU B 建不出 timeline semaphore，跨 queue 的先後不保證");
      return false;
    }
    logfmt("GPU B 第 %zu 條 queue：跨 queue 用 timeline 維持提交順序", g.s1b_bq.size());
  }
  for (auto &kv : g.s1b_bq) {
    if (kv.first == K(qb) || !kv.second.val) continue;
    VkSemaphoreSubmitInfo w {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    w.semaphore = kv.second.sem;
    w.value = kv.second.val;
    w.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    waits.push_back(w);
    g.s1b_xq_waits++;
  }
  sig.semaphore = me.sem;
  sig.value = ++me.val;
  sig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  return true;
}

// 應用程式不重錄、把同一條 command buffer 再送一次：B 上那條影子的內容還在，直接再送它。
void s1b_resend(Cb *c, VkCommandBuffer app, S1bSub &sub, std::vector<VkCommandBufferSubmitInfo> &binfs) {
  int slot = c->sent_slot;
  if (slot < 0 || slot >= c->ring_n || g.split_off) return;
  bool ok = !(c->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
  if (ok && c->ring_st[slot] == 4 && !(c->begin_flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)) {
    // A 已經做完（否則應用程式不可以再送），B 可能還落後：等那一筆
    for (int k = 0; k < 64 && c->ring_st[slot] == 4; k++) {
      VkFence f = VK_NULL_HANDLE;
      for (auto &s : g.s1b_subs)
        for (auto &sl : s.slots)
          if (!f && !s.b_done && sl.first == K(app) && sl.second == slot) f = s.fb;
      if (!f || !s1b_wait_fb(f, "重送同一條 command buffer")) break;
      s1b_poll();
    }
    ok = c->ring_st[slot] != 4;
  }
  if (!ok) {
    if (g.resubmit_miss++ < 4) logf("同一條 command buffer 再送一次，但 B 上的影子不能重送：第二張卡這一筆收不到");
    return;
  }
  if (!c->qops.empty()) s2b_resend(c);
  if (g.resubmit_b++ == 0) logf("同一條 command buffer 沒重錄就再送：B 上的影子補送一次");
  VkCommandBufferSubmitInfo inf {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
  inf.commandBuffer = c->ring[slot];
  binfs.push_back(inf);
  sub.slots.push_back({K(app), slot});
  c->ring_st[slot] = 4;
  c->ring_ref[slot]++;
  for (auto &x : c->exec)
    if (auto xi = g.cbs.find(x.first); xi != g.cbs.end() && x.second < xi->second.ring_n) {
      xi->second.ring_st[x.second] = 4;
      xi->second.ring_ref[x.second]++;
      sub.slots.push_back(x);
    }
}

// 提交順序：應用程式先送出等待 timeline 的那筆、之後才有人觸發（Vulkan 允許）。B 上照提交順序跑，右眼會讀到舊資料。
// 不支援，只偵測、計數、印一次；同步模式下這一筆不可以拿著鎖等 A 的 fence。
bool s1b_wait_first(uint32_t n, const VkSubmitInfo2 *si) {
  bool hit_it = false;
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t k = 0; si[i].pWaitSemaphoreInfos && k < si[i].waitSemaphoreInfoCount; k++) {
      auto &w = si[i].pWaitSemaphoreInfos[k];
      auto it = g.timeline.find(K(w.semaphore));
      if (it == g.timeline.end() || it->second >= w.value) continue;
      uint64_t now = 0;
      if (g.s1b_sem_val && g.s1b_sem_val(devA(), w.semaphore, &now) == VK_SUCCESS && now >= w.value) {
        it->second = now;
        continue;
      }
      hit_it = true;
    }
  if (hit_it && g.wait_before_signal++ == 0) logf("提交順序：先等待 timeline、之後才觸發。第二張卡照提交順序跑，這類工作的右眼結果不保證");
  return hit_it;
}

// 應用程式的 queue 在 B 上對應的那一條；還沒對應過就現在取
VkQueue s1b_map_queue(VkQueue queue) {
  VkQueue qb = VK_NULL_HANDLE;
  auto qit = g.queues.find(K(queue));
  if (qit != g.queues.end()) qb = as_h<VkQueue>(qit->second);
  if (!qb && g.B.get_queue && g.dev_b) {
    uint32_t qfam_app = g.qfam_a;
    auto qfit = g.qfam_of.find(K(queue));
    if (qfit != g.qfam_of.end()) qfam_app = qfit->second;
    uint32_t famb = map_fam_b(qfam_app);
    uint32_t bidx = idx_of_queue(queue);
    if (famb < g.qprops_b.size() && bidx >= g.qprops_b[famb].queueCount) bidx = 0;
    g.B.get_queue(g.dev_b, famb, bidx, &qb);
    if (qb) g.queues[K(queue)] = K(qb);
  }
  return qb;
}

// ---------------------------------------------------------------- §DUAL-READBACK：GPU 抄回暫存

bool s1b_rb_queue_can(bool on_b, uint32_t fam, VkQueue q) {
  if (!q) return false;
  Disp &d = own_disp(on_b);
  if (!d.cmd_copy_buf || !d.cmd_barrier) return false;
  const auto &qp = on_b ? g.qprops_b : g.qprops_a;
  if (fam >= qp.size()) return false;
  const VkQueueFlags f = qp[fam].queueFlags;
  // Vulkan 的 queue 有 GRAPHICS 或 COMPUTE 也支援 transfer 命令；沒有的話退回 CPU 讀
  return (f & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0;
}

bool s1b_rb_stage_ensure(bool on_b, int slot) {
  if (slot < 0 || slot >= (int) viple_dual_rb::kSlotCount) return false;
  RbStageSlot &s = g.rb_stage[on_b].slot[slot];
  if (s.buf && s.mem && s.ptr) return true;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  const VkPhysicalDeviceMemoryProperties &mp = on_b ? g.mem_b : g.mem_a;
  if (!dev || !d.create_buffer || !d.buf_req || !d.alloc_mem || !d.bind_buf || !d.map_mem || !d.destroy_buffer || !d.free_mem) return false;
  VkBuffer b = VK_NULL_HANDLE;
  VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = viple_dual_rb::kSlotBytes;
  ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (d.create_buffer(dev, &ci, nullptr, &b) != VK_SUCCESS) return false;
  VkMemoryRequirements req {};
  d.buf_req(dev, b, &req);
  const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint32_t ty = pick_type(mp, req.memoryTypeBits, need);
  if (ty == UINT32_MAX) {
    d.destroy_buffer(dev, b, nullptr);
    return false;
  }
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  VkDeviceMemory m = VK_NULL_HANDLE;
  if (d.alloc_mem(dev, &ai, nullptr, &m) != VK_SUCCESS) {
    d.destroy_buffer(dev, b, nullptr);
    return false;
  }
  if (d.bind_buf(dev, b, m, 0) != VK_SUCCESS) {
    d.free_mem(dev, m, nullptr);
    d.destroy_buffer(dev, b, nullptr);
    return false;
  }
  void *ptr = nullptr;
  if (d.map_mem(dev, m, 0, req.size, 0, &ptr) != VK_SUCCESS || !ptr) {
    if (ptr && d.unmap_mem) d.unmap_mem(dev, m);
    d.free_mem(dev, m, nullptr);
    d.destroy_buffer(dev, b, nullptr);
    return false;
  }
  s.buf = b;
  s.mem = m;
  s.ptr = ptr;
  s.size = req.size;
  s.coherent = (type_flags(mp, ty) & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
  return true;
}

VkBuffer s1b_rb_alias(Mem &m, bool on_b) {
  VkBuffer &slot = on_b ? m.alias_b : m.alias_a;
  if (slot) return slot;
  if (m.dedicated || m.ext) return VK_NULL_HANDLE;  // dedicated allocation 不能綁別名 buffer
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkDeviceMemory mem = on_b ? m.b : as_h<VkDeviceMemory>(m.key);
  const uint32_t ty = on_b ? m.type_b : m.type_a;
  if (!dev || !mem || ty == UINT32_MAX || ty >= 32) return VK_NULL_HANDLE;
  if (!d.create_buffer || !d.buf_req || !d.bind_buf || !d.destroy_buffer) return VK_NULL_HANDLE;
  VkBuffer b = VK_NULL_HANDLE;
  VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = m.size_a;
  ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  if (d.create_buffer(dev, &ci, nullptr, &b) != VK_SUCCESS) return VK_NULL_HANDLE;
  VkMemoryRequirements req {};
  d.buf_req(dev, b, &req);
  const VkDeviceSize cap = on_b ? m.size : m.size_a;
  const bool fits = (req.memoryTypeBits & (1u << ty)) && req.size <= cap;
  if (!fits || d.bind_buf(dev, b, mem, 0) != VK_SUCCESS) {
    d.destroy_buffer(dev, b, nullptr);
    return VK_NULL_HANDLE;
  }
  slot = b;
  return b;
}

// 應用程式有綁在這段記憶體的 buffer、而且有 TRANSFER_SRC：優先用它（A 用原 handle、B 用鏡像 handle）。
bool s1b_rb_app_source(uint64_t memKey, uint64_t preferBuf, uint64_t lo, uint64_t hi, bool on_b, uint64_t &srcKey, uint64_t &base) {
  auto ok = [&](uint64_t bk) -> bool {
    auto bi = g.s1b_bind.find(bk);
    if (bi == g.s1b_bind.end() || bi->second.mem != memKey) return false;
    auto ui = g.s1b_bufuse.find(bk);
    if (ui == g.s1b_bufuse.end() || !(ui->second & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return false;
    auto si = g.s1b_bufsz.find(bk);
    if (si == g.s1b_bufsz.end()) return false;
    const uint64_t bo = bi->second.off;
    if (lo < bo || hi < lo || hi - bo > si->second) return false;
    uint64_t out = bk;
    if (on_b) {
      auto bit = g.buffers.find(bk);
      if (bit == g.buffers.end() || !bit->second) return false;
      out = bit->second;
    }
    srcKey = out;
    base = bo;
    return true;
  };
  if (preferBuf && ok(preferBuf)) return true;
  // 不拿同一塊記憶體上別的 buffer：這一筆沒有用到它，應用程式隨時可以銷毀，抄的途中就會懸空。改用自己的別名 buffer
  return false;
}

RbPool *s1b_rb_pool(bool on_b, uint32_t fam) {
  auto &mp = g.rb_pools[on_b];
  auto it = mp.find(fam);
  if (it != mp.end() && it->second.pool) return &it->second;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (!dev || !d.create_cpool || !d.alloc_cb || !d.destroy_cpool) return nullptr;
  RbPool p;
  p.fam = fam;
  VkCommandPoolCreateInfo pi {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pi.queueFamilyIndex = fam;
  if (d.create_cpool(dev, &pi, nullptr, &p.pool) != VK_SUCCESS) return nullptr;
  VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = p.pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = viple_dual_rb::kSlotCount;
  if (d.alloc_cb(dev, &ai, p.cb) != VK_SUCCESS) {
    d.destroy_cpool(dev, p.pool, nullptr);
    return nullptr;
  }
  auto r = mp.emplace(fam, p);
  return &r.first->second;
}

// 決定某張卡這一筆送出要抄哪些範圍、預留暫存槽、錄 layer 自己的抄寫 command buffer。
void s1b_rb_plan_gpu(S1bSub &sub, bool on_b, VkQueue q, uint32_t fam, bool will_submit) {
  auto &out = sub.stage[on_b];
  out.clear();
  sub.rb_cb[on_b] = VK_NULL_HANDLE;
  if (!will_submit) return;
  if (!g.rb_gpu_on) {
    for (auto &r : sub.ranges)
      if (g.mems.find(r.mem) != g.mems.end()) s1b_rb_fb(viple_dual_rb::Fallback::Disabled);
    return;
  }
  if (!s1b_rb_queue_can(on_b, fam, q)) {
    for (auto &r : sub.ranges) {
      auto it = g.mems.find(r.mem);
      if (it != g.mems.end() && it->second.host && it->second.shadow && it->second.last && it->second.ptr_a && it->second.ptr_b)
        s1b_rb_fb(viple_dual_rb::Fallback::NoTransfer);
    }
    return;
  }
  struct Cand {
    const S1bRange *r;
    Mem *m;
  };
  std::vector<Cand> cands;
  uint64_t total = 0;
  for (auto &r : sub.ranges) {
    auto it = g.mems.find(r.mem);
    if (it == g.mems.end()) continue;
    Mem &m = it->second;
    if (!m.host || !m.shadow || !m.last || !m.ptr_a || !m.ptr_b || r.size == 0) continue;
    if (m.cached) {
      s1b_rb_fb(viple_dual_rb::Fallback::Cached);
      continue;
    }
    bool mine = false;  // 屬主已經是這一筆之後的樣子；整段都由另一張卡讀回就不用抄
    own_each(own_find(r.mem), r.off, std::min<uint64_t>(r.off + r.size, m.size_a), [&](uint64_t, uint64_t, uint8_t o) {
      if ((o == OWN_B) == on_b) mine = true;
    });
    if (!mine) continue;
    cands.push_back({&r, &m});
    total += r.size;
  }
  if (cands.empty()) return;
  if (total < viple_dual_rb::kMinStageBytes) {  // 整筆送出要讀的量很小：直接 CPU 讀，不值得多錄
    for (size_t i = 0; i < cands.size(); i++) s1b_rb_fb(viple_dual_rb::Fallback::Small);
    return;
  }
  std::vector<viple_dual_rb::CopyRange> cr;
  cr.reserve(cands.size());
  for (auto &cd : cands) {
    const S1bRange &r = *cd.r;
    Mem &m = *cd.m;
    uint64_t lo = 0, hi = 0;
    if (r.off > m.size_a || r.size > m.size_a - r.off || !viple_dual_rb::align_range(r.off, r.size, m.size_a, lo, hi)) {
      s1b_rb_fb(viple_dual_rb::Fallback::Unaligned);
      continue;
    }
    uint64_t srcKey = 0, base = 0;
    if (!s1b_rb_app_source(r.mem, r.buf, lo, hi, on_b, srcKey, base)) {
      if (m.dedicated || m.ext) {
        s1b_rb_fb(viple_dual_rb::Fallback::Dedicated);
        continue;
      }
      VkBuffer ab = s1b_rb_alias(m, on_b);
      if (!ab) {
        s1b_rb_fb(viple_dual_rb::Fallback::NoBuffer);
        continue;
      }
      if (hi > m.size_a) {
        s1b_rb_fb(viple_dual_rb::Fallback::Unaligned);
        continue;
      }
      srcKey = K(ab);
      base = 0;
    }
    cr.push_back({r.mem, lo, hi - lo, srcKey, base});
  }
  if (cr.empty()) return;
  auto plan = viple_dual_rb::plan_copies(std::move(cr), viple_dual_rb::kSlotBytes, viple_dual_rb::kSlotCount);
  if (!plan.ok || plan.slots_used == 0) {
    s1b_rb_fb(plan.why == viple_dual_rb::Fallback::None ? viple_dual_rb::Fallback::RingFull : plan.why);
    return;
  }
  std::vector<uint32_t> phys;
  if (!g.rb_stage[on_b].ring.reserve(sub.seq, plan.slots_used, phys)) {
    s1b_rb_fb(viple_dual_rb::Fallback::RingFull);
    return;
  }
  bool ensured = true;
  for (uint32_t s : phys)
    if (!s1b_rb_stage_ensure(on_b, (int) s)) {
      ensured = false;
      break;
    }
  if (!ensured) {
    g.rb_stage[on_b].ring.release(sub.seq);
    s1b_rb_fb(viple_dual_rb::Fallback::AllocFail);
    return;
  }
  RbPool *pool = s1b_rb_pool(on_b, fam);
  Disp &d = own_disp(on_b);
  const int cb_slot = (int) phys[0];
  VkCommandBuffer cb = pool ? pool->cb[cb_slot] : VK_NULL_HANDLE;
  bool ok = cb && d.reset_cb && d.begin_cb && d.end_cb && d.cmd_barrier && d.cmd_copy_buf;
  if (ok && d.reset_cb(cb, 0) != VK_SUCCESS) ok = false;
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (ok && d.begin_cb(cb, &bi) != VK_SUCCESS) ok = false;
  if (ok) {
    VkMemoryBarrier mb {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    for (const auto &p : plan.pieces) {
      const uint32_t ps = phys[p.local_slot];
      RbStageSlot &sl = g.rb_stage[on_b].slot[ps];
      VkBufferCopy bc {};
      bc.srcOffset = p.off - p.src_base;
      bc.dstOffset = p.slot_off;
      bc.size = p.size;
      d.cmd_copy_buf(cb, as_h<VkBuffer>(p.src), sl.buf, 1, &bc);
    }
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    d.cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    if (d.end_cb(cb) != VK_SUCCESS) ok = false;
  }
  if (!ok) {
    g.rb_stage[on_b].ring.release(sub.seq);
    s1b_rb_fb(viple_dual_rb::Fallback::RecordFail);
    return;
  }
  out.reserve(plan.pieces.size());
  for (const auto &p : plan.pieces) {
    S1bStagePiece sp;
    sp.mem = p.mem;
    sp.off = p.off;
    sp.size = p.size;
    sp.slot = (int) phys[p.local_slot];
    sp.slot_off = p.slot_off;
    out.push_back(sp);
  }
  sub.rb_cb[on_b] = cb;
  sub.rb_res[on_b] = true;
}

VkResult s1b_submit2(std::unique_lock<DevMu> &lk, VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence) {
  resolve_b_entrypoints();
  prof_thread();
  s1b_env();
  if (g.bq_on && g.mu.depth == 1) {  // 等第二張卡的錄製做完再拿鎖
    lk.unlock();
    uint64_t dt = 0;
    const bool waited = bq_before_submit(dt);
    lk.lock();
    if (waited) bq_note_submit_wait(dt);
  } else bq_drain();
  g.mu.drop_inner();  // 以下不碰錄製熱路徑的表：另一條執行緒可以繼續錄下一幀
  bool bsync = s1b_bsync();
  if (!g.A.queue_submit2) return VK_ERROR_EXTENSION_NOT_PRESENT;
  if (!g.s1b_inval_a && g.next_gdpa && devA()) g.s1b_inval_a = (PFN_vkInvalidateMappedMemoryRanges) g.next_gdpa(devA(), "vkInvalidateMappedMemoryRanges");
  if (!g.s1b_inval_b) g.s1b_inval_b = g.B.inval_mem;
  if (!g.s1b_sem_val && g.next_gdpa) g.s1b_sem_val = (PFN_vkGetSemaphoreCounterValue) g.next_gdpa(devA(), "vkGetSemaphoreCounterValue");
  const bool wait_first = s1b_wait_first(n, si);
  if (wait_first) bsync = false;
  uint32_t ncb = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (si[i].commandBufferInfoCount && !si[i].pCommandBufferInfos) {
      lk.unlock();
      return g.A.queue_submit2(queue, n, si, fence);
    }
    ncb += si[i].commandBufferInfoCount;
  }
  if (ncb == 0 || !g.dev_b) {
    // 沒有 command buffer：照樣送 A
    s1b_note_empty(queue, n, si, fence);
    lk.unlock();
    return g.A.queue_submit2(queue, n, si, fence);
  }
  while (g.in_submit.exchange(true)) {  // 另一條執行緒的送出正在抄資料、暫時放掉鎖
    if (g.mu.depth != 1) break;
    g.mu.unlock();
    usleep(20);
    g.mu.lock_outer();
  }
  struct SubmitDone {
    State *st;
    ~SubmitDone() { st->in_submit.store(false); }
  } submit_done {t_dev};
  // §DUAL-SHARED：B 這一筆會讀的匯入影像先補（viple_layer_shared.inc）。要在套用 layout 之前，而且這裡放掉鎖還不會露出半成品
  const bool shr = shr_any();
  const uint32_t shr_moved = shr ? shr_sync(queue, n, si, wait_first) : 0;
  // §LOCK-PRESCAN（Windows）：髒頁先在鎖外掃（見 copy_all_host 前的說明）。這一筆送出的狀態還沒開始建，放鎖不會露出半成品；
  // 這裡之後到 copy_all_host 之間若又放鎖（例如 s1b_resend 等 fence），新映射的記憶體不在清單裡，抄的時候照舊在鎖裡掃
  WpPreSet prescan;
  s1b_prescan(prescan);
  if (b_fault_now() != BFault::None) {  // §DUAL-BFAIL：從 QueueSubmit2 到這裡放過幾次鎖（等錄製、等別的送出、等暫存），途中才壞的。再往下就開始建這一筆的狀態了
    b_fault_service();
    g.mu.drop_inner();
  }
  S1bSub sub;
  sub.seq = ++g.s1b_seq;
  sub.q = K(queue);
  sub.deps = s1b_deps_of(n, si);
  const S1bPts mine {{K(queue), sub.seq}};
  g.s1b_qlast[K(queue)] = sub.seq;
  sub.frame = g.present_calls + 1;
  sub.t_submit = now_ns();
  std::vector<VkCommandBufferSubmitInfo> binfs;
  bool has_eye_draw = false;
  for (uint32_t s = 0; s < n; s++) {
    for (uint32_t i = 0; i < si[s].commandBufferInfoCount; i++) {
      VkCommandBuffer app = si[s].pCommandBufferInfos[i].commandBuffer;
      Cb *c = cb_of(app);
      if (c && c->has_draw) has_eye_draw = true;
      if (!c) continue;
      if (c->old_split && g.split_off) g_mp.frame_old = true;  // §DUAL-BFAIL：停分眼之前開始錄的，A 那一份可能只有左眼
      if (g.pv_on && ((c->has_draw && !c->pv_a) || c->pv_old)) g.pv_dirty = true;  // §DUAL-VERIFY：切換之前錄的，這一幀不能比
      if (c->vs_taint) g_vs_taint_sub.fetch_or(c->vs_taint, std::memory_order_relaxed), c->vs_taint = 0;  // §DUAL-TAINT
      if (rptime_cfg()) rptime_collect_cb(c, 0, sub.rp_a);
      if (c->mp_sc_mask) {  // 這一筆把畫面複製進 XR swapchain：兩層（或每眼一個 swapchain 的兩眼）都到齊就是一幀的結尾
        g_mp.pend_sc = c->mp_sc;
        for (int e = 0; e < 2; e++)
          if (c->mp_sc_mask & (1u << e)) g_mp.pend_eye_sc[e] = c->mp_sc_e[e];
        g_mp.pend_mask |= c->mp_sc_mask;
        c->mp_sc_mask = 0;
      }
      if (!c->qops.empty()) s2b_submit_ops(sub, c);
      for (auto &l : c->lays)
        if (auto ii = g.images.find(l.first); ii != g.images.end()) ii->second.sub_layout = l.second;
      if (!c->b) {
        ei_cut_sent(c, sub.seq, false);
        const size_t prev_b = binfs.size();
        s1b_resend(c, app, sub, binfs);
        if (rptime_cfg() && binfs.size() > prev_b) rptime_collect_cb(c, 1, sub.rp_b);
        continue;
      }
      int slot = c->cur;
      if (slot < 0 || slot >= c->ring_n || c->ring[slot] != c->b) {
        slot = -1;
        for (int k = 0; k < c->ring_n; k++)
          if (c->ring[k] == c->b) slot = k;
      }
      ei_cut_sent(c, sub.seq, slot >= 0 && c->ring_st[slot] == 2);  // §EYE-INTER：量蓋滿的 query 跟著這一筆
      if (slot < 0) continue;
      if (c->ring_st[slot] != 2) {
        if (g.b_skip_n++ < 6) logfmt("影子 CB 還沒 end（slot=%d st=%u），這一筆不送 B", slot, (unsigned) c->ring_st[slot]);
        continue;
      }
      if (rptime_cfg()) rptime_collect_cb(c, 1, sub.rp_b);
      VkCommandBufferSubmitInfo inf {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
      inf.commandBuffer = c->b;
      binfs.push_back(inf);
      sub.slots.push_back({K(app), slot});
      c->ring_st[slot] = 4;
      c->ring_ref[slot] = 1;
      for (auto &x : c->exec) sub.slots.push_back(x);
      c->sent_slot = slot;
      c->b = VK_NULL_HANDLE;
      c->cur = -1;
    }
  }
  // 先送 CPU 改過的位元組（這一筆的 GPU 可能先讀它、再寫回同一段），再套用這一筆的 GPU 寫入
  copy_all_host(prescan.st ? &prescan : nullptr);
  prescan.finish();  // 抄完才放掉 busy：在這之前別的路徑抄資料一律整段比對
  for (uint32_t s = 0; s < n; s++)
    for (uint32_t i = 0; i < si[s].commandBufferInfoCount; i++) {
      auto wit = g.s1b_cbw.find(K(si[s].pCommandBufferInfos[i].commandBuffer));
      if (wit != g.s1b_cbw.end() && !wit->second.empty()) s1b_apply(sub, wit->second);
    }
  if (!sub.qcopies.empty()) sub.has_b_ranges = true;
  for (auto &rg : sub.ranges) {
    if (sub.has_b_ranges) break;
    own_each(own_find(rg.mem), rg.off, rg.off + rg.size, [&](uint64_t, uint64_t, uint8_t o) {
      if (o == OWN_B) sub.has_b_ranges = true;
    });
  }
  // §DUAL-READBACK：在兩張卡的送出最後各加錄一段 vkCmdCopyBuffer，把非 HOST_CACHED 的讀回範圍抄進暫存環。
  // 條件不成立的範圍退回原本的 CPU 讀法（見 s1b_rb_plan_gpu 的每個 s1b_rb_fb）。
  const VkQueue qb = s1b_map_queue(queue);
  const uint32_t fam_a_queue = fam_of_queue(queue, g.qfam_a);
  const uint32_t fam_b_queue = map_fam_b(fam_a_queue);
  const bool b_will = !binfs.empty() && qb && !g.b_failed && !g.split_off && g.B.queue_submit2 && b_fault_now() == BFault::None;
  s1b_rb_plan_gpu(sub, false, queue, fam_a_queue, true);
  if (b_will && sub.has_b_ranges) s1b_rb_plan_gpu(sub, true, qb, fam_b_queue, true);
  g.s1b_subs.push_back(std::move(sub));
  S1bSub *me = &g.s1b_subs.back();  // 一直持有 g.mu；s1b_poll 只刪做完的開頭，這筆還沒送出，指標有效
  // A
  VkFence fa = s1b_fence_get(false);
  std::vector<VkSubmitInfo2> asub(si, si + n);
  std::vector<VkSemaphoreSubmitInfo> sigs;
  if (bsync) {
    for (uint32_t i = 0; i < n; i++) {
      for (uint32_t k = 0; si[i].pSignalSemaphoreInfos && k < si[i].signalSemaphoreInfoCount; k++) sigs.push_back(si[i].pSignalSemaphoreInfos[k]);
      asub[i].signalSemaphoreInfoCount = 0;
      asub[i].pSignalSemaphoreInfos = nullptr;
    }
  }
  for (uint32_t i = 0; i < shr_moved; i++) asub[i].waitSemaphoreInfoCount = 0, asub[i].pWaitSemaphoreInfos = nullptr;  // §DUAL-SHARED 的讀出帶走了
  // §DUAL-READBACK：A 的抄寫 CB 附加在最後一個 VkSubmitInfo2 的 command buffer 清單尾端（在它 signal semaphore 之前），
  // 用 layer 自己的 pool／CB，不碰應用程式的 command pool。
  std::vector<VkCommandBufferSubmitInfo> acbs;
  if (n && me->rb_cb[0]) {
    const uint32_t li = n - 1;
    const uint32_t oldc = asub[li].commandBufferInfoCount;
    acbs.reserve(oldc + 1);
    for (uint32_t i = 0; i < oldc; i++) acbs.push_back(asub[li].pCommandBufferInfos[i]);
    VkCommandBufferSubmitInfo ec {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    ec.commandBuffer = me->rb_cb[0];
    acbs.push_back(ec);
    asub[li].commandBufferInfoCount = oldc + 1;
    asub[li].pCommandBufferInfos = acbs.data();
  }
  uint64_t ts_a0 = now_ns();
  VkResult ra = g.A.queue_submit2(queue, n, asub.data(), fa);
  uint64_t ts_a1 = now_ns(), ts_b0 = ts_a1, ts_b1 = ts_a1;
  if (ra != VK_SUCCESS) {
    logfmt("第 1b 階段：GPU A vkQueueSubmit2 失敗 %d", (int) ra);
    s1b_fence_put(false, fa);
    s1b_rb_release_gpu(*me, false);
    s1b_rb_release_gpu(*me, true);
    s1b_retire_slots(*me);
    me->rp_a.clear();
    me->rp_b.clear();
    me->sent = me->a_done = me->b_done = me->a_synced = me->b_synced = true;
    ei_cut_lost(me->seq, false), ei_cut_lost(me->seq, true);
    if (shr) shr_orphan();
    return ra;
  }
  me->fa = fa;
  g.submits_a++;
  // B
  if (!binfs.empty() && qb && !g.b_failed && !g.split_off && g.B.queue_submit2 && b_fault_now() == BFault::None) {
    if (me->rb_cb[1]) {  // §DUAL-READBACK：B 的抄寫 CB 接在 binfs 最後，同一筆送出、同一個 queue family
      VkCommandBufferSubmitInfo ec {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
      ec.commandBuffer = me->rb_cb[1];
      binfs.push_back(ec);
    }
    VkFence fb = s1b_fence_get(true);
    VkSubmitInfo2 bsi {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    bsi.commandBufferInfoCount = (uint32_t) binfs.size();
    bsi.pCommandBufferInfos = binfs.data();
    std::vector<VkSemaphoreSubmitInfo> bw;
    VkSemaphoreSubmitInfo bsg {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    if (s1b_xqueue(qb, bw, bsg)) {
      bsi.signalSemaphoreInfoCount = 1;
      bsi.pSignalSemaphoreInfos = &bsg;
    }
    bsi.waitSemaphoreInfoCount = (uint32_t) bw.size();
    bsi.pWaitSemaphoreInfos = bw.empty() ? nullptr : bw.data();
    vrs_flush(queue, qb);  // 異色瞳不對稱：等著的密度附件先建好（只做一次；關著時直接回）
    ts_b0 = now_ns();
    VkResult rb = b_submit2(qb, bsi, fb, true);  // 失敗時立旗標：下面的 s1b_poll 切斷、mp_present 或下一次送出停分眼（§DUAL-BFAIL）
    ts_b1 = now_ns();
    if (rb != VK_SUCCESS) {
      logfmt("第 1b 階段：GPU B vkQueueSubmit2 失敗 %d", (int) rb);  // fb 不還回池子：有沒有排進去不一定
    } else {
      me->fb = fb;
      g.submits_b++;
    }
  }
  if (!me->fb) {
    if (shr) shr_orphan();
    s1b_rb_release_gpu(*me, true);  // 這一筆沒送到 B：退回（不讀暫存）
    me->b_done = true;
    ei_cut_lost(me->seq, true);
    if (b_fault_now() != BFault::None) me->b_synced = true;  // §DUAL-BFAIL：B 沒做這一筆，它那邊是舊內容，不讀回
    me->rp_b.clear();
    s1b_retire_slots(*me);
  }
  me->sent = true;
  g.s1b_last_sub = (int64_t) ts_a0;
  uint64_t seq = me->seq;
  // 停頓診斷：A、B 的 vkQueueSubmit2 各自花多久（超過 50 ms 才記）
  if (ts_a1 - ts_a0 > 50000000ull || ts_b1 - ts_b0 > 50000000ull) {
    timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    logfmt("[S1B-STALL] real=%ld.%03ld seq=%llu submit_A(uuid %02x%02x%02x%02x)=%.1f ms submit_B(uuid %02x%02x%02x%02x)=%.1f ms pre=%.1f ms", (long) rt.tv_sec, rt.tv_nsec / 1000000, (unsigned long long) seq,
      g.uuid_a[0], g.uuid_a[1], g.uuid_a[2], g.uuid_a[3], (ts_a1 - ts_a0) / 1e6, g.uuid_b[0], g.uuid_b[1], g.uuid_b[2], g.uuid_b[3], (ts_b1 - ts_b0) / 1e6, (ts_a0 - me->t_submit) / 1e6);
    g.s1b_stalls.push_back({(double) (ts_a1 - ts_a0) / 1e6, (double) (ts_b1 - ts_b0) / 1e6});
  }
  if (bsync) {
    // 同步（退路）：等 A 與 B，再信號應用程式的 semaphore 與 fence
    uint64_t tw0 = now_ns();
    VkResult wa = g.A.wait_fences ? g.A.wait_fences(devA(), 1, &fa, VK_TRUE, split_wait_ns()) : VK_ERROR_INITIALIZATION_FAILED;
    uint64_t tw1 = now_ns();
    VkResult wb = VK_SUCCESS;
    if (me->fb) wb = b_wait_fence(me->fb, fa);
    uint64_t tw2 = now_ns();
    if (tw2 - tw0 > 50000000ull) {
      timespec rt;
      clock_gettime(CLOCK_REALTIME, &rt);
      logfmt("等待過久 real=%ld.%03ld wait_A=%.1f ms wait_B=%.1f ms submits_a=%llu", (long) rt.tv_sec, rt.tv_nsec / 1000000, (tw1 - tw0) / 1e6, (tw2 - tw1) / 1e6, (unsigned long long) g.submits_a);
    }
    if (wa == VK_ERROR_DEVICE_LOST) return VK_ERROR_DEVICE_LOST;
    if (wb != VK_SUCCESS) {
      g.b_lost_n++;
      if (g.b_lost_n <= 4) logfmt("等 B 失敗 %d（停用 GPU B）", (int) wb);
      b_fault_raise(BFault::Hung, "vkWaitForFences (synchronous mode)", (int) wb);
    }
    s1b_poll();
    VkSubmitInfo2 empty {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    empty.signalSemaphoreInfoCount = (uint32_t) sigs.size();
    empty.pSignalSemaphoreInfos = sigs.empty() ? nullptr : sigs.data();
    if (fence) g.s1b_fence[K(fence)] = mine;
    s1b_note_signals(n, si, mine);
    lk.unlock();
    return g.A.queue_submit2(queue, 1, &empty, fence);
  }
  // 非同步：應用程式的 semaphore 已隨 A 的那筆提交；fence 用一筆空提交接在後面
  s1b_note_signals(n, si, mine);
  VkResult rf = VK_SUCCESS;
  if (fence) {
    g.s1b_fence[K(fence)] = mine;
    VkSubmitInfo2 empty {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    rf = g.A.queue_submit2(queue, 1, &empty, fence);
  }
  s1b_poll();
  if (g_mp.mode > 0 && (g_mp.pend_mask & 3) == 3) {
    g_mp.pend_mask = 0;
    g.present_calls++;
    bq_note_frame();
    g.mu.take_inner();
    const uint64_t eye_sc[2] = {g_mp.pend_eye_sc[0], g_mp.pend_eye_sc[1]};  // mp_present 中途會放鎖：先取下來再清
    g_mp.pend_eye_sc[0] = g_mp.pend_eye_sc[1] = 0;
    g_eiq.cur = std::exchange(g_eiq.fr, UINT64_MAX), g_eiq.cur_seq = seq;
    ei_cut_poll();  // §EYE-INTER：沒有擷取的幀也要核對
    mp_present(lk, queue, g_mp.pend_sc, eye_sc);
  } else if (g.s1b_nopresent && has_eye_draw) {
    // 不 present：這一筆當成一幀的結尾；多 pass 已在同一筆結算過就不再算第二幀
    if (!g.present_src && g.s1b_last_eye) {
      g.present_src = g.s1b_last_eye;
      logfmt("不 present 模式：並排 RT 取最後一張畫過的眼睛 RT img=%llx", (unsigned long long) K(g.s1b_last_eye));
    }
    g.present_calls++;
    bq_note_frame();
    g.mu.take_inner();
    s1b_present(lk, queue);
  }
  lk.unlock();
  return rf;
}

// ---------------------------------------------------------------- 應用程式等待／查詢：確認 A 做到哪裡

void s1b_after_fences(uint32_t n, const VkFence *fs, bool all_ok) {
  if (!g.out_local) return;
  S1bPts need;
  for (uint32_t i = 0; i < n; i++) {
    auto it = g.s1b_fence.find(K(fs[i]));
    if (it == g.s1b_fence.end()) continue;
    if (!all_ok && !(g.A.fence_status && g.A.fence_status(devA(), fs[i]) == VK_SUCCESS)) continue;
    for (auto &p : it->second) s1b_pt_add(need, p.q, p.seq);
  }
  s1b_observe(std::move(need));
}

void s1b_after_sem(VkSemaphore sem, uint64_t reached) {
  auto it = g.s1b_sem.find(K(sem));
  if (it == g.s1b_sem.end()) return;
  S1bPts need;
  for (auto &g0 : it->second)
    if (g0.val && g0.val <= reached)
      for (auto &p : g0.pts) s1b_pt_add(need, p.q, p.seq);
  s1b_observe(std::move(need));
}

// 應用程式的 semaphore 只在 A 上；記下哪些是 timeline
VKAPI_ATTR VkResult VKAPI_CALL CreateSem(VkDevice dev, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *ac, VkSemaphore *out) {
  hit("vkCreateSemaphore");
  auto fn = (PFN_vkCreateSemaphore) g.next_gdpa(dev, "vkCreateSemaphore");
  VkResult r = fn(dev, ci, ac, out);
  for (auto *n = (const VkBaseInStructure *) ci->pNext; r == VK_SUCCESS && n; n = n->pNext)
    if (n->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO && ((const VkSemaphoreTypeCreateInfo *) n)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) {
      std::lock_guard lk(g.mu);
      g.timeline[K(*out)] = ((const VkSemaphoreTypeCreateInfo *) n)->initialValue;
    }
  return r;
}
VKAPI_ATTR void VKAPI_CALL DestroySem(VkDevice dev, VkSemaphore h, const VkAllocationCallbacks *ac) {
  {
    std::lock_guard lk(g.mu);
    g.timeline.erase(K(h));
    g.s1b_sem.erase(K(h));
  }
  ((PFN_vkDestroySemaphore) g.next_gdpa(dev, "vkDestroySemaphore"))(dev, h, ac);
}

VKAPI_ATTR VkResult VKAPI_CALL WaitSems(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout) {
  TwWait _tw(TwKind::Sem, tw_table());  // §THREAD-WAIT
  hit("vkWaitSemaphores");
  if (!g.s1b_wait_sems && g.next_gdpa) g.s1b_wait_sems = (PFN_vkWaitSemaphores) g.next_gdpa(dev, "vkWaitSemaphores");
  if (!g.s1b_wait_sems) g.s1b_wait_sems = (PFN_vkWaitSemaphores) (g.next_gdpa ? g.next_gdpa(dev, "vkWaitSemaphoresKHR") : nullptr);
  if (!g.s1b_wait_sems) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = g.s1b_wait_sems(dev, wi, timeout);
  if (r == VK_SUCCESS && wi && g.out_local) {
    HostLock lk(g.mu);
    bool any = (wi->flags & VK_SEMAPHORE_WAIT_ANY_BIT) != 0;
    if (!g.s1b_sem_val && g.next_gdpa) g.s1b_sem_val = (PFN_vkGetSemaphoreCounterValue) g.next_gdpa(dev, "vkGetSemaphoreCounterValue");
    for (uint32_t i = 0; i < wi->semaphoreCount; i++) {
      uint64_t v = wi->pValues[i];
      if (any && g.s1b_sem_val) g.s1b_sem_val(dev, wi->pSemaphores[i], &v);
      s1b_after_sem(wi->pSemaphores[i], v);
    }
  }
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL SemVal(VkDevice dev, VkSemaphore sem, uint64_t *v) {
  hit("vkGetSemaphoreCounterValue");
  if (!g.s1b_sem_val && g.next_gdpa) g.s1b_sem_val = (PFN_vkGetSemaphoreCounterValue) g.next_gdpa(dev, "vkGetSemaphoreCounterValue");
  if (!g.s1b_sem_val && g.next_gdpa) g.s1b_sem_val = (PFN_vkGetSemaphoreCounterValue) g.next_gdpa(dev, "vkGetSemaphoreCounterValueKHR");
  if (!g.s1b_sem_val) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = g.s1b_sem_val(dev, sem, v);
  if (r == VK_SUCCESS && v && g.out_local) {
    HostLock lk(g.mu);
    s1b_after_sem(sem, *v);
  }
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL InvalMem(VkDevice dev, uint32_t n, const VkMappedMemoryRange *rs) {
  TwWait _tw(TwKind::Map, tw_table());  // §THREAD-WAIT
  HostLock lk(g.mu);
  hit("vkInvalidateMappedMemoryRanges");
  if (!g.s1b_inval_a && g.next_gdpa) g.s1b_inval_a = (PFN_vkInvalidateMappedMemoryRanges) g.next_gdpa(dev, "vkInvalidateMappedMemoryRanges");
  if (g.out_local) s1b_poll();
  return g.s1b_inval_a ? g.s1b_inval_a(dev, n, rs) : VK_SUCCESS;
}

// 收場：等 A、B 與擷取都做完
void s1b_drain_all(std::unique_lock<DevMu> *lk) {
  if (!g.out_local) return;
  for (auto &s : g.s1b_subs) {
    if (!s.a_done && s.fa && g.A.wait_fences) g.A.wait_fences(devA(), 1, &s.fa, VK_TRUE, split_wait_ns());
    if (!s.b_done && s.fb) b_wait_fence(s.fb, s.fa);
  }
  s1b_poll();
  s1b_cap_drain(lk);
}

// 關裝置前先讓這個裝置的兩條擷取執行緒做完手上的工作並結束（不可以持有 g.mu 呼叫）
void s1b_stop_workers() {
  std::unique_lock ck(g.s1b_cmu);
  g.s1b_cquit = true;
  g.s1b_ccv.notify_all();
  g.s1b_ccv.wait_for(ck, std::chrono::seconds(10), [&] { return g.s1b_calive == 0; });
  g.s1b_cthr = false;
}

// §DUAL-READBACK：釋放某一張卡的暫存環、映射與 layer 自己的 command pool。
// call_driver=false：裝置已遺失／切斷，只丟紀錄，物件像其他 B 物件一樣留到行程結束（不可以呼叫已經換成空函式的驅動）。
void s1b_rb_destroy_gpu_resources(bool on_b, VkDevice dev, bool call_driver) {
  Disp &d = own_disp(on_b);
  for (auto &sl : g.rb_stage[on_b].slot) {
    if (call_driver && dev) {
      if (sl.ptr && sl.mem && d.unmap_mem) d.unmap_mem(dev, sl.mem);
      if (sl.mem && d.free_mem) d.free_mem(dev, sl.mem, nullptr);
      if (sl.buf && d.destroy_buffer) d.destroy_buffer(dev, sl.buf, nullptr);
    }
    sl = {};
  }
  for (auto &kv : g.rb_pools[on_b]) {
    if (call_driver && dev && kv.second.pool && d.destroy_cpool) d.destroy_cpool(dev, kv.second.pool, nullptr);
    kv.second = {};
  }
  g.rb_pools[on_b].clear();
  g.rb_stage[on_b].ring.reset();
}

// 停用第二張卡之後（已 drain B）：B 的暫存與別名 buffer 不再需要，B 還活著就現在還給驅動，壞掉的就丟紀錄
void s1b_rb_drop_b_after_split() {
  s1b_rb_abort_gpu(true);
  const bool can = !g.b_gone && g.dev_b && g.B.destroy_buffer;
  s1b_rb_destroy_gpu_resources(true, g.dev_b, can);
  for (auto &kv : g.mems) {
    if (kv.second.alias_b) {
      if (can) g.B.destroy_buffer(g.dev_b, kv.second.alias_b, nullptr);
      kv.second.alias_b = VK_NULL_HANDLE;
    }
  }
}

// 應用程式關掉被鏡像的裝置：A 的 handle 全部作廢（呼叫端已持有 g.mu，vkDestroyDevice 前）
void s1b_reset_dev() {
  if (!g.out_local) return;
  upload_wait_all();  // §UPLOAD-PAR：拆掉任何影子／映射之前先把輔助執行緒的拷貝做完
  for (auto &s : g.s1b_subs) {
    if (!s.a_done && s.fa && g.A.wait_fences) g.A.wait_fences(devA(), 1, &s.fa, VK_TRUE, split_wait_ns());
    if (!s.b_done && s.fb) s1b_wait_fb(s.fb, "關裝置");
  }
  if (b_dead()) b_cut();  // §DUAL-BFAIL：收場時才發現 B 不回應：下面的銷毀一樣不做
  for (auto &s : g.s1b_subs) s.b_done = true;  // 上面已經等過
  if (rptime_cfg()) {
    for (auto &s : g.s1b_subs) {
      if (!s.rp_a.empty()) rptime_enqueue_done(0, s.frame, s.rp_a);
      if (!s.rp_b.empty()) rptime_enqueue_done(1, s.frame, s.rp_b);
    }
    rptime_poll(true);
  }
  s1b_run_dead();
  s1b_rb_abort_gpu(false);
  s1b_rb_abort_gpu(true);
  for (auto &s : g.s1b_subs) {
    if (s.fa && g.A.destroy_fence) g.A.destroy_fence(devA(), s.fa, nullptr);
    if (s.fb) g.s1b_fpool[1].push_back(s.fb);
  }
  g.s1b_subs.clear();
  for (VkFence f : g.s1b_fpool[0])
    if (g.A.destroy_fence) g.A.destroy_fence(devA(), f, nullptr);
  g.s1b_fpool[0].clear();
  // §DUAL-READBACK：A 的暫存與別名 buffer 在 A 的裝置還活著時釋放；B 的由 destroy_b_objects 放（B 已切斷就只丟紀錄）
  s1b_rb_destroy_gpu_resources(false, devA(), true);
  if (g.b_gone || !g.dev_b) s1b_rb_destroy_gpu_resources(true, g.dev_b, false);
  for (auto &kv : g.mems) {
    if (kv.second.alias_a && g.A.destroy_buffer) g.A.destroy_buffer(devA(), kv.second.alias_a, nullptr);
    kv.second.alias_a = VK_NULL_HANDLE;
    s1b_free_shadow(kv.second);
  }
  g.own.clear();
  g.s1b_cbw.clear();
  g.s1b_bind.clear();
  g.s1b_bufsz.clear();
  g.s1b_bufuse.clear();
  g.s1b_fence.clear();
  g.s1b_qlast.clear();
  g.s1b_sem.clear();
  pv_drop(false, devA());  // §DUAL-VERIFY：第一張卡上的縮圖資源
  qd_drop(false, devA());  // §DUAL-QUAD
  for (int k = 0; k < 3; k++) {
    g.s1b_capcb[0][k] = VK_NULL_HANDLE;
    g.s1b_capfen[0][k] = VK_NULL_HANDLE;
  }
  g.s1b_copy_qp = nullptr;
  g.s1b_wait_sems = nullptr;
  g.s1b_sem_val = nullptr;
  g.s1b_inval_a = nullptr;
}

void s1b_dump_caps(const char *stats_path) {
  if (!g.out_local || g.s1b_capt.empty()) return;
  std::string t = "tick,t_app,t_claim,ready0,ready1\n";
  char b[160];
  for (auto &c : g.s1b_capt) {
    snprintf(b, sizeof b, "%llu,%lld,%lld,%lld,%lld\n", (unsigned long long) c.tick, (long long) c.t_app, (long long) c.t_claim, (long long) c.ready[0], (long long) c.ready[1]);
    t += b;
  }
  log_push(2, std::string(stats_path) + ".caps.csv", std::move(t));
}

std::vector<std::string> s1b_stats_lines() {
  std::vector<std::string> out;
  if (!g.out_local) return out;
  char b[640];
  snprintf(b, sizeof b,
    "s1b b_mode=%s b_lag_max=%llu b_lag_raw_max=%llu a_lag_max=%llu bp_waits=%llu upload_b_waits=%llu readback_b_waits=%llu slot_waits=%llu subs_inflight_end=%zu nopresent=%d",
    s1b_bsync() ? "sync" : "async", (unsigned long long) g.s1b_lag_max, (unsigned long long) g.s1b_lag_raw_max, (unsigned long long) g.s1b_a_lag_max,
    (unsigned long long) g.s1b_bp_waits, (unsigned long long) g.s1b_up_waits, (unsigned long long) g.s1b_rb_b_waits, (unsigned long long) g.s1b_slot_waits,
    g.s1b_subs.size(), g.s1b_nopresent ? 1 : 0);
  out.push_back(b);
  snprintf(b, sizeof b, "s1b readback_bytes_A=%llu readback_bytes_B=%llu readback_ranges=%llu (B %llu) map_pull_bytes=%llu exact_blocks=%llu cpu_dirty_kept_bytes=%llu b_wait_fail=%llu xqueue_waits=%llu late_fence_waits=%llu deferred_destroy=%llu (left %zu) desc_waits=%llu",
    (unsigned long long) g.s1b_rb_a, (unsigned long long) g.s1b_rb_b, (unsigned long long) g.s1b_rb_ranges, (unsigned long long) g.s1b_rb_b_ranges,
    (unsigned long long) g.s1b_map_init, (unsigned long long) g.s1b_exact_blk, (unsigned long long) g.s1b_kept, (unsigned long long) g.s1b_wait_to, (unsigned long long) g.s1b_xq_waits, (unsigned long long) g.s1b_fa_waits, (unsigned long long) g.s1b_deferred, g.s1b_dead.size(), (unsigned long long) g.s1b_desc_waits);
  out.push_back(b);
  snprintf(b, sizeof b, "s1b submits A=%llu B=%llu cb_not_sent_to_b=%llu shadow_slot_miss=%llu log_lines=%llu log_dropped=%llu log_queue_max=%llu dirty_scan=%s n=%llu avg_us=%.1f pages=%llu fail=%llu",
    (unsigned long long) g.submits_a, (unsigned long long) g.submits_b, (unsigned long long) g.b_skip_n, (unsigned long long) g.missed["vkBeginCommandBuffer.slot"],
    (unsigned long long) lq().total, (unsigned long long) lq().dropped, (unsigned long long) lq().qmax,
    g_wp.ok ? g_wp.name : "memcmp", (unsigned long long) g_wp.scans, g_wp.scans ? g_wp.scan_ns / 1e3 / g_wp.scans : 0.0, (unsigned long long) g_wp.pages, (unsigned long long) g_wp.fail);
  out.push_back(b);
  snprintf(b, sizeof b, "s2a img_rects_max=%llu img_compacts=%llu img_cs_keep=%llu fmt_unknown=%llu resubmit_b=%llu resubmit_miss=%llu wait_before_signal=%llu bda_same=%llu bda_diff=%llu bda_retry=%llu bda_alloc_fail=%llu pnext_drop=%llu lost_right=%llu b_bad_cb=%llu split_off=%d %s", (unsigned long long) g.img_rect_max, (unsigned long long) g.img_compacts, (unsigned long long) g.img_cs_keep, (unsigned long long) g.fmt_unknown,
    (unsigned long long) g.resubmit_b, (unsigned long long) g.resubmit_miss, (unsigned long long) g.wait_before_signal, (unsigned long long) g.bda_same, (unsigned long long) g.bda_diff, (unsigned long long) g.bda_retry, (unsigned long long) g.bda_alloc_fail, (unsigned long long) g.gen_pnext_drop, (unsigned long long) g.lost_right, (unsigned long long) g.b_bad_n, g.split_off ? 1 : 0, g.split_off_why.c_str());
  out.push_back(b);
  auto st = [&](const char *name, std::vector<double> v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto pc = [&](double p) { return v[std::min(v.size() - 1, (size_t) (p * (v.size() - 1) + 0.5))]; };
    snprintf(b, sizeof b, "%s n=%zu avg=%.3f p50=%.3f p99=%.3f max=%.3f", name, v.size(), sum / v.size(), pc(0.5), pc(0.99), v.back());
    out.push_back(b);
  };
  {
    int na = 0, nb = 0;
    double ma = 0, mb = 0;
    for (auto &p : g.s1b_stalls) {
      if (p.first > 50) na++, ma = std::max(ma, p.first);
      if (p.second > 50) nb++, mb = std::max(mb, p.second);
    }
    snprintf(b, sizeof b, "s1b submit_stalls(>50ms) A=%d max=%.1f ms B=%d max=%.1f ms（A＝uuid %02x%02x%02x%02x，B＝uuid %02x%02x%02x%02x）", na, ma, nb, mb, g.uuid_a[0], g.uuid_a[1], g.uuid_a[2], g.uuid_a[3], g.uuid_b[0], g.uuid_b[1], g.uuid_b[2], g.uuid_b[3]);
    out.push_back(b);
  }
  st("s1b b_lag_frames", g.s1b_lag_hist);
  st("s1b backpressure_wait_ms", g.s1b_bp_ms);
  st("s1b upload_wait_b_ms", g.s1b_up_ms);
  st("s1b capture_slot_wait_ms", g.s1b_capwait_ms);
  return out;
}

// 關裝置：把 B 上這個 layer 建的物件全部銷毀（呼叫端已等 B 閒置）。順序：先用到別人的、再被用的。
void destroy_b_objects(VkDevice db) {
  if (g.rptime) rptime_destroy_dev(1);
  pv_drop(true, db);  // §DUAL-VERIFY
  qd_drop(true, db);  // §DUAL-QUAD
  Disp &d = g.B;
  s1b_rb_abort_gpu(true);
  s1b_rb_destroy_gpu_resources(true, db, true);
  auto each = [&](auto &m, auto fn, auto tag) {
    using T = decltype(tag);
    if (fn)
      for (auto &kv : m)
        if (kv.second) fn(db, as_h<T>(kv.second), nullptr);
    m.clear();
  };
  for (auto &kv : g.cbs)
    for (int k = 0; k < kv.second.ring_n; k++)
      if (kv.second.ring_fence[k] && d.destroy_fence) d.destroy_fence(db, kv.second.ring_fence[k], nullptr);
  g.cbs.clear();
  g.cb_gen++;
  each(g.cpools, d.destroy_cpool, VkCommandPool {});
  if (g.split_pool_b && d.destroy_cpool) d.destroy_cpool(db, g.split_pool_b, nullptr);
  if (g.split_fence_b && d.destroy_fence) d.destroy_fence(db, g.split_fence_b, nullptr);
  // §VR-DUALGPU B5：停分眼之後右眼的擷取環已搬到第一張卡（第二張卡上的舊環在搬的時候就放掉了），不是這張卡的東西
  for (int s = 0; s < 3 && !g.cap_eye1_on_a; s++) {
    if (g.s1b_capfen[1][s] && d.destroy_fence) d.destroy_fence(db, g.s1b_capfen[1][s], nullptr);
    if (g.cap_img[1][s] && d.destroy_image) d.destroy_image(db, g.cap_img[1][s], nullptr);
    if (g.cap_mem[1][s] && d.free_mem) d.free_mem(db, g.cap_mem[1][s], nullptr);
  }
  for (int e = 0; e < 2; e++)
    if (g.cap_scale_tmp[e].on_b) drop_scale_tmp_eye(e, db);
  for (VkFence f : g.s1b_fpool[1])
    if (d.destroy_fence) d.destroy_fence(db, f, nullptr);
  g.s1b_fpool[1].clear();
  for (auto &kv : g.fences)
    if (kv.second.b && d.destroy_fence) d.destroy_fence(db, kv.second.b, nullptr);
  g.fences.clear();
  if (d.gdpa)
    if (auto ds = (PFN_vkDestroySemaphore) d.gdpa(db, "vkDestroySemaphore"))
      for (auto &kv : g.s1b_bq)
        if (kv.second.sem) ds(db, kv.second.sem, nullptr);
  g.s1b_bq.clear();
  each(g.pipes, d.destroy_pipe, VkPipeline {});
  each(g.shaders, d.destroy_shader, VkShaderModule {});
  for (auto &kv : g.dpool_x) {
    if (kv.second->b) bpool_free(kv.second->b);
    for (auto p : kv.second->spare) bpool_free(p);
    kv.second->b = nullptr;
    kv.second->spare.clear();
  }
  for (auto l : g.dead_dsls)
    if (d.destroy_dsl) d.destroy_dsl(db, l, nullptr);
  g.dead_dsls.clear();
  each(g.playouts, d.destroy_playout, VkPipelineLayout {});
  each(g.dsls, d.destroy_dsl, VkDescriptorSetLayout {});
  for (auto &kv : g.fbs)
    if (kv.second.b && d.destroy_fb) d.destroy_fb(db, kv.second.b, nullptr);
  g.fbs.clear();
  each(g.rps, d.destroy_rp, VkRenderPass {});
  each(g.samplers, d.destroy_sampler, VkSampler {});
  for (VkQueryPool p : g.q_pools)
    if (d.destroy_qp) d.destroy_qp(db, p, nullptr);
  g.q_pools.clear();
  g.q_free.clear();
  g.q_rel.clear();
  for (auto &kv : g.qps)
    if (kv.second.b && d.destroy_qp) d.destroy_qp(db, kv.second.b, nullptr);
  g.qps.clear();
  gen_destroy_b(db);
  for (auto &kv : g.views)
    if (kv.second.b && d.destroy_view) d.destroy_view(db, kv.second.b, nullptr);
  g.views.clear();
  for (auto &kv : g.vs_lazy)  // B 上延後、一直沒配置的影像（viple_layer_vsave.inc）
    if (kv.second.b && d.destroy_image) d.destroy_image(db, kv.second.b, nullptr);
  g.vs_lazy.clear();
  for (auto &kv : g.images) {
    if (kv.second.b && d.destroy_image) d.destroy_image(db, kv.second.b, nullptr);
    if (kv.second.mem_b && d.free_mem) d.free_mem(db, kv.second.mem_b, nullptr);
  }
  g.images.clear();
  each(g.buffers, d.destroy_buffer, VkBuffer {});
  if (g.split_buf_b && d.destroy_buffer) d.destroy_buffer(db, g.split_buf_b, nullptr);
  for (auto &kv : g.mems) {
    if (kv.second.alias_b && d.destroy_buffer) d.destroy_buffer(db, kv.second.alias_b, nullptr);
    kv.second.alias_b = VK_NULL_HANDLE;
    if (kv.second.b && d.free_mem) d.free_mem(db, kv.second.b, nullptr);
  }
  g.mems.clear();
  g.b_bar_used.store(0, std::memory_order_relaxed);
  own_hold_release("device destroy", db);
  pre_ring_drop(1, "device destroy", db);  // §DUAL-RING-EARLY
  if (g.split_mem_b && d.free_mem) d.free_mem(db, g.split_mem_b, nullptr);
}
