// SPDX-License-Identifier: GPL-3.0-only
// 逐 pass GPU 計時（VIPLE_MIRROR_RPTIME=1）：
//   - 預設關閉；關閉時不建 query pool、不寫 timestamp、不計算 pass 雜湊，維持零成本。
//   - A、B 兩個裝置各自管理一組 timestamp query pool 環（以 128 格為一塊配置），在每個 render pass
//     （BeginRendering／EndRendering、BeginRenderPass／EndRenderPass 含 2 變體）、每段連續的 dispatch、
//     以及 copy／blit／resolve 前後各寫入一個 timestamp；reset 在 render pass 外的區塊首次使用時做。
//   - 只有真正送進該裝置的 command buffer 與 pass 才記錄與讀回；fence 完成後以不等待的 vkGetQueryPoolResults 讀回。
//   - 每 5 秒每個裝置輸出一行 [VIPLE-RPTIME] 摘要：整幀 GPU 時間、both／own 合計與前 12 名 pass。

constexpr uint32_t kRpPoolQueries = 4096;
constexpr uint32_t kRpBlockQueries = 128;
constexpr uint32_t kRpBlocksPerPool = kRpPoolQueries / kRpBlockQueries;
constexpr uint32_t kRpMaxPools = 16;

enum RpKind : uint8_t { RP_KIND_RP = 0, RP_KIND_DISPATCH = 1, RP_KIND_COPY = 2 };
enum RpSide : uint8_t { RP_SIDE_A = 0, RP_SIDE_B = 1, RP_SIDE_BOTH = 2, RP_SIDE_SPLIT = 3 };

bool rptime_cfg() {
  static const bool on = [] {
    const char *e = vcfg("VIPLE_MIRROR_RPTIME");
    return e && e[0] == '1';
  }();
  return on;
}

inline uint64_t rptime_mix(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h * 0x100000001b3ull;
}

struct RpBlock {
  uint32_t id = 0;
  uint32_t used = 0;
};

struct RpPassRec {
  uint64_t key = 0;
  uint32_t w = 0, h = 0, layers = 1;
  uint32_t draws = 0;
  uint8_t kind = RP_KIND_RP;
  uint8_t side = RP_SIDE_BOTH;
  uint16_t blk_idx = 0;
  uint16_t q0 = 0;
  bool closed = false;
};

struct RpPoolMgr {
  std::mutex mu;
  std::vector<VkQueryPool> pools;
  std::vector<uint32_t> free_blocks;
  bool destroyed = false;
};

struct RpRec {
  std::shared_ptr<RpPoolMgr> mgr;
  std::vector<RpBlock> blocks;
  std::vector<RpPassRec> passes;
  std::vector<std::shared_ptr<RpRec>> children;
  int open_rp = -1;
  int open_disp = -1;
  VkPipeline open_disp_pipe = VK_NULL_HANDLE;
  uint8_t open_disp_side = RP_SIDE_BOTH;
  bool rp_has_a = false, rp_has_b = false, rp_split = false;

  ~RpRec() {
    if (!mgr || blocks.empty()) return;
    std::lock_guard lk(mgr->mu);
    if (mgr->destroyed) return;
    for (const auto &b : blocks) mgr->free_blocks.push_back(b.id);
  }
};

struct RpPending {
  uint64_t frame = 0;
  uint64_t done_ns = 0;
  std::shared_ptr<RpRec> rec;
};

struct RpStatKey {
  uint64_t hash = 0;
  uint8_t kind = 0;
  uint8_t side = 0;
  bool operator==(const RpStatKey &o) const { return hash == o.hash && kind == o.kind && side == o.side; }
};
struct RpStatHash {
  size_t operator()(const RpStatKey &k) const {
    uint64_t h = rptime_mix(k.hash, ((uint64_t) k.kind << 8) | k.side);
    return (size_t) (h ^ (h >> 32));
  }
};
struct RpStatVal {
  double total_ms = 0.0;
  uint64_t total_draws = 0;
  uint64_t count = 0;
  uint32_t w = 0, h = 0, layers = 1;
};

struct RpFrameAcc {
  uint64_t first_ts = 0;
  uint64_t max_delta = 0;
  bool has_ts = false;
};

struct RpDev {
  std::shared_ptr<RpPoolMgr> mgr = std::make_shared<RpPoolMgr>();
  bool inited = false;
  bool disabled = false;
  bool ever_used = false;
  uint32_t valid_bits = 0;
  uint64_t valid_mask = 0;
  float period = 0.f;
  uint64_t bad_fam_mask = 0;
  std::deque<RpPending> pending;
  std::map<uint64_t, RpFrameAcc> frames;
  double win_frame_ms = 0.0;
  double win_both_ms = 0.0;
  double win_own_ms = 0.0;
  uint64_t win_n_frames = 0;
  std::unordered_map<RpStatKey, RpStatVal, RpStatHash> win_passes;
};

