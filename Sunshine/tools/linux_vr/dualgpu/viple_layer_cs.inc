// SPDX-License-Identifier: GPL-3.0-only
// compute 後處理分眼：
//   1. §SBS-CS-SPLIT（預設開，VIPLE_MIRROR_CS_SPLIT=0 可關）：認出 SBS 並排眼圖遊戲「每眼各跑一串」的後處理 compute，
//      左串只送 A、右串只送 B，共用單筆兩張卡都做，寫在左上角的暫存圖標為本卡自用、不同步。
//   2. 第 2c 階段（VIPLE_MIRROR_CSEYE=1 才開，預設關）：單筆 compute 常數比對後備方案。
// 看不出或有任何偏離的一律退回兩張卡都做（多花時間，結果一定對）。

using CsSetBuf = DevState::CsSetBuf;

constexpr int kCsNeed = 12;
constexpr size_t kCsWords = 1024;  // 每次最多看 4 KB 的常數

void spirv_cs_info(const uint32_t *w, size_t n, CsModInfo &out) {
  out = CsModInfo {};
  if (!w || n < 5 || w[0] != 0x07230203) return;
  uint32_t id[2] {0, 0};
  std::unordered_map<uint32_t, uint32_t> k;
  std::unordered_map<uint32_t, uint32_t> set_map, bind_map, arr_elem, ptr_elem, struct_nmem;
  std::unordered_set<uint32_t> buf_blocks, nw_ids, stb_img_types;
  std::unordered_map<uint32_t, std::unordered_set<uint32_t>> mem_nw;
  struct SpvVar {
    uint32_t id, ty, sc;
  };
  std::vector<SpvVar> vars;
  bool bad = false;
  for (size_t i = 5; i < n;) {
    const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
    if (!wc || i + wc > n) {
      bad = true;
      break;
    }
    if (op == 54) break;  // OpFunction：後面不會再有宣告
    if (op == 16 && wc >= 6 && w[i + 2] == 17) out.lx = w[i + 3], out.ly = w[i + 4];           // LocalSize
    else if (op == 331 && wc >= 6 && w[i + 2] == 38) id[0] = w[i + 3], id[1] = w[i + 4];      // LocalSizeId
    else if (op == 43 && wc == 4) k[w[i + 2]] = w[i + 3];                                      // OpConstant
    else if (op == 71) {                                                                       // OpDecorate
      if (wc >= 3 && w[i + 2] == 3) buf_blocks.insert(w[i + 1]);                               // BufferBlock（3；2 是 Block＝UBO）
      else if (wc >= 3 && w[i + 2] == 24) nw_ids.insert(w[i + 1]);                             // NonWritable（24；25 是 NonReadable）
      else if (wc >= 4 && w[i + 2] == 33) bind_map[w[i + 1]] = w[i + 3];                       // Binding
      else if (wc >= 4 && w[i + 2] == 34) set_map[w[i + 1]] = w[i + 3];                        // DescriptorSet
    } else if (op == 72 && wc >= 4 && w[i + 3] == 24) {                                        // OpMemberDecorate NonWritable（24）
      mem_nw[w[i + 1]].insert(w[i + 2]);
    } else if (op == 25 && wc >= 9 && w[i + 3] == 5 && w[i + 7] == 2) {                        // OpTypeImage Dim=Buffer, Sampled=2 (STB)
      stb_img_types.insert(w[i + 1]);
    } else if (op == 28 && wc >= 4) {                                                          // OpTypeArray
      arr_elem[w[i + 1]] = w[i + 2];
    } else if (op == 29 && wc >= 3) {                                                          // OpTypeRuntimeArray
      arr_elem[w[i + 1]] = w[i + 2];
    } else if (op == 30 && wc >= 2) {                                                          // OpTypeStruct
      struct_nmem[w[i + 1]] = (uint32_t) (wc - 2);
    } else if (op == 32 && wc >= 4) {                                                          // OpTypePointer
      ptr_elem[w[i + 1]] = w[i + 3];
    } else if (op == 59 && wc >= 4) {                                                          // OpVariable
      vars.push_back({w[i + 2], w[i + 1], w[i + 3]});
    }
    i += wc;
  }
  if (id[0]) {
    out.lx = k.count(id[0]) ? k[id[0]] : 0;
    out.ly = k.count(id[1]) ? k[id[1]] : 0;
  }
  if (bad) return;
  bool all_ok = true;
  for (const auto &v : vars) {
    auto si = set_map.find(v.id);
    if (si == set_map.end()) continue;
    const uint32_t s = si->second;
    if (s < 32) out.set_mask |= (1u << s);
    uint32_t elem = v.ty;
    if (auto pi = ptr_elem.find(v.ty); pi != ptr_elem.end()) elem = pi->second;
    for (int step = 0; step < 8; step++) {
      auto ai = arr_elem.find(elem);
      if (ai == arr_elem.end()) break;
      elem = ai->second;
    }
    // StorageClass 12=StorageBuffer，2=Uniform（舊 SPIR-V 搭配 BufferBlock），0=UniformConstant（STB）
    const bool is_sb = (v.sc == 12) || (v.sc == 2 && buf_blocks.count(elem));
    const bool is_stb = (v.sc == 0) && stb_img_types.count(elem);
    if (!is_sb && !is_stb) continue;
    bool ro = nw_ids.count(v.id) != 0;
    if (!ro && is_sb) {
      auto nm = struct_nmem.find(elem);
      auto mn = mem_nw.find(elem);
      if (nm != struct_nmem.end() && nm->second > 0 && mn != mem_nw.end() && mn->second.size() >= nm->second) ro = true;
    }
    if (ro) continue;
    out.has_wbuf = true;
    auto bi = bind_map.find(v.id);
    if (s >= 8 || bi == bind_map.end()) {
      all_ok = false;
    } else {
      out.wbuf_set_mask |= (1u << s);
      out.wbuf_slots.push_back({(uint8_t) s, bi->second});
    }
  }
  out.mod_ok = all_ok;
}

void cs_note_pipe(VkPipeline p, const VkComputePipelineCreateInfo &ci) {
  CsPipe c;
  auto apply = [&](const CsModInfo &m) {
    c.lx = m.lx;
    c.ly = m.ly;
    c.set_mask = m.set_mask;
    c.wbuf_set_mask = m.wbuf_set_mask;
    c.mod_ok = m.mod_ok;
    c.has_wbuf = m.has_wbuf;
    c.wbuf_slots = m.wbuf_slots;
  };
  if (auto it = g.cs_mod.find(K(ci.stage.module)); ci.stage.module && it != g.cs_mod.end()) apply(it->second);
  for (auto *n = (const VkBaseInStructure *) ci.stage.pNext; n && !c.mod_ok; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
      auto *m = (const VkShaderModuleCreateInfo *) n;
      CsModInfo info;
      spirv_cs_info(m->pCode, m->codeSize / 4, info);
      apply(info);
    }
  }
  g.cs_pipes[K(p)] = std::move(c);
}

