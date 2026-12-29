// SPDX-License-Identifier: GPL-3.0-only
// 第 2b 階段：occlusion query。兩張卡各只算自己畫的那一半，結果相加才是完整的樣本數。
//   - 第一張卡照應用程式的寫法錄 begin／end。
//   - 第二張卡上用 layer 自己的 query 池：應用程式的 query 正在進行、而且那一層繪圖的目標是眼睛 RT 時，
//     在那一層裡開始、結束一段（一個 query 跨好幾層就有好幾段）。一段用掉一個「格子」，重設只由主機做，
//     第二張卡做完目前送出的工作之後才重用，所以和應用程式重設 query 的時機無關。
//   - 其他 RT（陰影、縮小的深度…）兩張卡都畫同一份，樣本數只取第一張卡，不加。
//   - 跨中線的 draw：query 期間每張卡用 scissor 夾成自己那一半，才不會兩邊都算到同一個像素。
//     應用程式沒有動態 scissor 時夾不了，兩邊都算（結果偏大＝偏向看得到），計數 q_noclip。
//   - 重設、格子、拷貝先記在 command buffer 上，送出時依序套用；應用程式還沒送出新的重設之前，讀到的仍是上一次的結果。
// 限制：驗證模式（VERIFY、§DUAL-VERIFY 核對中的 command buffer）第一張卡兩眼都畫、樣本數已經完整，不加第二張卡的樣本；眼睛深度縮小後再測的 query，右半的深度在第一張卡上不完整，偏向看得到。

constexpr uint32_t kQPool = 4096;

void s2b_enable_hqr(VkDeviceCreateInfo &ci, VkPhysicalDeviceHostQueryResetFeatures &f) {
  for (auto &n : g.feat_nodes) {
    auto *b = (VkBaseOutStructure *) n.data();
    if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
      ((VkPhysicalDeviceVulkan12Features *) b)->hostQueryReset = VK_TRUE;
      return;
    }
    if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES) {
      ((VkPhysicalDeviceHostQueryResetFeatures *) b)->hostQueryReset = VK_TRUE;
      return;
    }
  }
  f.hostQueryReset = VK_TRUE;
  f.pNext = (void *) ci.pNext;
  ci.pNext = &f;
}

void s2b_recycle() {
  if (g.q_rel.empty()) return;
  uint64_t lim = UINT64_MAX;
  for (auto &s : g.s1b_subs)
    if (!s.b_done || !s.qcopies.empty()) {
      lim = s.seq;
      break;
    }
  while (!g.q_rel.empty() && g.q_rel.front().first < lim) {
    g.q_free.push_back(g.q_rel.front().second);
    g.q_rel.pop_front();
  }
}