struct RpDevState {
  RpDev dev[2];
  uint64_t last_log_ns = 0;
  std::mutex log_mu;
};

RpDevState *rptime_state() {
  if (!rptime_cfg()) return nullptr;
  if (!g.rptime) g.rptime = new RpDevState;
  return g.rptime;
}

bool rptime_init_dev(int side) {
  RpDevState *rs = rptime_state();
  if (!rs) return false;
  RpDev &d = rs->dev[side];
  if (d.disabled) return false;
  if (d.inited) return true;
  VkDevice vkdev = side ? g.dev_b : devA();
  if (!vkdev) return false;
  if (!side) load_a_disp(vkdev);
  Disp &disp = side ? g.B : g.A;
  const auto &qprops = side ? g.qprops_b : g.qprops_a;
  const uint32_t qfam = side ? g.qfam_b : g.qfam_a;
  const float period = side ? g.period_b : g.period_a;
  const uint32_t vbits = qfam < qprops.size() ? qprops[qfam].timestampValidBits : 0;
  d.inited = true;
  if (vbits == 0 || period <= 0.f || !disp.create_qp || !disp.destroy_qp || !disp.get_query || !disp.cmd_reset_q || !disp.cmd_ts) {
    d.disabled = true;
    logfmt("[VIPLE-RPTIME] disabled on dev=%c: timestamp unsupported (validBits=%u period=%.3f)", side ? 'B' : 'A', vbits, period);
    return false;
  }
  d.valid_bits = vbits > 64 ? 64 : vbits;
  d.valid_mask = d.valid_bits >= 64 ? ~0ull : ((1ull << d.valid_bits) - 1ull);
  d.period = period;
  logfmt("[VIPLE-RPTIME] enabled on dev=%c (period=%.3f ns validBits=%u)", side ? 'B' : 'A', d.period, d.valid_bits);
  return true;
}

bool rptime_cb_ok(Cb *c, int side) {
  if (!rptime_cfg() || !c) return false;
  if (c->begin_flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) return false;
  if (side && (!c->b_recording || !c->b)) return false;
  if (!rptime_init_dev(side)) return false;
  RpDev &d = g.rptime->dev[side];
  const auto &qprops = side ? g.qprops_b : g.qprops_a;
  const uint32_t fam = side ? map_fam_b(c->pool_fam) : c->pool_fam;
  if (fam < qprops.size() && qprops[fam].timestampValidBits == 0) {
    const uint64_t bit = fam < 64 ? (1ull << fam) : (1ull << 63);
    if (!(d.bad_fam_mask & bit)) {
      d.bad_fam_mask |= bit;
      logfmt("[VIPLE-RPTIME] disabled on dev=%c qfam=%u: timestampValidBits=0", side ? 'B' : 'A', fam);
    }
    return false;
  }
  return true;
}

RpRec *rptime_rec(Cb *c, int side) {
  if (!rptime_cb_ok(c, side)) return nullptr;
  if (!c->rp_rec[side]) {
    auto r = std::make_shared<RpRec>();
    r->mgr = g.rptime->dev[side].mgr;
    c->rp_rec[side] = std::move(r);
  }
  return c->rp_rec[side].get();
}

VkQueryPool rptime_pool_of(const RpPoolMgr &mgr, uint32_t blk_id) {
  const uint32_t pidx = blk_id / kRpBlocksPerPool;
  return pidx < mgr.pools.size() ? mgr.pools[pidx] : VK_NULL_HANDLE;
}