// ---- §SBS-CS-SPLIT：後處理雙眼成串分派 ----

struct CsBufSlice {
  uint64_t buf = 0, off = 0, rng = 0;
  bool operator==(const CsBufSlice &o) const { return buf == o.buf && off == o.off && rng == o.rng; }
  bool operator<(const CsBufSlice &o) const {
    if (buf != o.buf) return buf < o.buf;
    if (off != o.off) return off < o.off;
    return rng < o.rng;
  }
  bool overlaps(const CsBufSlice &o) const {
    if (buf != o.buf || !buf) return false;
    if (rng == VK_WHOLE_SIZE || o.rng == VK_WHOLE_SIZE) return true;
    const uint64_t a1 = off + rng, b1 = o.off + o.rng;
    return off < b1 && o.off < a1;
  }
};

struct CsDisp {
  uint64_t pipe = 0;
  uint8_t kind = 0;  // 0=Dispatch, 1=Indirect, 2=Base
  uint32_t gx = 0, gy = 0, gz = 0;
  uint32_t lx = 0, ly = 0;
  uint32_t eye_rt_w = 0;
  uint32_t eye_rp_seq = 0;
  bool writes_eye_rt = false;
  bool has_wbuf = false;
  bool wbuf_partial = false;
  std::vector<uint32_t> ubo;
  std::vector<CsBufSlice> wbufs;
};

struct CsTmplStep {
  uint64_t pipe = 0;
  uint8_t kind = 0;
  uint32_t gx = 0, gy = 0, gz = 0;
  int8_t eye = 2;  // 0=只送 A，1=只送 B，2=兩張卡都做
  bool operator==(const CsTmplStep &o) const {
    return pipe == o.pipe && kind == o.kind && gx == o.gx && gy == o.gy && gz == o.gz && eye == o.eye;
  }
};

struct CsTmpl {
  bool valid = false;
  uint64_t p0_pipe = 0;
  std::vector<CsTmplStep> l_steps;
  std::vector<CsTmplStep> r_steps;
  std::vector<CsBufSlice> watch_wbufs;
  bool operator==(const CsTmpl &o) const {
    return valid == o.valid && p0_pipe == o.p0_pipe && l_steps == o.l_steps && r_steps == o.r_steps && watch_wbufs == o.watch_wbufs;
  }
};

struct CsSplitState {
  bool active = false;
  bool cur_deviated = false;
  bool cur_overflow = false;
  int streak = 0;
  uint8_t phase = 0;  // 0=等左起點 P0, 1=左串中, 2=等右起點 P0, 3=右串中, 4=串外結尾, 5=本幀已偏離
  size_t cursor = 0;
  uint32_t eye_rp_seq = 0;
  uint32_t n_scratch = 0;
  CsTmpl tmpl;
  std::vector<CsDisp> cur;
  std::unordered_set<uint64_t> bad_pipes;
  std::vector<CsBufSlice> bad_wbufs;
  std::unordered_set<uint64_t> logged_revoke;
  // 診斷：學不起來的原因（每隔一段時間印一次）
  const char *why = nullptr;
  char why_buf[320] = {0};
  uint64_t n_fail = 0;
  uint32_t n_why_logs = 0;
};

CsSplitState *cs_split_state() {
  if (!g.cs_split) g.cs_split = new CsSplitState;
  return g.cs_split;
}

void cs_split_destroy() {
  delete g.cs_split;
  g.cs_split = nullptr;
  g.cs_bvs.clear();
  g.cs_eager_bufs.clear();
}

bool cs_split_enabled() {
  static int on = -1;
  if (on < 0) {
    const char *e = vcfg("VIPLE_MIRROR_CS_SPLIT");
    on = (e && e[0] == '0') ? 0 : 1;
    logfmt("SBS compute split: %s (VIPLE_MIRROR_CS_SPLIT=%s)", on ? "enabled" : "disabled", e ? e : "");
  }
  return on != 0 && g_mp.mode == 1 && g_mp.sbs.load(std::memory_order_relaxed) && g.out_local && !g.split_off && g.dev_b && !g.b_failed;
}

bool cs_track_buf_type(VkDescriptorType t) {
  return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
         t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
         t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
}

uint64_t cs_norm_buf_rng(uint64_t buf, uint64_t off, uint64_t rng) {
  if (rng != VK_WHOLE_SIZE || !buf) return rng;
  auto it = g.s1b_bufsz.find(buf);
  if (it != g.s1b_bufsz.end() && it->second > off) return (uint64_t) (it->second - off);
  return VK_WHOLE_SIZE;
}

void cs_upsert_eager_buf(std::vector<CsSetBuf> &v, const CsSetBuf &e) {
  for (auto &x : v) {
    if (x.key == e.key) {
      x = e;
      return;
    }
  }
  v.push_back(e);
}

void cs_note_bv(uint64_t bv, const VkBufferViewCreateInfo *ci) {
  if (bv && ci && ci->buffer) g.cs_bvs[bv] = {K(ci->buffer), (uint64_t) ci->offset, (uint64_t) ci->range};
}

void cs_forget_bv(uint64_t bv) {
  if (bv) g.cs_bvs.erase(bv);
}

void cs_note_desc_bufs(const VkWriteDescriptorSet &w) {
  if (!w.dstSet || !cs_track_buf_type(w.descriptorType)) return;
  SetRec &r = *set_rec(w.dstSet);
  if (!r.imgs && r.full) return;  // 延後 set 還在 arena 裡，等用到或 settle 再看
  auto &vec = g.cs_eager_bufs[&r];
  const bool is_tbv = w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ||
                      w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  for (uint32_t i = 0; i < w.descriptorCount; i++) {
    const uint32_t key = w.dstBinding * 4096u + w.dstArrayElement + i;
    CsSetBuf e {};
    e.key = key;
    e.type = w.descriptorType;
    if (is_tbv) {
      if (w.pTexelBufferView && w.pTexelBufferView[i]) {
        e.bv = K(w.pTexelBufferView[i]);
        if (auto it = g.cs_bvs.find(e.bv); it != g.cs_bvs.end()) {
          e.buf = it->second.buf;
          e.off = it->second.off;
          e.rng = it->second.rng;
        }
      }
    } else if (w.pBufferInfo) {
      e.buf = K(w.pBufferInfo[i].buffer);
      e.off = (uint64_t) w.pBufferInfo[i].offset;
      e.rng = (uint64_t) w.pBufferInfo[i].range;
    }
    cs_upsert_eager_buf(vec, e);
  }
}