int s2b_slot() {
  if (g.q_free.empty()) s1b_poll();
  if (!g.q_reset_b && g.B.gdpa) {
    g.q_reset_b = (PFN_vkResetQueryPool) g.B.gdpa(g.dev_b, "vkResetQueryPool");
    if (!g.q_reset_b) g.q_reset_b = (PFN_vkResetQueryPool) g.B.gdpa(g.dev_b, "vkResetQueryPoolEXT");
  }
  if (!g.q_reset_b) return -1;
  if (g.q_free.empty()) {
    VkQueryPoolCreateInfo ci {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_OCCLUSION;
    ci.queryCount = kQPool;
    VkQueryPool p = VK_NULL_HANDLE;
    if (!g.B.create_qp || g.q_pools.size() >= 64 || g.B.create_qp(g.dev_b, &ci, nullptr, &p) != VK_SUCCESS) return -1;
    for (int i = (int) kQPool - 1; i >= 0; i--) g.q_free.push_back((int) (g.q_pools.size() * kQPool) + i);
    g.q_pools.push_back(p);
  }
  int s = g.q_free.back();
  g.q_free.pop_back();
  g.q_reset_b(g.dev_b, g.q_pools[(size_t) s / kQPool], (uint32_t) s % kQPool, 1);
  return s;
}

void s2b_release(Qp &q, uint32_t first, uint32_t n) {
  for (uint32_t i = first; i < first + n && i < q.slots.size(); i++) {
    for (int s : q.slots[i]) g.q_rel.push_back({g.s1b_seq, s});
    q.slots[i].clear();
  }
}

// command buffer 重錄或丟掉：沒送出過的格子放回去（送出過的歸 query 管）
void s2b_cb_drop(Cb *c) {
  if (!c->q_sent)
    for (auto &o : c->qops)
      if (o.kind == 1) g.q_rel.push_back({g.s1b_seq, o.slot});
  c->qops.clear();
  c->q_sent = false;
}

void s2b_seg_begin(Cb *c, QActive &a) {
  // 代用繪圖層（xfb_rp）沒有深度附件，在裡面算的樣本數不對
  if (a.slot >= 0 || c->xfb_rp || !c->rp_eye || !c->inside_rp || !c->b_recording || !c->b_rp || !c->b_ok || g.verify || c->pv_a || g.split_off || g.b_failed) return;
  auto f = fn2<PFN_vkCmdBeginQuery>(2, "vkCmdBeginQuery");
  if (!f.b || (a.slot = s2b_slot()) < 0) {
    if (g.q_b_none++ == 0) logf("第二張卡開不了 occlusion query，這段只算第一張卡");
    return;
  }
  bq_call(f.b, c->b, g.q_pools[(size_t) a.slot / kQPool], (uint32_t) a.slot % kQPool, a.fl);
  g.q_segs++;
}
void s2b_seg_end(Cb *c, QActive &a) {
  if (a.slot < 0) return;
  auto f = fn2<PFN_vkCmdEndQuery>(3, "vkCmdEndQuery");
  if (f.b && c->b_recording) bq_call(f.b, c->b, g.q_pools[(size_t) a.slot / kQPool], (uint32_t) a.slot % kQPool);
  c->qops.push_back({1, K(a.qp), a.q, 1, a.slot, 0, 0, 0, 0});
  a.slot = -1;
}
void s2b_rp_begin(Cb *c) {
  for (auto &a : c->aq) s2b_seg_begin(c, a);
}
void s2b_rp_end(Cb *c) {
  for (auto &a : c->aq) s2b_seg_end(c, a);
}

VKAPI_ATTR void VKAPI_CALL BeginQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, VkQueryControlFlags fl) {
  std::lock_guard lk(g.mu);
  hit("vkCmdBeginQuery");
  if (Cb *c = cb_of(cb)) {
    if (c->ei_q >= 0) ei_cov_end(c);  // §EYE-INTER：同一種 query 不能同時開兩個
    if (c->ei_cut.id) ei_cut_end(c);
    if (g.nvk_log && c->nvk_rp) nvk_stat(kNvkQuery, 1);
    auto it = g.qps.find(K(qp));
    if (it != g.qps.end() && !it->second.slots.empty()) {
      c->aq.push_back({qp, q, fl, -1});
      s2b_seg_begin(c, c->aq.back());
    } else c->q_active++;
  }
  fn2<PFN_vkCmdBeginQuery>(2, "vkCmdBeginQuery").a(cb, qp, q, fl);
}
VKAPI_ATTR void VKAPI_CALL EndQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q) {
  std::lock_guard lk(g.mu);
  hit("vkCmdEndQuery");
  if (Cb *c = cb_of(cb)) {
    bool occ = false;
    for (size_t i = 0; i < c->aq.size(); i++)
      if (c->aq[i].qp == qp && c->aq[i].q == q) {
        s2b_seg_end(c, c->aq[i]);
        c->aq.erase(c->aq.begin() + (long) i);
        occ = true;
        break;
      }
    if (!occ && c->q_active > 0) c->q_active--;
  }
  fn2<PFN_vkCmdEndQuery>(3, "vkCmdEndQuery").a(cb, qp, q);
}
VKAPI_ATTR void VKAPI_CALL ResetQP(VkDevice dev, VkQueryPool qp, uint32_t first, uint32_t n) {
  {
    std::lock_guard lk(g.mu);
    hit("vkResetQueryPool");
    if (auto it = g.qps.find(K(qp)); it != g.qps.end()) s2b_release(it->second, first, n);
  }
  auto f = (PFN_vkResetQueryPool) g.next_gdpa(dev, "vkResetQueryPool");
  if (!f) f = (PFN_vkResetQueryPool) g.next_gdpa(dev, "vkResetQueryPoolEXT");
  f(dev, qp, first, n);
}

// ---------------------------------------------------------------- 跨中線的 draw