bool rptime_alloc_pair(Cb *c, int side, RpRec *rec, uint16_t &blk_idx_out, uint16_t &q0_out, VkQueryPool &qp_out, uint32_t &abs_q_out) {
  Disp &disp = side ? g.B : g.A;
  VkCommandBuffer hcb = side ? c->b : c->app;
  if (!hcb || !disp.cmd_reset_q || !disp.cmd_ts) return false;
  RpPoolMgr &mgr = *rec->mgr;
  if (!rec->blocks.empty() && rec->blocks.back().used + 2 <= kRpBlockQueries) {
    blk_idx_out = (uint16_t) (rec->blocks.size() - 1);
    RpBlock &b = rec->blocks.back();
    q0_out = (uint16_t) b.used;
    b.used += 2;
    std::lock_guard lk(mgr.mu);
    qp_out = rptime_pool_of(mgr, b.id);
    abs_q_out = (b.id % kRpBlocksPerPool) * kRpBlockQueries + q0_out;
    return qp_out != VK_NULL_HANDLE;
  }
  uint32_t blk_id = UINT32_MAX;
  VkQueryPool qp = VK_NULL_HANDLE;
  {
    std::lock_guard lk(mgr.mu);
    if (mgr.destroyed) return false;
    if (mgr.free_blocks.empty() && mgr.pools.size() < kRpMaxPools) {
      VkQueryPoolCreateInfo ci {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
      ci.queryCount = kRpPoolQueries;
      VkDevice vkdev = side ? g.dev_b : devA();
      VkQueryPool np = VK_NULL_HANDLE;
      if (vkdev && disp.create_qp && disp.create_qp(vkdev, &ci, nullptr, &np) == VK_SUCCESS && np) {
        const uint32_t base = (uint32_t) mgr.pools.size() * kRpBlocksPerPool;
        mgr.pools.push_back(np);
        for (int i = (int) kRpBlocksPerPool - 1; i >= 0; i--) mgr.free_blocks.push_back(base + (uint32_t) i);
      }
    }
    if (mgr.free_blocks.empty()) return false;
    blk_id = mgr.free_blocks.back();
    mgr.free_blocks.pop_back();
    qp = rptime_pool_of(mgr, blk_id);
  }
  if (!qp) return false;
  const uint32_t blk_first = (blk_id % kRpBlocksPerPool) * kRpBlockQueries;
  // 在 render pass 外重設整塊查詢，避免每個 pass 重設一次
  disp.cmd_reset_q(hcb, qp, blk_first, kRpBlockQueries);
  blk_idx_out = (uint16_t) rec->blocks.size();
  rec->blocks.push_back({blk_id, 2});
  q0_out = 0;
  qp_out = qp;
  abs_q_out = blk_first;
  g.rptime->dev[side].ever_used = true;
  return true;
}

uint64_t rptime_occ_key(Cb *c, uint64_t base_h) {
  uint32_t occ = 0;
  for (uint64_t x : c->rp_hashes)
    if (x == base_h) occ++;
  if (c->rp_hashes.size() < 8192) c->rp_hashes.push_back(base_h);
  return rptime_mix(base_h, 0x51ed270b27ull + occ);
}

void rptime_write_ts(Cb *c, int side, VkQueryPool qp, uint32_t q) {
  Disp &disp = side ? g.B : g.A;
  VkCommandBuffer hcb = side ? c->b : c->app;
  if (hcb && qp && disp.cmd_ts) disp.cmd_ts(hcb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, q);
}

void rptime_flush_disp(Cb *c, int side) {
  if (!rptime_cfg() || !c || !c->rp_rec[side]) return;
  RpRec *rec = c->rp_rec[side].get();
  if (rec->open_disp < 0) return;
  RpPassRec &p = rec->passes[(size_t) rec->open_disp];
  if (!p.closed && (!side || (c->b_recording && c->b))) {
    VkQueryPool qp = VK_NULL_HANDLE;
    {
      std::lock_guard lk(rec->mgr->mu);
      qp = rptime_pool_of(*rec->mgr, rec->blocks[p.blk_idx].id);
    }
    if (qp) {
      const uint32_t blk_first = (rec->blocks[p.blk_idx].id % kRpBlocksPerPool) * kRpBlockQueries;
      rptime_write_ts(c, side, qp, blk_first + p.q0 + 1);
      p.closed = true;
    }
  }
  rec->open_disp = -1;
  rec->open_disp_pipe = VK_NULL_HANDLE;
}

void rptime_on_bind_compute(Cb *c, VkPipeline pipe) {
  if (!rptime_cfg() || !c) return;
  for (int s = 0; s < 2; s++) {
    if (c->rp_rec[s] && c->rp_rec[s]->open_disp >= 0 && c->rp_rec[s]->open_disp_pipe != pipe) rptime_flush_disp(c, s);
  }
}

void rptime_rp_begin_side(Cb *c, int side, uint64_t key, uint32_t w, uint32_t h, uint32_t layers, uint8_t init_side) {
  RpRec *rec = rptime_rec(c, side);
  if (!rec) return;
  if (rec->open_disp >= 0) rptime_flush_disp(c, side);
  if (rec->open_rp >= 0) return;
  uint16_t bi = 0, q0 = 0;
  VkQueryPool qp = VK_NULL_HANDLE;
  uint32_t abs_q = 0;
  if (!rptime_alloc_pair(c, side, rec, bi, q0, qp, abs_q)) return;
  rptime_write_ts(c, side, qp, abs_q);
  RpPassRec pr;
  pr.key = key;
  pr.w = w;
  pr.h = h;
  pr.layers = layers ? layers : 1;
  pr.kind = RP_KIND_RP;
  pr.side = init_side;
  pr.blk_idx = bi;
  pr.q0 = q0;
  rec->open_rp = (int) rec->passes.size();
  rec->rp_has_a = rec->rp_has_b = rec->rp_split = false;
  rec->passes.push_back(pr);
}

void rptime_rp_begin(Cb *c, const VkRenderingInfo *info, bool to_a, bool to_b) {
  if (!rptime_cfg() || !c || !info) return;
  if (to_a) rptime_flush_disp(c, 0);
  if (to_b) rptime_flush_disp(c, 1);
  // 與 ep_rp 相同的鍵算法（附件 + loadOp + renderArea + 本 CB 第幾次出現）
  struct AttKey {
    uint64_t key;
    bool load, color, dep, sten;
  } at[12] {};
  int n = 0;
  uint32_t att_w = 0, att_h = 0;
  auto add = [&](VkImageView view, VkAttachmentLoadOp lo, int kind) {
    if (!view || n >= 12) return;
    const View *v = g.views.get(K(view));
    if (!v) return;
    auto it = g.images.find(K(v->image));
    if (it == g.images.end()) return;
    if (!att_w && it->second.w) att_w = it->second.w, att_h = it->second.h;
    const bool load = (kind != 3 && lo == VK_ATTACHMENT_LOAD_OP_LOAD) || (info->flags & VK_RENDERING_RESUMING_BIT);
    for (int i = 0; i < n; i++) {
      if (at[i].key == it->first) {
        at[i].load = at[i].load || load;
        if (kind == 1) at[i].dep = true;
        if (kind == 2) at[i].sten = true;
        return;
      }
    }
    at[n++] = {it->first, load, kind == 0 || kind == 3, kind == 1, kind == 2};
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
  uint64_t h = 0xcbf29ce484222325ull;
  for (int i = 0; i < n; i++) h = rptime_mix(h, at[i].key ^ ((uint64_t) at[i].load << 1) ^ ((uint64_t) at[i].dep << 2) ^ ((uint64_t) at[i].sten << 3) ^ ((uint64_t) at[i].color << 4));
  h = rptime_mix(h, ((uint64_t) info->renderArea.extent.width << 32) | info->renderArea.extent.height);
  const uint64_t key = rptime_occ_key(c, h);
  const uint32_t rw = info->renderArea.extent.width ? info->renderArea.extent.width : att_w;
  const uint32_t rh = info->renderArea.extent.height ? info->renderArea.extent.height : att_h;
  const uint32_t layers = info->viewMask ? (uint32_t) __builtin_popcount(info->viewMask) : std::max<uint32_t>(1u, info->layerCount);
  const uint8_t init_side = c->mvs_split ? (uint8_t) RP_SIDE_SPLIT : (!to_b ? (uint8_t) RP_SIDE_A : (c->mp_side == 0 ? (uint8_t) RP_SIDE_A : (c->mp_side == 1 ? (uint8_t) RP_SIDE_B : (uint8_t) RP_SIDE_BOTH)));
  if (to_a) rptime_rp_begin_side(c, 0, key, rw, rh, layers, init_side);
  if (to_b) rptime_rp_begin_side(c, 1, key, rw, rh, layers, init_side);
}

void rptime_rp_begin_legacy(Cb *c, const VkRenderPassBeginInfo *bi, bool to_a, bool to_b) {
  if (!rptime_cfg() || !c || !bi) return;
  if (to_a) rptime_flush_disp(c, 0);
  if (to_b) rptime_flush_disp(c, 1);
  uint64_t h = rptime_mix(0xcbf29ce484222325ull, K(bi->renderPass));
  uint32_t w = bi->renderArea.extent.width, hh = bi->renderArea.extent.height, layers = 1;
  auto ft = g.fbs.find(K(bi->framebuffer));
  if (ft != g.fbs.end()) {
    for (uint64_t ik : ft->second.imgs) h = rptime_mix(h, ik);
    if (!w) w = ft->second.w;
    if (!hh) hh = ft->second.h;
    layers = ft->second.layers ? ft->second.layers : 1;
  }
  h = rptime_mix(h, ((uint64_t) w << 32) | hh);
  const uint64_t key = rptime_occ_key(c, h);
  const uint8_t init_side = (!to_b) ? (uint8_t) RP_SIDE_A : (uint8_t) RP_SIDE_BOTH;
  if (to_a) rptime_rp_begin_side(c, 0, key, w, hh, layers, init_side);
  if (to_b) rptime_rp_begin_side(c, 1, key, w, hh, layers, init_side);
}

void rptime_note_draw(Cb *c, bool to_a, bool to_b, bool isr_clip) {
  if (!rptime_cfg() || !c) return;
  for (int s = 0; s < 2; s++) {
    RpRec *rec = c->rp_rec[s].get();
    if (!rec || rec->open_rp < 0) continue;
    const bool mine = s == 0 ? to_a : to_b;
    if (mine) rec->passes[(size_t) rec->open_rp].draws++;
    if (to_a) rec->rp_has_a = true;
    if (to_b) rec->rp_has_b = true;
    if (isr_clip || c->mvs_split) rec->rp_split = true;
  }
}

void rptime_rp_end(Cb *c, int side) {
  if (!rptime_cfg() || !c || !c->rp_rec[side]) return;
  RpRec *rec = c->rp_rec[side].get();
  if (rec->open_rp < 0) return;
  RpPassRec &p = rec->passes[(size_t) rec->open_rp];
  if (rec->rp_split) p.side = RP_SIDE_SPLIT;
  else if (rec->rp_has_a && rec->rp_has_b) {
    if (c->rp_eye && g.split_viewport && c->mp_tag == 0 && c->mp_side == 2) p.side = RP_SIDE_SPLIT;
    else p.side = RP_SIDE_BOTH;
  } else if (rec->rp_has_a && !rec->rp_has_b) p.side = RP_SIDE_A;
  else if (rec->rp_has_b && !rec->rp_has_a) p.side = RP_SIDE_B;
  if (!p.closed && (!side || (c->b_recording && c->b))) {
    VkQueryPool qp = VK_NULL_HANDLE;
    {
      std::lock_guard lk(rec->mgr->mu);
      qp = rptime_pool_of(*rec->mgr, rec->blocks[p.blk_idx].id);
    }
    if (qp) {
      const uint32_t blk_first = (rec->blocks[p.blk_idx].id % kRpBlocksPerPool) * kRpBlockQueries;
      rptime_write_ts(c, side, qp, blk_first + p.q0 + 1);
      p.closed = true;
    }
  }
  rec->open_rp = -1;
}

void rptime_disp_pre(Cb *c, int side, VkPipeline pipe, uint8_t rp_side, uint32_t gx, uint32_t gy, uint32_t gz) {
  if (!rptime_cfg() || !c) return;
  RpRec *rec = rptime_rec(c, side);
  if (!rec || rec->open_rp >= 0) return;
  if (rec->open_disp >= 0 && (rec->open_disp_pipe != pipe || rec->open_disp_side != rp_side)) rptime_flush_disp(c, side);
  if (rec->open_disp < 0) {
    uint32_t w = gx, h = gy, layers = gz;
    auto check_img = [&](uint64_t id) {
      auto it = g.images.find(id);
      if (it == g.images.end()) return;
      if ((uint64_t) it->second.w * it->second.h > (uint64_t) w * h || (w == gx && h == gy && it->second.w > 0)) {
        w = it->second.w;
        h = it->second.h;
        layers = it->second.layers;
      }
    };
    for (VkDescriptorSet s : c->csets) {
      if (!s) continue;
      set_each_img(s, [&](bool st, const ImgSub &x) {
        if (st) check_img(x.img);
      });
    }
    for (const auto &x : c->push_stor) check_img(x.img);
    const uint64_t base_h = rptime_mix(0x9e3779b97f4a7c15ull, K(pipe));
    uint32_t occ = 0;
    for (uint64_t x : c->rp_hashes)
      if (x == base_h) occ++;
    if (c->rp_hashes.size() < 8192) c->rp_hashes.push_back(base_h);
    const uint64_t key = rptime_mix(base_h, 0x51ed270b27ull + occ);
    uint16_t bi = 0, q0 = 0;
    VkQueryPool qp = VK_NULL_HANDLE;
    uint32_t abs_q = 0;
    if (!rptime_alloc_pair(c, side, rec, bi, q0, qp, abs_q)) return;
    rptime_write_ts(c, side, qp, abs_q);
    RpPassRec pr;
    pr.key = key;
    pr.w = w;
    pr.h = h;
    pr.layers = layers ? layers : 1;
    pr.draws = 0;
    pr.kind = RP_KIND_DISPATCH;
    pr.side = rp_side;
    pr.blk_idx = bi;
    pr.q0 = q0;
    rec->open_disp = (int) rec->passes.size();
    rec->open_disp_pipe = pipe;
    rec->open_disp_side = rp_side;
    rec->passes.push_back(pr);
  }
  rec->passes[(size_t) rec->open_disp].draws++;
}

uint64_t rptime_copy_key(Cb *c, uint64_t src_key, uint64_t dst_key, uint8_t op_tag) {
  if (!rptime_cfg() || !c) return 0;
  uint64_t h = rptime_mix(0x517cc1b727220a95ull, src_key);
  h = rptime_mix(h, dst_key);
  h = rptime_mix(h, op_tag);
  return rptime_occ_key(c, h);
}

void rptime_copy_begin(Cb *c, int side, uint64_t key, uint32_t w, uint32_t h, uint32_t layers, uint32_t count, uint8_t rp_side) {
  if (!rptime_cfg() || !c) return;
  RpRec *rec = rptime_rec(c, side);
  if (!rec || rec->open_rp >= 0) return;
  if (rec->open_disp >= 0) rptime_flush_disp(c, side);
  uint16_t bi = 0, q0 = 0;
  VkQueryPool qp = VK_NULL_HANDLE;
  uint32_t abs_q = 0;
  if (!rptime_alloc_pair(c, side, rec, bi, q0, qp, abs_q)) return;
  rptime_write_ts(c, side, qp, abs_q);
  RpPassRec pr;
  pr.key = key;
  pr.w = w;
  pr.h = h;
  pr.layers = layers;
  pr.draws = count ? count : 1;
  pr.kind = RP_KIND_COPY;
  pr.side = rp_side;
  pr.blk_idx = bi;
  pr.q0 = q0;
  rec->open_disp = (int) rec->passes.size();
  rec->passes.push_back(pr);
}

void rptime_copy_end(Cb *c, int side) {
  if (!rptime_cfg() || !c || !c->rp_rec[side]) return;
  RpRec *rec = c->rp_rec[side].get();
  if (rec->open_disp < 0) return;
  RpPassRec &p = rec->passes[(size_t) rec->open_disp];
  if (p.kind == RP_KIND_COPY && !p.closed && (!side || (c->b_recording && c->b))) {
    VkQueryPool qp = VK_NULL_HANDLE;
    {
      std::lock_guard lk(rec->mgr->mu);
      qp = rptime_pool_of(*rec->mgr, rec->blocks[p.blk_idx].id);
    }
    if (qp) {
      const uint32_t blk_first = (rec->blocks[p.blk_idx].id % kRpBlocksPerPool) * kRpBlockQueries;
      rptime_write_ts(c, side, qp, blk_first + p.q0 + 1);
      p.closed = true;
    }
  }
  rec->open_disp = -1;
}

void rptime_end_cb(Cb *c) {
  if (!rptime_cfg() || !c) return;
  for (int s = 0; s < 2; s++) {
    if (!c->rp_rec[s]) continue;
    rptime_flush_disp(c, s);
    rptime_rp_end(c, s);
  }
  c->rp_hashes.clear();
}

void rptime_reset_cb(Cb *c) {
  if (!c) return;
  c->rp_rec[0].reset();
  c->rp_rec[1].reset();
  c->rp_hashes.clear();
}

void rptime_exec_cmds(Cb *c, uint32_t n, const VkCommandBuffer *cbs) {
  if (!rptime_cfg() || !c || !cbs) return;
  rptime_flush_disp(c, 0);
  rptime_flush_disp(c, 1);
  for (uint32_t i = 0; i < n; i++) {
    Cb *s = cb_of(cbs[i]);
    if (!s) continue;
    for (int side = 0; side < 2; side++) {
      if (!s->rp_rec[side] || (s->rp_rec[side]->passes.empty() && s->rp_rec[side]->children.empty())) continue;
      if (RpRec *dst = rptime_rec(c, side)) dst->children.push_back(s->rp_rec[side]);
    }
  }
}

void rptime_collect_cb(Cb *c, int side, std::vector<std::shared_ptr<RpRec>> &out) {
  if (!rptime_cfg() || !c || !c->rp_rec[side]) return;
  RpRec *rec = c->rp_rec[side].get();
  if (!rec->passes.empty() || !rec->children.empty()) out.push_back(c->rp_rec[side]);
  if (c->begin_flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) c->rp_rec[side].reset();
}

void rptime_enqueue_done(int side, uint64_t frame, std::vector<std::shared_ptr<RpRec>> &recs) {
  if (!rptime_cfg() || recs.empty() || !g.rptime) {
    recs.clear();
    return;
  }
  RpDev &d = g.rptime->dev[side];
  if (d.disabled) {
    recs.clear();
    return;
  }
  const uint64_t now = now_ns();
  for (auto &r : recs) {
    if (r) d.pending.push_back({frame, now, std::move(r)});
  }
  recs.clear();
}

bool rptime_read_rec(int side, RpDev &d, const RpRec &rec, std::vector<std::vector<uint64_t>> &out_vals, int &idx, bool &fatal) {
  Disp &disp = side ? g.B : g.A;
  VkDevice vkdev = side ? g.dev_b : devA();
  if (!vkdev || !disp.get_query) {
    fatal = true;
    return false;
  }
  for (const RpBlock &blk : rec.blocks) {
    if (blk.used == 0) {
      idx++;
      continue;
    }
    VkQueryPool qp = VK_NULL_HANDLE;
    {
      std::lock_guard lk(rec.mgr->mu);
      qp = rptime_pool_of(*rec.mgr, blk.id);
    }
    if (!qp) {
      fatal = true;
      return false;
    }
    const uint32_t blk_first = (blk.id % kRpBlocksPerPool) * kRpBlockQueries;
    if ((size_t) idx >= out_vals.size()) out_vals.resize((size_t) idx + 1);
    auto &buf = out_vals[(size_t) idx];
    buf.resize(blk.used);
    // 不帶 WAIT_BIT：還沒好就回 VK_NOT_READY，下次再讀，不 stall
    VkResult qr = disp.get_query(vkdev, qp, blk_first, blk.used, (VkDeviceSize) blk.used * sizeof(uint64_t), buf.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (qr == VK_NOT_READY) return false;
    if (qr != VK_SUCCESS) {
      fatal = true;
      return false;
    }
    idx++;
  }
  for (const auto &ch : rec.children) {
    if (ch && !rptime_read_rec(side, d, *ch, out_vals, idx, fatal)) return false;
  }
  return true;
}

void rptime_frame_ts(RpFrameAcc &fa, uint64_t ts, uint64_t mask) {
  ts &= mask;
  if (!fa.has_ts) {
    fa.first_ts = ts;
    fa.max_delta = 0;
    fa.has_ts = true;
    return;
  }
  const uint64_t half = mask >> 1;
  const uint64_t d = (ts - fa.first_ts) & mask;
  if (d <= half) {
    if (d > fa.max_delta) fa.max_delta = d;
  } else {
    const uint64_t back = (fa.first_ts - ts) & mask;
    if (back <= half) {
      fa.first_ts = ts;
      fa.max_delta += back;
    }
  }
}

void rptime_accum_rec(RpDev &d, uint64_t frame, const RpRec &rec, const std::vector<std::vector<uint64_t>> &vals, int &idx) {
  const int base_idx = idx;
  idx += (int) rec.blocks.size();
  RpFrameAcc &fa = d.frames[frame];
  const uint64_t mask = d.valid_mask;
  const uint64_t half = mask >> 1;
  for (const RpPassRec &p : rec.passes) {
    if (!p.closed) continue;
    const size_t bi = (size_t) base_idx + p.blk_idx;
    if (bi >= vals.size() || (size_t) p.q0 + 1 >= vals[bi].size()) continue;
    const uint64_t t0 = vals[bi][p.q0] & mask;
    const uint64_t t1 = vals[bi][(size_t) p.q0 + 1] & mask;
    rptime_frame_ts(fa, t0, mask);
    rptime_frame_ts(fa, t1, mask);
    uint64_t dt = (t1 - t0) & mask;
    if (dt > half) dt = 0;
    const double ms = (double) dt * (double) d.period / 1e6;
    RpStatVal &sv = d.win_passes[{p.key, p.kind, p.side}];
    sv.total_ms += ms;
    sv.total_draws += p.draws;
    sv.count++;
    sv.w = p.w;
    sv.h = p.h;
    sv.layers = p.layers;
    if (p.side == RP_SIDE_BOTH) d.win_both_ms += ms;
    else d.win_own_ms += ms;
  }
  for (const auto &ch : rec.children) {
    if (ch) rptime_accum_rec(d, frame, *ch, vals, idx);
  }
}

const char *rptime_kind_str(uint8_t k) {
  return k == RP_KIND_DISPATCH ? "dispatch" : (k == RP_KIND_COPY ? "copy" : "rp");
}
const char *rptime_side_str(uint8_t s) {
  return s == RP_SIDE_A ? "A" : (s == RP_SIDE_B ? "B" : (s == RP_SIDE_SPLIT ? "split" : "both"));
}

void rptime_print(bool flush_all) {
  RpDevState *rs = g.rptime;
  if (!rs) return;
  for (int side = 0; side < 2; side++) {
    RpDev &d = rs->dev[side];
    if (d.disabled || !d.ever_used) continue;
    if (flush_all) {
      for (auto &kv : d.frames) {
        if (kv.second.has_ts) {
          d.win_frame_ms += (double) kv.second.max_delta * (double) d.period / 1e6;
          d.win_n_frames++;
        }
      }
      d.frames.clear();
    }
    if (d.win_n_frames == 0) continue;
    const double nf = (double) d.win_n_frames;
    struct Row {
      RpStatKey k;
      RpStatVal v;
    };
    std::vector<Row> rows;
    rows.reserve(d.win_passes.size());
    for (const auto &kv : d.win_passes) rows.push_back({kv.first, kv.second});
    const size_t topn = std::min<size_t>(12, rows.size());
    std::partial_sort(rows.begin(), rows.begin() + (ptrdiff_t) topn, rows.end(), [](const Row &a, const Row &b) { return a.v.total_ms > b.v.total_ms; });
    char buf[1536];
    int o = snprintf(buf, sizeof buf, "[VIPLE-RPTIME] dev=%c frame=%.2fms both=%.2fms own=%.2fms top:", side ? 'B' : 'A', d.win_frame_ms / nf, d.win_both_ms / nf, d.win_own_ms / nf);
    for (size_t i = 0; i < topn && o > 0 && o < (int) sizeof buf - 80; i++) {
      const Row &r = rows[i];
      const uint32_t avg_d = r.v.count ? (uint32_t) ((r.v.total_draws + r.v.count / 2) / r.v.count) : 0;
      o += snprintf(buf + o, sizeof buf - (size_t) o, "%s#%zu %s %ux%ux%u d%u %s %.2fms", i == 0 ? " " : " | ", i + 1, rptime_kind_str(r.k.kind), r.v.w, r.v.h, r.v.layers, avg_d,
        rptime_side_str(r.k.side), r.v.total_ms / nf);
    }
    logf(buf);
    d.win_frame_ms = 0.0;
    d.win_both_ms = 0.0;
    d.win_own_ms = 0.0;
    d.win_n_frames = 0;
    d.win_passes.clear();
  }
}

void rptime_poll(bool force_print) {
  if (!rptime_cfg() || !g.rptime) return;
  RpDevState *rs = g.rptime;
  const uint64_t now = now_ns();
  const uint64_t cur_frame = g.present_calls + 1;
  thread_local std::vector<std::vector<uint64_t>> vals;
  for (int side = 0; side < 2; side++) {
    RpDev &d = rs->dev[side];
    if (d.disabled) {
      d.pending.clear();
      continue;
    }
    for (auto it = d.pending.begin(); it != d.pending.end();) {
      if (!it->rec) {
        it = d.pending.erase(it);
        continue;
      }
      int idx = 0;
      bool fatal = false;
      vals.clear();
      if (rptime_read_rec(side, d, *it->rec, vals, idx, fatal)) {
        int aidx = 0;
        rptime_accum_rec(d, it->frame, *it->rec, vals, aidx);
        it = d.pending.erase(it);
      } else if (fatal || (now > it->done_ns && now - it->done_ns > 2000000000ull)) {
        it = d.pending.erase(it);
      } else {
        ++it;
      }
    }
    uint64_t min_pend_frame = cur_frame;
    for (const auto &p : d.pending)
      if (p.frame < min_pend_frame) min_pend_frame = p.frame;
    for (const auto &s : g.s1b_subs) {
      if ((side == 0 && !s.rp_a.empty()) || (side == 1 && !s.rp_b.empty())) {
        if (s.frame < min_pend_frame) min_pend_frame = s.frame;
      }
    }
    while (!d.frames.empty()) {
      auto fit = d.frames.begin();
      if (fit->first >= min_pend_frame && d.frames.size() <= 8) break;
      if (fit->second.has_ts) {
        d.win_frame_ms += (double) fit->second.max_delta * (double) d.period / 1e6;
        d.win_n_frames++;
      }
      d.frames.erase(fit);
    }
  }
  if (!rs->last_log_ns) rs->last_log_ns = now;
  if (force_print || now - rs->last_log_ns >= 5000000000ull) {
    rptime_print(force_print);
    rs->last_log_ns = now;
  }
}

void rptime_destroy_dev(int side) {
  if (!g.rptime) return;
  RpDev &d = g.rptime->dev[side];
  d.pending.clear();
  for (auto &kv : g.cbs) kv.second.rp_rec[side].reset();
  Disp &disp = side ? g.B : g.A;
  VkDevice vkdev = side ? g.dev_b : devA();
  std::vector<VkQueryPool> kill;
  {
    std::lock_guard lk(d.mgr->mu);
    d.mgr->destroyed = true;
    kill.swap(d.mgr->pools);
    d.mgr->free_blocks.clear();
  }
  if (vkdev && disp.destroy_qp) {
    for (VkQueryPool qp : kill)
      if (qp) disp.destroy_qp(vkdev, qp, nullptr);
  }
  d.inited = false;
  if (side == 0) {
    delete g.rptime;
    g.rptime = nullptr;
  }
}