void cs_collect_arena_bufs(const SetRec &r, std::vector<uint32_t> &seen, std::vector<CsSetBuf> &out) {
  if (!r.px || !r.head) return;
  const uint64_t *A = r.px->arena.p;
  for (uint32_t sg = r.head; sg && sg <= r.px->arena.n; sg = (uint32_t) (A[sg - 1] >> 32)) {
    seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
      if (!cs_track_buf_type(x.type)) return;
      const bool is_tbv = x.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ||
                          x.type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
      for (uint32_t i = 0; i < x.count; i++) {
        const uint32_t key = x.binding * 4096u + x.elem + i;
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(key);
        CsSetBuf e {};
        e.key = key;
        e.type = x.type;
        if (is_tbv) {
          e.bv = q[i];
          if (auto it = g.cs_bvs.find(e.bv); e.bv && it != g.cs_bvs.end()) {
            e.buf = it->second.buf;
            e.off = it->second.off;
            e.rng = it->second.rng;
          }
        } else {
          e.buf = q[i * 3];
          e.off = q[i * 3 + 1];
          e.rng = q[i * 3 + 2];
        }
        out.push_back(e);
      }
    });
  }
}

void cs_settle_bufs(SetRec &r) {
  if (!r.px || !r.head) return;
  std::vector<uint32_t> seen;
  std::vector<CsSetBuf> cur;
  cs_collect_arena_bufs(r, seen, cur);
  if (cur.empty() && g.cs_eager_bufs.find(&r) == g.cs_eager_bufs.end()) return;
  auto &vec = g.cs_eager_bufs[&r];
  if (!vec.empty()) {
    for (const auto &o : vec)
      if (std::find(seen.begin(), seen.end(), o.key) == seen.end()) cur.push_back(o);
  }
  vec.swap(cur);
}

void cs_forget_set_bufs(const SetRec *r) {
  if (r) g.cs_eager_bufs.erase(r);
}

void cs_copy_set_bufs(const SetRec *src, const SetRec *dst, uint32_t k0, uint32_t d0, uint32_t count) {
  if (!src || !dst || !count || (!dst->imgs && dst->full)) return;
  std::vector<uint32_t> seen;
  std::vector<CsSetBuf> sb;
  cs_collect_arena_bufs(*src, seen, sb);
  if (auto it = g.cs_eager_bufs.find(src); it != g.cs_eager_bufs.end()) {
    for (const auto &e : it->second)
      if (std::find(seen.begin(), seen.end(), e.key) == seen.end()) sb.push_back(e);
  }
  if (sb.empty()) return;
  auto &dv = g.cs_eager_bufs[dst];
  for (const auto &e : sb) {
    if (e.key >= k0 && e.key < k0 + count) {
      CsSetBuf cpy = e;
      cpy.key = d0 + (e.key - k0);
      cs_upsert_eager_buf(dv, cpy);
    }
  }
}

void cs_mark_scratch_img(Img &im, uint64_t pipe) {
  if (!im.eye_scratch) {
    im.eye_scratch = true;
    cs_split_state()->n_scratch++;
  }
  im.cs_writer_pipe = pipe;
}

void cs_scratch_gone(Img &im) {
  if (im.eye_scratch) {
    im.eye_scratch = false;
    if (g.cs_split && g.cs_split->n_scratch > 0) g.cs_split->n_scratch--;
  }
  im.cs_writer_pipe = 0;
}

void cs_revoke_scratch_img(uint64_t key, Img &im, const char *why) {
  if (!im.eye_scratch) return;
  const uint64_t wp = im.cs_writer_pipe;
  cs_scratch_gone(im);
  CsSplitState *st = cs_split_state();
  if (wp) {
    st->bad_pipes.insert(wp);
    if (st->active) {
      for (const auto &s : st->tmpl.l_steps)
        if (s.pipe == wp && s.eye != 2) { st->cur_deviated = true; st->phase = 5; break; }
      for (const auto &s : st->tmpl.r_steps)
        if (s.pipe == wp && s.eye != 2) { st->cur_deviated = true; st->phase = 5; break; }
    }
  }
  if (st->logged_revoke.insert(key).second) {
    logfmt("SBS compute scratch revoked: img=0x%llx pipe=0x%llx why=%s",
           (unsigned long long) key, (unsigned long long) wp, why ? why : "");
  }
}

void cs_split_on_eye_rp() {
  if (g.cs_split) g.cs_split->eye_rp_seq++;
}

void cs_check_gfx_reads(Cb *c) {
  if (!c) return;
  c->cs_gsets_dirty = false;
  CsSplitState *st = g.cs_split;
  const bool check_wb = st && !st->tmpl.watch_wbufs.empty() && !(st->active && (st->phase == 1 || st->phase == 3));
  if (!st || (st->n_scratch == 0 && !check_wb)) return;
  auto check_slice = [&](const CsBufSlice &sl) {
    if (!sl.buf) return;
    for (const auto &w : st->tmpl.watch_wbufs) {
      if (w.overlaps(sl)) {
        bool seen = false;
        for (const auto &b : st->bad_wbufs)
          if (b == w) { seen = true; break; }
        if (!seen) {
          st->bad_wbufs.push_back(w);
          logfmt("SBS compute wbuf read outside chain: buf=0x%llx off=%llu rng=%llu",
                 (unsigned long long) w.buf, (unsigned long long) w.off, (unsigned long long) w.rng);
        }
        if (st->active) {
          st->cur_deviated = true;
          st->phase = 5;
        }
      }
    }
  };
  for (uint32_t si = 0; si < 8; si++) {
    VkDescriptorSet s = c->gsets[si];
    if (!s) continue;
    if (st->n_scratch > 0) {
      set_each_img(s, [&](bool, const ImgSub &sub) {
        auto im = g.images.find(sub.img);
        if (im != g.images.end() && im->second.eye_scratch) cs_revoke_scratch_img(sub.img, im->second, "gfx_sample");
      });
    }
    if (check_wb) {
      SetRec &r = *set_rec(s);
      std::vector<uint32_t> seen;
      std::vector<CsSetBuf> bufs;
      cs_collect_arena_bufs(r, seen, bufs);
      for (const auto &b : bufs) check_slice({b.buf, b.off, cs_norm_buf_rng(b.buf, b.off, b.rng)});
      if (auto it = g.cs_eager_bufs.find(&r); it != g.cs_eager_bufs.end()) {
        for (const auto &b : it->second)
          if (std::find(seen.begin(), seen.end(), b.key) == seen.end())
            check_slice({b.buf, b.off, cs_norm_buf_rng(b.buf, b.off, b.rng)});
      }
    }
  }
  if (st->n_scratch > 0) {
    for (uint64_t key : c->push_imgs) {
      auto im = g.images.find(key);
      if (im != g.images.end() && im->second.eye_scratch) cs_revoke_scratch_img(key, im->second, "gfx_push_sample");
    }
  }
}