void s2b_set_sc(Cb *c, bool on_b, uint32_t n, const VkRect2D *sc) {
  VkCommandBuffer cb = on_b ? c->b : c->app;
  Disp &d = on_b ? g.B : g.A;  // 應用程式的 command buffer：第二張卡走佇列
  if (!cb) return;
  if (c->sc_wc) {
    if (d.cmd_sc_count) d.cmd_sc_count(cb, n, sc);
  } else if (d.cmd_scissor) d.cmd_scissor(cb, 0, n, sc);
}
// 跨中線的 draw：每張卡的 scissor 夾成自己那一半（A＝[0,mid)、B＝[mid,w)）。query 期間（s2b_clip）與 §SBS-ISR 共用。
// mask：bit0＝夾 A、bit1＝夾 B（VERIFY 時當參考的那張不夾，維持應用程式的 scissor）
bool s2b_clip_halves(Cb *c, int mask) {
  if (!c->nsc || c->nsc > 8) return false;
  const int32_t mid = (int32_t) (c->render_w / 2);
  for (int b = 0; b < 2; b++) {
    if (!(mask & (1 << b))) {
      s2b_set_sc(c, b, c->nsc, c->scissors);
      continue;
    }
    VkRect2D r[8];
    for (uint32_t i = 0; i < c->nsc; i++) {
      r[i] = c->scissors[i];
      int32_t x0 = r[i].offset.x, x1 = (int32_t) std::min<int64_t>((int64_t) x0 + r[i].extent.width, c->render_w);
      if (b) x0 = std::max(x0, mid);
      else x1 = std::min(x1, mid);
      r[i].offset.x = x0;
      r[i].extent.width = x1 > x0 ? (uint32_t) (x1 - x0) : 0;
    }
    s2b_set_sc(c, b, c->nsc, r);
  }
  c->clip_dirty = true;
  return true;
}
bool s2b_clip(Cb *c) {
  bool seg = false;
  for (auto &a : c->aq)
    if (a.slot >= 0) seg = true;
  if (!seg) return false;
  if (!c->nsc || c->nsc > 8) {
    if (g.q_noclip++ == 0) logf("query 期間跨中線的 draw 沒有動態 scissor，兩張卡都算整張（結果偏大）");
    return false;
  }
  s2b_clip_halves(c);
  g.q_clip++;
  return true;
}
void s2b_unclip(Cb *c) {
  for (int b = 0; b < 2; b++) s2b_set_sc(c, b, c->nsc, c->scissors);
  c->clip_dirty = false;
}

// ---------------------------------------------------------------- 送出與結果

void s2b_submit_ops(S1bSub &sub, Cb *c) {
  for (auto &o : c->qops) {
    auto it = g.qps.find(o.pool);
    if (o.kind == 0) {
      if (it != g.qps.end()) s2b_release(it->second, o.first, o.n);
    } else if (o.kind == 1) {
      if (g.q_seq.size() < g.q_pools.size() * kQPool) g.q_seq.resize(g.q_pools.size() * kQPool);
      g.q_seq[(size_t) o.slot] = sub.seq;
      if (it != g.qps.end() && o.first < it->second.slots.size()) it->second.slots[o.first].push_back(o.slot);
      else if (!c->q_sent) g.q_rel.push_back({g.s1b_seq, o.slot});
    } else if (it != g.qps.end()) {
      for (uint32_t i = 0; i < o.n; i++)
        if (o.first + i < it->second.slots.size() && !it->second.slots[o.first + i].empty())
          sub.qcopies.push_back({o.mem, o.off + o.stride * i, (o.fl & VK_QUERY_RESULT_64_BIT) != 0, it->second.slots[o.first + i]});
    }
  }
  c->q_sent = true;
}
// 同一條 command buffer 不重錄就再送：B 已經做完（呼叫端等過），格子由主機重設後再用一次
void s2b_resend(Cb *c) {
  for (auto &o : c->qops)
    if (o.kind == 1 && g.q_reset_b) g.q_reset_b(g.dev_b, g.q_pools[(size_t) o.slot / kQPool], (uint32_t) o.slot % kQPool, 1);
}

