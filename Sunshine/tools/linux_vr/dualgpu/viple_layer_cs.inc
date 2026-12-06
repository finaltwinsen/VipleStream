// SPDX-License-Identifier: GPL-3.0-only
// 第 2c 階段：compute 後處理分眼。VIPLE_MIRROR_CSEYE=1 才開（預設關：只在合成程式上驗過）。
// 看不出是哪一眼的一律兩張卡都做（多花時間，結果一定對）。要分眼，以下每一條都要成立：
//   1. 會寫的東西只有「眼睛尺寸、mip 0」的 storage image；綁了任何 storage buffer／storage texel buffer 就不分（看不出有沒有寫）。
//   2. group 數 × 一個 group 的大小（從 SPIR-V 讀）不超過一隻眼的寬：這一次最多寫半張。
//   3. 常數緩衝區裡有「哪一隻眼」的證據：同一條 pipeline 連續的 dispatch 之間，某個 32 位元的值在 0 和「一隻眼的寬」
//      （整數或浮點）之間切換，切換 kNeed 次以上，而且從來沒有出現過別的值。這就是 view rect 的左緣。
//      剩下的候選值全部一致才算數；有一個不一致就兩張卡都做。
constexpr int kCsNeed = 12;
constexpr size_t kCsWords = 1024;  // 每次最多看 4 KB 的常數

void spirv_local_size(const uint32_t *w, size_t n, uint32_t *x, uint32_t *y) {
  *x = *y = 0;
  if (!w || n < 5 || w[0] != 0x07230203) return;
  uint32_t id[2] {0, 0};
  std::unordered_map<uint32_t, uint32_t> k;
  for (size_t i = 5; i < n;) {
    const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
    if (!wc || i + wc > n || op == 54) break;  // OpFunction：後面不會再有宣告
    if (op == 16 && wc >= 6 && w[i + 2] == 17) *x = w[i + 3], *y = w[i + 4];           // LocalSize
    else if (op == 331 && wc >= 6 && w[i + 2] == 38) id[0] = w[i + 3], id[1] = w[i + 4];  // LocalSizeId
    else if (op == 43 && wc == 4) k[w[i + 2]] = w[i + 3];
    i += wc;
  }
  if (id[0]) *x = k.count(id[0]) ? k[id[0]] : 0, *y = k.count(id[1]) ? k[id[1]] : 0;
}
void cs_note_pipe(VkPipeline p, const VkComputePipelineCreateInfo &ci) {
  CsPipe c;
  if (auto it = g.cs_mod.find(K(ci.stage.module)); ci.stage.module && it != g.cs_mod.end()) c.lx = it->second.first, c.ly = it->second.second;
  for (auto *n = (const VkBaseInStructure *) ci.stage.pNext; n && !c.lx; n = n->pNext)
    if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
      auto *m = (const VkShaderModuleCreateInfo *) n;
      spirv_local_size(m->pCode, m->codeSize / 4, &c.lx, &c.ly);
    }
  g.cs_pipes[K(p)] = c;
}

// 回傳 0／1＝只屬於這一眼、2＝兩張卡都做。呼叫端拿著兩層鎖
int cs_eye(Cb *c, uint32_t gx) {
  if (!g.cseye || !g.out_local || g.verify || g.split_off || !c->b_recording || !c->b_ok || c->q_active > 0) return 2;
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
    for (uint32_t sg = r.head; sg && !bad; sg = (uint32_t) (A[sg - 1] >> 32))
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
  return e;
}