void cs_gather_disp(Cb *c, const CsPipe *p, CsDisp &d) {
  // 檢查寫入眼睛 RT 與讀取 UBO / writable SB／STB 綁定
  const bool use_mask = p && p->mod_ok;
  for (uint32_t si = 0; si < 8; si++) {
    if (use_mask && !(p->set_mask & (1u << si))) continue;
    VkDescriptorSet s = c->csets[si];
    if (!s) continue;
    set_each_img(s, [&](bool stor, const ImgSub &sub) {
      if (!stor || sub.mip != 0) return;
      auto im = g.images.find(sub.img);
      if (im != g.images.end() && s1_is_eye_rt(im->second) && im->second.depth == 1) {
        d.writes_eye_rt = true;
        if (im->second.w > d.eye_rt_w) d.eye_rt_w = im->second.w;
      }
    });
  }
  for (const auto &sub : c->push_stor) {
    if (sub.mip != 0) continue;
    auto im = g.images.find(sub.img);
    if (im != g.images.end() && s1_is_eye_rt(im->second) && im->second.depth == 1) {
      d.writes_eye_rt = true;
      if (im->second.w > d.eye_rt_w) d.eye_rt_w = im->second.w;
    }
  }

  // Push constants 先進來，再接 compute sets 的 UBO words（上限 kCsWords）
  if (c->has_push && c->push_sz >= 4) {
    const size_t nw = std::min<size_t>(c->push_sz / 4, kCsWords);
    const auto *pw = (const uint32_t *) c->push_bytes;
    d.ubo.insert(d.ubo.end(), pw, pw + nw);
  }
  auto add_ubo_slice = [&](uint64_t buf, uint64_t off, uint64_t rng) {
    if (!buf || rng == VK_WHOLE_SIZE || d.ubo.size() >= kCsWords) return;
    auto b = g.s1b_bind.find(buf);
    auto m = b == g.s1b_bind.end() ? g.mems.end() : g.mems.find(b->second.mem);
    if (m == g.mems.end() || !m->second.shadow) return;
    const uint64_t at = b->second.off + off;
    const size_t n = std::min<size_t>((size_t) (rng / 4), kCsWords - d.ubo.size());
    if (at + n * 4 > m->second.size_a) return;
    const auto *w = (const uint32_t *) ((const uint8_t *) m->second.shadow + at);
    d.ubo.insert(d.ubo.end(), w, w + n);
  };

  for (uint32_t si = 0; si < 8; si++) {
    if (use_mask && !(p->set_mask & (1u << si))) continue;
    VkDescriptorSet s = c->csets[si];
    if (!s) continue;
    SetRec &r = *set_rec(s);
    if (!r.px || !r.dsl) continue;
    std::vector<uint32_t> seen;
    if (r.head) {
      const uint64_t *A = r.px->arena.p;
      for (uint32_t sg = r.head; sg && sg <= r.px->arena.n; sg = (uint32_t) (A[sg - 1] >> 32)) {
        seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
          if (x.type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) return;
          for (uint32_t i = 0; i < x.count; i++) {
            const uint32_t key = x.binding * 4096u + x.elem + i;
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            add_ubo_slice(q[i * 3], q[i * 3 + 1], q[i * 3 + 2]);
          }
        });
      }
    }
    if (auto it = g.cs_eager_bufs.find(&r); it != g.cs_eager_bufs.end()) {
      for (const auto &e : it->second) {
        if (e.type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || !e.buf) continue;
        if (std::find(seen.begin(), seen.end(), e.key) == seen.end()) add_ubo_slice(e.buf, e.off, e.rng);
      }
    }
  }

  // 解析會寫的 SB／STB slots（照 SPIR-V wbuf_slots，每個 slot 需清楚解析出 (buf, off, rng)）
  if (d.has_wbuf && !d.wbuf_partial && p) {
    for (const auto &sl : p->wbuf_slots) {
      if (sl.set >= 8 || !c->csets[sl.set]) {
        d.wbuf_partial = true;
        break;
      }
      SetRec &r = *set_rec(c->csets[sl.set]);
      if (!r.px || !r.dsl) {
        d.wbuf_partial = true;
        break;
      }
      std::vector<uint32_t> seen;
      std::vector<CsSetBuf> bufs;
      cs_collect_arena_bufs(r, seen, bufs);
      bool found_any = false;
      for (const auto &b : bufs) {
        if (b.key / 4096u != sl.binding) continue;
        found_any = true;
        if (b.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC || !b.buf) {
          d.wbuf_partial = true;
          break;
        }
        d.wbufs.push_back({b.buf, b.off, cs_norm_buf_rng(b.buf, b.off, b.rng)});
      }
      if (auto it = g.cs_eager_bufs.find(&r); !d.wbuf_partial && it != g.cs_eager_bufs.end()) {
        for (const auto &e : it->second) {
          if (e.key / 4096u != sl.binding) continue;
          if (std::find(seen.begin(), seen.end(), e.key) != seen.end()) continue;
          found_any = true;
          if (e.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC || !e.buf) {
            d.wbuf_partial = true;
            break;
          }
          d.wbufs.push_back({e.buf, e.off, cs_norm_buf_rng(e.buf, e.off, e.rng)});
        }
      }
      if (!found_any || d.wbuf_partial) {
        d.wbuf_partial = true;
        break;
      }
    }
    if (!d.wbuf_partial) {
      std::sort(d.wbufs.begin(), d.wbufs.end());
      d.wbufs.erase(std::unique(d.wbufs.begin(), d.wbufs.end()), d.wbufs.end());
    } else {
      d.wbufs.clear();
    }
  }
}