// 第二張卡上這些格子的總和；還沒好回 false。
// 那一筆提交在第二張卡已經做完（或根本沒送過去：停用分眼、影子不完整）卻還是沒有結果：當成 0，不然輪詢的程式會等到天荒地老。
bool s2b_sum(const std::vector<int> &slots, uint64_t *sum) {
  if (!g.B.get_query) return true;
  for (int s : slots) {
    uint64_t v[2] {};
    auto get = [&] { g.B.get_query(g.dev_b, g.q_pools[(size_t) s / kQPool], (uint32_t) s % kQPool, 1, sizeof v, v, sizeof v, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT); };
    get();
    if (!v[1]) {
      const uint64_t seq = (size_t) s < g.q_seq.size() ? g.q_seq[(size_t) s] : 0;
      if (!g.split_off && !g.b_failed)
        for (auto &x : g.s1b_subs)
          if (x.seq == seq && !x.b_done) return false;
      get();
      if (!v[1] && g.q_lost++ < 4) logf("第二張卡的 query 沒有結果（那一段沒有送過去），當成 0");
    }
    if (v[1]) *sum += v[0];
  }
  return true;
}

VkResult s2b_get_query(std::unique_lock<DevMu> &lk, VkDevice dev, VkQueryPool qp, uint32_t first, uint32_t count, VkDeviceSize sz, void *data, VkDeviceSize stride, VkQueryResultFlags fl, TwQuery *twq) {
  lk.unlock();
  VkResult r = g.A.get_query ? g.A.get_query(dev, qp, first, count, sz, data, stride, fl) : VK_ERROR_INITIALIZATION_FAILED;
  if (r != VK_SUCCESS && (r != VK_NOT_READY || count == 1)) return r;  // 第一張卡都還沒好，不必問第二張
  lk.lock();
  s1b_poll();
  // DXVK 會輪詢，第二張卡還沒好就回「還沒好」；其他程式可能等過 fence 就假設結果一定有，所以等
  const bool wait = (fl & VK_QUERY_RESULT_WAIT_BIT) || (r == VK_SUCCESS && g.engine != "DXVK" && !(fl & (VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_PARTIAL_BIT)));
  const bool w64 = (fl & VK_QUERY_RESULT_64_BIT) != 0;
  for (uint32_t i = 0; i < count; i++) {
    auto it = g.qps.find(K(qp));
    if (it == g.qps.end() || first + i >= it->second.slots.size()) break;
    if (it->second.slots[first + i].empty()) continue;
    std::vector<int> sl = it->second.slots[first + i];
    uint64_t add = 0, t0 = now_ns();
    bool ok = s2b_sum(sl, &add);
    if (!ok && wait) {
      if (twq) twq->promote();  // §THREAD-WAIT：layer 自己在這裡等第二張卡的 query 結果，Query 格開始計時
      g.q_waits++;
      while (!ok && now_ns() - t0 < split_wait_ns()) {
        // 等久了就改成等 fence：B 卡住時由它判斷（§DUAL-BFAIL），切斷之後 s2b_sum 會當成沒有結果、離開這裡
        if (now_ns() - t0 > 20000000ull && g.mu.depth == 1) s1b_wait_oldest_unlocked();
        lk.unlock();
        usleep(50);
        lk.lock();
        add = 0;
        ok = s2b_sum(sl, &add);
      }
      if (!ok && g.q_timeout++ < 4) logf("等第二張卡的 query 結果逾時，只回第一張卡的樣本數");
    }
    uint8_t *p = (uint8_t *) data + stride * i;
    if (w64) *(uint64_t *) p += add;
    else *(uint32_t *) p = (uint32_t) std::min<uint64_t>(UINT32_MAX, *(uint32_t *) p + add);
    if (!ok && !wait) {
      g.q_pending++;
      if (fl & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) {
        if (w64) ((uint64_t *) p)[1] = 0;
        else ((uint32_t *) p)[1] = 0;
      }
      r = VK_NOT_READY;
    }
  }
  return r;
}

// 讀回：A 那一份已經進了影子，這裡把第二張卡的樣本數加上去，並寫回兩張卡的記憶體（之後重新 Map 也是完整的值）
void s2b_finish_copies(S1bSub &s) {
  auto v = std::move(s.qcopies);
  s.qcopies.clear();
  for (auto &q : v) {
    auto it = g.mems.find(q.mem);
    uint64_t add = 0;
    if (it == g.mems.end() || !it->second.shadow || !s2b_sum(q.slots, &add) || !add) continue;
    Mem &m = it->second;
    const size_t n = q.w64 ? 8 : 4;
    if (q.at + n > m.size_a) continue;
    uint64_t x = 0;
    upload_wait_range(m.last, q.at, q.at + n);  // §UPLOAD-PAR：下面直接改 last 與第二張卡的映射
    memcpy(&x, (uint8_t *) m.last + q.at, n);
    x += add;
    std::unique_lock<std::mutex> snap_lk(g.rb_snap_mu, std::defer_lock);
    if (g.prescan_busy.load(std::memory_order_acquire) > 0) snap_lk.lock();
    for (void *p : {m.shadow, m.last, m.ptr_a, m.ptr_b})
      if (p) memcpy((uint8_t *) p + q.at, &x, n);
    s1b_rb_stale(m.key, q.at, q.at + n);
    g.q_copies++;
  }
}

// 結果拷進 buffer。給 CPU 讀的（主機看得到、不是間接繪製參數）：A 拷自己的，第二張卡的份等兩邊做完由 CPU 加。
// 給 GPU 用的（頂點數、條件繪製…）：兩張卡各只有一半的樣本數，做不到一致的結果 → 停用分眼。
VKAPI_ATTR void VKAPI_CALL CmdCopyQP(VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t n, VkBuffer dst, VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags fl) {
  std::lock_guard lk(g.mu);
  hit("vkCmdCopyQueryPoolResults");
  if (!g.s1b_copy_qp && g.next_gdpa && devA()) g.s1b_copy_qp = (PFN_vkCmdCopyQueryPoolResults) g.next_gdpa(devA(), "vkCmdCopyQueryPoolResults");
  if (g.out_local && n) {
    auto bi = g.s1b_bind.find(K(dst));
    auto mi = bi == g.s1b_bind.end() ? g.mems.end() : g.mems.find(bi->second.mem);
    const bool host = mi != g.mems.end() && mi->second.host;
    if (!host || (!mi->second.cached && g.buf_ind.count(K(dst)))) {
      g.q_gpu_copy++;
      split_disable("vkCmdCopyQueryPoolResults（結果給 GPU 用）");
    }
    VkDeviceSize per = (fl & VK_QUERY_RESULT_64_BIT) ? 8 : 4;
    VkDeviceSize words = (fl & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) ? 2 : 1;
    // 逐筆登記：stride 大於一筆結果時，中間的間隙不是 GPU 寫的
    if (stride > per * words) {
      for (uint32_t i = 0; i < n; i++) s1b_add(cb, dst, off + stride * i, per * words, OWN_A);
    } else s1b_add(cb, dst, off, stride * (n - 1) + per * words, OWN_A);
    auto qi = g.qps.find(K(qp));
    Cb *c = cb_of(cb);
    if (host && c && qi != g.qps.end() && !qi->second.slots.empty() && !g.split_off) {
      s1b_ensure_shadow(mi->second);  // 還沒 Map 過也要有影子，才加得進去
      c->qops.push_back({2, K(qp), first, n, -1, bi->second.mem, bi->second.off + off, stride, fl});
    }
  }
  if (g.s1b_copy_qp) g.s1b_copy_qp(cb, qp, first, n, dst, off, stride, fl);
}

std::string s2b_stats() {
  char b[320];
  snprintf(b, sizeof b, "s2b occlusion segs_B=%llu clipped_draws=%llu noclip=%llu pending_polls=%llu waits=%llu timeout=%llu host_copies=%llu gpu_copies=%llu no_slot=%llu lost=%llu pools=%zu free=%zu", (unsigned long long) g.q_segs,
    (unsigned long long) g.q_clip, (unsigned long long) g.q_noclip, (unsigned long long) g.q_pending, (unsigned long long) g.q_waits, (unsigned long long) g.q_timeout, (unsigned long long) g.q_copies,
    (unsigned long long) g.q_gpu_copy, (unsigned long long) g.q_b_none, (unsigned long long) g.q_lost, g.q_pools.size(), g.q_free.size());
  std::string o = b;
  snprintf(b, sizeof b, " | lock_wait outer=%.1f ms/%llu inner=%.1f ms/%llu dpool_new=%llu", g.mu.outer.wait_ns / 1e6, (unsigned long long) g.mu.outer.wait_n, g.mu.inner.wait_ns / 1e6, (unsigned long long) g.mu.inner.wait_n, (unsigned long long) g.dpool_new);
  return o + b + std::string(1, (char) 10) + "s2c " + bq_stats();
}