int cs_dispatch_route(Cb *c, uint8_t kind, uint32_t gx, uint32_t gy, uint32_t gz, bool *from_cs_split) {
  if (from_cs_split) *from_cs_split = false;
  if (!cs_split_enabled() || !c || c->is_secondary) return 2;
  CsSplitState *st = cs_split_state();

  CsDisp d;
  d.pipe = K(c->cs_pipe);
  d.kind = kind;
  d.gx = gx;
  d.gy = gy;
  d.gz = gz;
  d.eye_rp_seq = st->eye_rp_seq;
  const CsPipe *p = nullptr;
  if (auto pi = g.cs_pipes.find(d.pipe); pi != g.cs_pipes.end()) {
    p = &pi->second;
    d.lx = p->lx;
    d.ly = p->ly;
    d.has_wbuf = p->has_wbuf;
    if (!p->mod_ok) d.has_wbuf = d.wbuf_partial = true;
  } else {
    d.has_wbuf = d.wbuf_partial = true;
  }
  cs_gather_disp(c, p, d);

  int eye = 2;
  bool matched = false;
  if (st->active && !st->cur_deviated && !st->cur_overflow) {
    const CsTmpl &T = st->tmpl;
    auto same_step = [&](const CsTmplStep &s) {
      return d.pipe == s.pipe && d.kind == s.kind && d.gx == s.gx && d.gy == s.gy && d.gz == s.gz;
    };
    switch (st->phase) {
      case 0:  // WAIT_P0
        if (d.pipe == T.p0_pipe) {
          if (d.writes_eye_rt && !T.l_steps.empty() && same_step(T.l_steps[0])) {
            eye = T.l_steps[0].eye;
            matched = true;
            st->phase = T.l_steps.size() > 1 ? 1 : 2;
            st->cursor = 1;
          } else {
            st->cur_deviated = true;
            st->phase = 5;
          }
        }
        break;
      case 1:  // IN_L
        if (st->cursor < T.l_steps.size() && same_step(T.l_steps[st->cursor])) {
          eye = T.l_steps[st->cursor].eye;
          st->cursor++;
          matched = true;
          if (st->cursor >= T.l_steps.size()) st->phase = 2;
        } else {
          st->cur_deviated = true;
          st->phase = 5;
        }
        break;
      case 2:  // WAIT_R0
        if (d.pipe == T.p0_pipe) {
          if (d.writes_eye_rt && !T.r_steps.empty() && same_step(T.r_steps[0])) {
            eye = T.r_steps[0].eye;
            matched = true;
            st->phase = T.r_steps.size() > 1 ? 3 : 4;
            st->cursor = 1;
          } else {
            st->cur_deviated = true;
            st->phase = 5;
          }
        }
        break;
      case 3:  // IN_R
        if (st->cursor < T.r_steps.size() && same_step(T.r_steps[st->cursor])) {
          eye = T.r_steps[st->cursor].eye;
          st->cursor++;
          matched = true;
          if (st->cursor >= T.r_steps.size()) st->phase = 4;
        } else {
          st->cur_deviated = true;
          st->phase = 5;
        }
        break;
      case 4:  // DONE
        if (d.pipe == T.p0_pipe) {
          st->cur_deviated = true;
          st->phase = 5;
        }
        break;
      default: break;
    }
  }

  if (st->cur.size() < 2048) st->cur.push_back(std::move(d));
  else st->cur_overflow = true;

  if (matched && (eye == 0 || eye == 1)) {
    if (!c->b_recording || !c->b_ok || c->q_active > 0) {
      st->cur_deviated = true;
      st->phase = 5;
      eye = 2;
    } else if (st->bad_pipes.count(K(c->cs_pipe))) {
      eye = 2;
    } else {
      const int ref = c->pv_a ? 1 : (g.verify ? g.verify : g_mp.verify);  // §DUAL-VERIFY：核對中第一張卡兩串都做
      if ((eye == 0 && ref == 2) || (eye == 1 && ref == 1)) eye = 2;
    }
  }
  if (from_cs_split) *from_cs_split = (eye == 0 || eye == 1);
  if (eye == 1) c->pv_old = true;  // §DUAL-VERIFY：第一張卡沒做右眼這一串
  return eye;
}

bool cs_grp_compat(uint32_t a, uint32_t b, uint8_t kind) {
  if (a == b) return true;
  return kind == 0 && a >= 2 && b >= 2 && (a > b ? a - b : b - a) <= 1;
}

bool cs_disp_compat(const CsDisp &a, const CsDisp &b) {
  return a.pipe == b.pipe && a.kind == b.kind && a.gz == b.gz &&
         cs_grp_compat(a.gx, b.gx, a.kind) && cs_grp_compat(a.gy, b.gy, a.kind);
}

bool cs_build_tmpl(CsSplitState &st, const std::vector<CsDisp> &frame, CsTmpl &cand) {
  cand = CsTmpl {};
  size_t l0 = frame.size();
  for (size_t i = 0; i < frame.size(); i++) {
    if (frame[i].writes_eye_rt && frame[i].eye_rt_w >= 256) {
      l0 = i;
      break;
    }
  }
  if (l0 == frame.size()) {
    st.why = "no eye-rt dispatch";
    snprintf(st.why_buf, sizeof st.why_buf, "n=%zu", frame.size());
    return false;
  }
  const uint64_t p0 = frame[l0].pipe;
  const uint32_t ew = frame[l0].eye_rt_w;

  // P0 本幀必須剛好出現 2 次且第 2 次也寫入並排眼圖
  size_t cnt_p0 = 0, r0 = 0;
  for (size_t i = 0; i < frame.size(); i++) {
    if (frame[i].pipe == p0) {
      cnt_p0++;
      if (cnt_p0 == 2) r0 = i;
    }
  }
  if (cnt_p0 != 2 || r0 <= l0 || !frame[r0].writes_eye_rt) {
    st.why = "p0 count";
    snprintf(st.why_buf, sizeof st.why_buf, "n=%zu l0=%zu p0=0x%llx cnt=%zu r0=%zu ew=%u", frame.size(), l0, (unsigned long long) p0, cnt_p0, r0, ew);
    return false;
  }

  const uint32_t d_seq = frame[r0 - 1].eye_rp_seq - frame[l0].eye_rp_seq;
  const uint32_t r_lim = frame[r0].eye_rp_seq + d_seq;
  size_t r_end = r0 + 1;
  while (r_end < frame.size() && frame[r_end].eye_rp_seq <= r_lim) r_end++;

  const size_t nL = r0 - l0, nR = r_end - r0;
  if (nL < 2 || nR < 2) {
    st.why = "chain length";
    snprintf(st.why_buf, sizeof st.why_buf, "n=%zu l0=%zu r0=%zu r_end=%zu nL=%zu nR=%zu d_seq=%u", frame.size(), l0, r0, r_end, nL, nR, d_seq);
    return false;
  }

  // 以 L[0]=P0 配 R[0]=P0 起算，中間用 LCS 配對其餘筆數（容許僅出現一次的共用 dispatch 穿插）
  std::vector<uint16_t> dp((nL + 1) * (nR + 1), 0);
  auto cell = [&](size_t i, size_t j) -> uint16_t & { return dp[i * (nR + 1) + j]; };
  for (size_t i = nL; i-- > 1;) {
    for (size_t j = nR; j-- > 1;) {
      if (cs_disp_compat(frame[l0 + i], frame[r0 + j])) cell(i, j) = (uint16_t) (1 + cell(i + 1, j + 1));
      else cell(i, j) = std::max(cell(i + 1, j), cell(i, j + 1));
    }
  }
  std::vector<std::pair<size_t, size_t>> pairs;
  pairs.push_back({0, 0});
  for (size_t i = 1, j = 1; i < nL && j < nR;) {
    if (cs_disp_compat(frame[l0 + i], frame[r0 + j]) && cell(i, j) == 1 + cell(i + 1, j + 1)) {
      pairs.push_back({i, j});
      i++;
      j++;
    } else if (cell(i + 1, j) >= cell(i, j + 1)) {
      i++;
    } else {
      j++;
    }
  }
  if (pairs.size() < 2) {
    st.why = "pairs<2";
    snprintf(st.why_buf, sizeof st.why_buf, "n=%zu nL=%zu nR=%zu d_seq=%u", frame.size(), nL, nR, d_seq);
    return false;
  }
  const size_t last_l = pairs.back().first, last_r = pairs.back().second;
  if (pairs.size() * 2 < std::max(last_l + 1, last_r + 1)) {
    st.why = "too few pairs";
    snprintf(st.why_buf, sizeof st.why_buf, "n=%zu nL=%zu nR=%zu pairs=%zu last_l=%zu last_r=%zu", frame.size(), nL, nR, pairs.size(), last_l, last_r);
    return false;
  }

  // 至少要有一對有「左=0、右≈中線」的 UBO / push constant 證據，且該筆涵蓋不跨過另一眼
  const uint32_t m_lo = ew / 2, m_hi = (ew + 1) / 2, m_1 = m_lo > 100 ? m_lo - 1 : m_lo;
  uint32_t fm_lo = 0, fm_hi = 0, fm_1 = 0;
  float fv = (float) m_lo;
  std::memcpy(&fm_lo, &fv, 4);
  fv = (float) m_hi;
  std::memcpy(&fm_hi, &fv, 4);
  fv = (float) m_1;
  std::memcpy(&fm_1, &fv, 4);
  auto is_right_edge = [&](uint32_t v) {
    return v == m_lo || v == m_hi || v == m_1 || v == fm_lo || v == fm_hi || v == fm_1;
  };
  bool has_eye_ev = false;
  for (const auto &pr : pairs) {
    const CsDisp &LA = frame[l0 + pr.first], &RB = frame[r0 + pr.second];
    if (LA.kind != 0 || LA.lx == 0 || LA.gx == 0 || (uint64_t) LA.gx * LA.lx > (uint64_t) m_hi + LA.lx - 1) continue;
    if (RB.kind != 0 || RB.lx == 0 || RB.gx == 0 || (uint64_t) RB.gx * RB.lx > (uint64_t) m_hi + RB.lx - 1) continue;
    if (LA.ubo.empty() || LA.ubo.size() != RB.ubo.size()) continue;
    for (size_t w = 0; w < LA.ubo.size(); w++) {
      if (LA.ubo[w] == 0 && is_right_edge(RB.ubo[w])) {
        has_eye_ev = true;
        break;
      }
    }
    if (has_eye_ev) break;
  }
  if (!has_eye_ev) {
    st.why = "no eye evidence";
    size_t n_ubo = 0, n_fit = 0;
    for (const auto &pr : pairs) {
      const CsDisp &LA = frame[l0 + pr.first];
      if (!LA.ubo.empty()) n_ubo++;
      if (LA.kind == 0 && LA.lx && LA.gx && (uint64_t) LA.gx * LA.lx <= (uint64_t) m_hi + LA.lx - 1) n_fit++;
    }
    snprintf(st.why_buf, sizeof st.why_buf, "nL=%zu nR=%zu pairs=%zu with_ubo=%zu fit=%zu ew=%u", nL, nR, pairs.size(), n_ubo, n_fit, ew);
    return false;
  }

  std::vector<int> l_pair(last_l + 1, -1), r_pair(last_r + 1, -1);
  std::vector<bool> pair_split(pairs.size(), true);
  size_t dg_bad = 0, dg_cover = 0, dg_wb = 0, dg_part = 0, dg_nomod = 0, dg_empty = 0, dg_diff = 0, dg_grp = 0, dg_grp_bad = 0, dg_maxgrp = 0;
  for (size_t k = 0; k < pairs.size(); k++) {
    l_pair[pairs[k].first] = (int) k;
    r_pair[pairs[k].second] = (int) k;
    const CsDisp &LA = frame[l0 + pairs[k].first], &RB = frame[r0 + pairs[k].second];
    if (st.bad_pipes.count(LA.pipe)) pair_split[k] = false, dg_bad++;
    if (LA.has_wbuf || RB.has_wbuf) dg_wb++;
    if (LA.wbuf_partial || RB.wbuf_partial) dg_part++;
    if (LA.lx == 0 || RB.lx == 0) dg_nomod++;
    if ((LA.has_wbuf || RB.has_wbuf) && !LA.wbuf_partial && !RB.wbuf_partial && LA.wbufs.empty()) dg_empty++;
    if (!LA.wbuf_partial && !RB.wbuf_partial && LA.wbufs != RB.wbufs) dg_diff++;
    if ((LA.kind == 0 && LA.lx > 0 && LA.gx > 0 && (uint64_t) LA.gx * LA.lx > (uint64_t) m_hi + LA.lx - 1) ||
        (RB.kind == 0 && RB.lx > 0 && RB.gx > 0 && (uint64_t) RB.gx * RB.lx > (uint64_t) m_hi + RB.lx - 1)) dg_cover++;
    if (LA.kind == 0 && LA.lx > 0 && LA.gx > 0 && (uint64_t) LA.gx * LA.lx > (uint64_t) m_hi + LA.lx - 1) pair_split[k] = false;
    if (RB.kind == 0 && RB.lx > 0 && RB.gx > 0 && (uint64_t) RB.gx * RB.lx > (uint64_t) m_hi + RB.lx - 1) pair_split[k] = false;
  }

  // 會寫 SB／STB 的連續區段：整組要嘛全切、要嘛全不切（兩邊需寫同一批 slice 且沒被鏈外讀走）
  for (size_t k = 0; k < pairs.size();) {
    const CsDisp &LA = frame[l0 + pairs[k].first];
    if (!LA.has_wbuf && !frame[r0 + pairs[k].second].has_wbuf) {
      k++;
      continue;
    }
    size_t e = k + 1;
    while (e < pairs.size() && (frame[l0 + pairs[e].first].has_wbuf || frame[r0 + pairs[e].second].has_wbuf)) e++;
    bool grp_ok = true;
    std::vector<CsBufSlice> grp_wb;
    for (size_t q = k; q < e; q++) {
      const CsDisp &A = frame[l0 + pairs[q].first], &B = frame[r0 + pairs[q].second];
      if (!pair_split[q] || A.wbuf_partial || B.wbuf_partial || A.wbufs.empty() || A.wbufs != B.wbufs) {
        grp_ok = false;
        break;
      }
      for (const auto &s : A.wbufs) {
        for (const auto &bad : st.bad_wbufs) {
          if (s.overlaps(bad)) {
            grp_ok = false;
            break;
          }
        }
        if (!grp_ok) break;
        grp_wb.push_back(s);
      }
      if (!grp_ok) break;
    }
    dg_grp++;
    dg_maxgrp = std::max(dg_maxgrp, e - k);
    if (!grp_ok) dg_grp_bad++;
    if (grp_ok) {
      cand.watch_wbufs.insert(cand.watch_wbufs.end(), grp_wb.begin(), grp_wb.end());
    } else {
      for (size_t q = k; q < e; q++) pair_split[q] = false;
    }
    k = e;
  }
  std::sort(cand.watch_wbufs.begin(), cand.watch_wbufs.end());
  cand.watch_wbufs.erase(std::unique(cand.watch_wbufs.begin(), cand.watch_wbufs.end()), cand.watch_wbufs.end());

  bool any_l = false, any_r = false;
  cand.l_steps.reserve(last_l + 1);
  for (size_t i = 0; i <= last_l; i++) {
    const CsDisp &D = frame[l0 + i];
    const int8_t e = (l_pair[i] >= 0 && pair_split[(size_t) l_pair[i]]) ? 0 : 2;
    if (e == 0) any_l = true;
    cand.l_steps.push_back({D.pipe, D.kind, D.gx, D.gy, D.gz, e});
  }
  cand.r_steps.reserve(last_r + 1);
  for (size_t j = 0; j <= last_r; j++) {
    const CsDisp &D = frame[r0 + j];
    const int8_t e = (r_pair[j] >= 0 && pair_split[(size_t) r_pair[j]]) ? 1 : 2;
    if (e == 1) any_r = true;
    cand.r_steps.push_back({D.pipe, D.kind, D.gx, D.gy, D.gz, e});
  }
  if (!any_l || !any_r) {
    static int n_detail = 0;
    if (n_detail < 2 && dg_diff > 0) {
      n_detail++;
      for (size_t k = 0; k < pairs.size() && k < 6; k++) {
        const CsDisp &A = frame[l0 + pairs[k].first], &B = frame[r0 + pairs[k].second];
        char sl[96] = {0}, wa[200] = {0}, wb[200] = {0};
        int o = 0;
        if (auto pi = g.cs_pipes.find(A.pipe); pi != g.cs_pipes.end())
          for (const auto &x : pi->second.wbuf_slots) if (o >= 0 && o < (int) sizeof sl - 12) o += snprintf(sl + o, sizeof sl - (size_t) o, "%u.%u ", (unsigned) x.set, (unsigned) x.binding);
        o = 0;
        for (const auto &x : A.wbufs) if (o >= 0 && o < (int) sizeof wa - 48) o += snprintf(wa + o, sizeof wa - (size_t) o, "%llx+%llu/%llu ", (unsigned long long) x.buf, (unsigned long long) x.off, (unsigned long long) x.rng);
        o = 0;
        for (const auto &x : B.wbufs) if (o >= 0 && o < (int) sizeof wb - 48) o += snprintf(wb + o, sizeof wb - (size_t) o, "%llx+%llu/%llu ", (unsigned long long) x.buf, (unsigned long long) x.off, (unsigned long long) x.rng);
        logfmt("SBS compute split detail pair %zu: pipe=0x%llx g=%ux%ux%u slots=[%s] L=[%s] R=[%s]", k, (unsigned long long) A.pipe, A.gx, A.gy, A.gz, sl, wa, wb);
      }
    }
    st.why = "nothing splittable";
    snprintf(st.why_buf, sizeof st.why_buf, "pairs=%zu L=%zu R=%zu bad=%zu cover=%zu wb=%zu partial=%zu nomod=%zu empty=%zu diff=%zu grp=%zu grp_bad=%zu maxgrp=%zu",
             pairs.size(), last_l + 1, last_r + 1, dg_bad, dg_cover, dg_wb, dg_part, dg_nomod, dg_empty, dg_diff, dg_grp, dg_grp_bad, dg_maxgrp);
    return false;
  }
  cand.valid = true;
  cand.p0_pipe = p0;
  return true;
}

void cs_split_end_frame() {
  CsSplitState *st = g.cs_split;
  if (!st) return;
  std::vector<CsDisp> frame;
  frame.swap(st->cur);
  const bool dev = st->cur_deviated || st->cur_overflow;
  st->cur_deviated = st->cur_overflow = false;
  st->phase = 0;
  st->cursor = 0;
  st->eye_rp_seq = 0;

  if (!cs_split_enabled()) {
    static uint64_t n_off = 0;
    if (++n_off <= 2 || (n_off % 3000 == 0 && n_off <= 30000))  // 最多約 12 行，避免長場次洗版
      logfmt("SBS compute split idle #%llu: mode=%d sbs=%d out_local=%d split_off=%d dev_b=%d b_failed=%d", (unsigned long long) n_off, (int) g_mp.mode,
             (int) g_mp.sbs.load(std::memory_order_relaxed), (int) g.out_local, (int) g.split_off, g.dev_b ? 1 : 0, (int) g.b_failed);
    if (st->active) logfmt("SBS compute split stopped (mode changed)");
    st->active = false;
    st->streak = 0;
    st->tmpl = CsTmpl {};
    return;
  }

  CsTmpl cand;
  const bool ok = cs_build_tmpl(*st, frame, cand);
  if (!ok) {
    st->n_fail++;
    // 學不起來：前幾次與之後每 600 幀印一次原因（最多 40 行）
    if (st->why && st->n_why_logs < 40 && (st->n_fail <= 3 || st->n_fail % 600 == 0)) {
      st->n_why_logs++;
      logfmt("SBS compute split not learned #%llu: %s (%s)", (unsigned long long) st->n_fail, st->why, st->why_buf);
    }
    if (st->active) logfmt("SBS compute split fallback (no valid SBS chain)");
    st->active = false;
    st->streak = 0;
    st->tmpl = CsTmpl {};
    return;
  }

  if (dev) {
    logfmt("SBS compute split fallback (mid-frame deviation, re-learning)");
    st->active = false;
    st->streak = 0;
    st->tmpl = std::move(cand);
    return;
  }

  if (st->tmpl.valid && cand == st->tmpl) {
    st->streak++;
    if (!st->active && st->streak >= kCsNeed) {
      st->active = true;
      logfmt("SBS compute split active (streak=%d L=%zu R=%zu watch_wb=%zu)",
             st->streak, st->tmpl.l_steps.size(), st->tmpl.r_steps.size(), st->tmpl.watch_wbufs.size());
    }
  } else {
    static uint64_t n_chg = 0;
    if (!st->active && st->tmpl.valid && (++n_chg <= 3 || n_chg % 600 == 0))
      logfmt("SBS compute split template unstable #%llu: streak=%d L=%zu->%zu R=%zu->%zu wb=%zu->%zu", (unsigned long long) n_chg, st->streak, st->tmpl.l_steps.size(),
             cand.l_steps.size(), st->tmpl.r_steps.size(), cand.r_steps.size(), st->tmpl.watch_wbufs.size(), cand.watch_wbufs.size());
    if (st->active) logfmt("SBS compute split fallback (template changed, re-learning)");
    st->active = false;
    st->streak = 1;
    st->tmpl = std::move(cand);
  }
}

// ---- 第 2c 階段：單筆常數比對後備（VIPLE_MIRROR_CSEYE=1 才開）----

// 回傳 0／1＝只屬於這一眼、2＝兩張卡都做。呼叫端拿著兩層鎖
int cs_eye(Cb *c, uint32_t gx) {
  if (!g.cseye || !g.out_local || g.verify || c->pv_a || g.split_off || !c->b_recording || !c->b_ok || c->q_active > 0) return 2;
  auto pi = g.cs_pipes.find(K(c->cs_pipe));
  if (pi == g.cs_pipes.end() || !pi->second.lx || pi->second.dead) return 2;
  CsPipe &p = pi->second;
  uint32_t ew = 0;
  bool bad = !c->push_stor.empty();
  thread_local std::vector<uint32_t> cur;
  cur.clear();
  for (VkDescriptorSet s : c->csets) {
    if (!s || bad) continue;
    SetRec &r = *set_rec(s);
    if (!r.px || !r.dsl || !r.full) {
      bad = true;
      break;
    }
    std::vector<uint32_t> seen;
    const uint64_t *A = r.px->arena.p;
    for (uint32_t sg = r.head; sg && sg <= r.px->arena.n && !bad; sg = (uint32_t) (A[sg - 1] >> 32))
      seg_each(A, sg, [&](const DescRaw &x, const uint64_t *q) {
        for (uint32_t i = 0; i < x.count && !bad; i++) {
          const uint32_t key = x.binding * 4096u + x.elem + i;
          if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
          seen.push_back(key);
          switch (x.type) {
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
              const View *v = g.views.get(q[i * 3 + 1]);
              auto im = v ? g.images.find(K(v->image)) : g.images.end();
              if (im == g.images.end() || !s1_is_eye_rt(im->second) || im->second.depth > 1 || v->mip) bad = true;
              else if (!ew) ew = im->second.w / 2;
              else if (ew != im->second.w / 2) bad = true;
              break;
            }
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
              if (x.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ? q[i] : q[i * 3]) bad = true;
              break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: bad = true; break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
              auto b = g.s1b_bind.find(q[i * 3]);
              auto m = b == g.s1b_bind.end() ? g.mems.end() : g.mems.find(b->second.mem);
              const uint64_t off = q[i * 3 + 1], rng = q[i * 3 + 2];
              if (m == g.mems.end() || !m->second.shadow || rng == VK_WHOLE_SIZE) break;  // 看不到內容（GPU 上傳的常數）
              const uint64_t at = b->second.off + off;
              const size_t n = std::min<size_t>(rng / 4, kCsWords - std::min(kCsWords, cur.size()));
              if (at + n * 4 > m->second.size_a) break;
              auto *w = (const uint32_t *) ((const uint8_t *) m->second.shadow + at);
              cur.insert(cur.end(), w, w + n);
              break;
            }
            default: break;
          }
        }
      });
  }
  if (bad || !ew || cur.empty() || gx * p.lx > ew + p.lx - 1) return 2;
  const float fe = (float) ew;
  uint32_t fb;
  std::memcpy(&fb, &fe, 4);
  auto side = [&](uint32_t v) { return v == 0 ? 0 : v == ew || v == fb ? 1 : 2; };
  if (p.prev.size() != cur.size()) {
    p.prev = cur, p.sw = 0, p.cand.clear();
    for (uint32_t i = 0; i < cur.size(); i++)
      if (side(cur[i]) != 2) p.cand.push_back(i);
    return 2;
  }
  bool sw = false;
  for (uint32_t i : p.cand) sw = sw || (side(cur[i]) != 2 && side(cur[i]) != side(p.prev[i]));
  std::erase_if(p.cand, [&](uint32_t i) { return side(cur[i]) == 2 || (sw && side(cur[i]) == side(p.prev[i])); });
  p.prev = cur;
  if (p.cand.empty()) {  // 沒有候選了：重來，重來太多次就放棄這條 pipeline
    if (++p.fails > 16) p.dead = true;
    p.prev.clear(), p.sw = 0;
    return 2;
  }
  if (sw) p.sw++;
  if (p.sw < kCsNeed) return 2;
  int e = side(cur[p.cand[0]]);
  for (uint32_t i : p.cand)
    if (side(cur[i]) != e) return 2;
  if (e == 1) c->pv_old = true;  // §DUAL-VERIFY
  return e;
}
