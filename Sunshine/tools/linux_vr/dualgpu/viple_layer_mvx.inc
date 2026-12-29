// SPDX-License-Identifier: GPL-3.0-only
// 一次繪製畫兩眼（single-pass instanced／multiview）的分眼。搭配 VIPLE_MIRROR_MP=1；VIPLE_MIRROR_MVS：
//   沒設＝分眼（不做逐筆統計）、0＝關、1＝只統計不分眼、2＝分眼＋逐筆統計。
//
// 這類遊戲把兩眼一起畫進一張 2 層的陣列貼圖（第 0 層左眼、第 1 層右眼）：
//   instancing：instance 數乘 2，vertex shader 寫 gl_Layer（Unity 經 DXVK：gl_Layer = (InstanceIndex - BaseInstance) & 1），viewMask=0、layerCount=2
//   multiview ：VkRenderingInfo::viewMask = 3，shader 讀 gl_ViewIndex
// 做法（每張卡只留自己那一眼，draw 照樣兩張卡都錄）：
//   instancing：每條「vertex shader 寫 gl_Layer」的 pipeline 另建單眼版——在進入點函式的 OpReturn 前插入
//               if (gl_Layer != 這張卡的眼) gl_Position = (-2,-2,0,1)；整個圖元落在 clip 範圍外被丟掉。
//               instance 數、間接繪製的 buffer、descriptor、push constant 都不動（instance 數是奇數也沒關係）。
//   multiview ：單眼版 pipeline 與這一層繪圖的 viewMask 改成 1（第一張卡）／2（第二張卡），shader 不動。
// 哪些陣列可以這樣分（Img::mvs_eye = 1，「眼睛陣列」：每張卡上只有自己那一層是對的）：
//   根：XR swapchain 的影像；或逐層複製（第 l 層 → 第 l 層）到 swapchain／另一張眼睛陣列的 2 層來源。
//   附件：和眼睛陣列出現在同一層繪圖裡的 2 層陣列（深度、MSAA color、resolve 目標）。
//   取樣：目標是眼睛陣列的繪圖所取樣的 2 層 color 陣列（後處理鏈；深度格式的不算——set_each_img 只回報 color attachment）。
//   深度取樣：2 層的深度（或深度／模板）陣列，若觀察到的用途全是「分眼的繪圖用整張 2 層的 view 取樣它」（至少在兩個不同幀都看到），
//             也記成眼睛陣列——這樣只畫進它的深度 prepass（沒有 color 附件）也會分眼。看過任何非分眼的用途（非分眼繪圖取樣、只取一層的 view、
//             push descriptor、複製／blit／resolve、所在的繪圖不是整張 2 層的立體繪圖）就記成不可分。
//   認定是一層一層往回傳的，還沒認到之前兩張卡都畫兩眼（結果等於單卡）。
// 只在一層上的繪圖（view 只含眼睛陣列的第 0 層或第 1 層）：只送那一眼的卡（mp_begin_rp 的 tag）。
// 立體繪圖裡沒有單眼版的 pipeline（沒寫 gl_Layer、有 geometry／tessellation、看不到 shader、改寫不了）：那一筆兩張卡都照原樣畫。
// 幀的結尾：遊戲把眼睛陣列複製進 swapchain（xrizer），或直接以 swapchain 為目標的繪圖（原生 OpenXR；同一幀分成幾筆提交時會在第一筆就擷取）。
//
// 已知限制：
//   - 每張卡上「另一眼」那一層的內容是舊的或空的；讀它的東西（桌面鏡像、CPU 讀回）會不對，不影響兩眼的輸出。
//   - 兩眼共用、但長得像眼睛陣列的 2 層 color 陣列（例如兩層各放一個 cascade、被主繪圖取樣）會被誤認；用 VIPLE_MIRROR_MP_VERIFY 核對擋。
//   - 傳統 render pass（不是 dynamic rendering）只有原生 Vulkan 引擎那條路（viple_layer_nvk.inc）分眼。
//   - 單眼版 pipeline 是同步多編兩條，第一次用到新 pipeline 時比較慢。

void mvs_mark(uint64_t key, Img &im, const char *why) {
  if (im.mvs_eye) return;
  im.mvs_eye = 1;
  g_mvs.n_arr++;
  g_mvs.learn_until.store(g_mp.frame.load() + 180);
  g_mvs.last_mark_f.store(g_mp.frame.load());  // 眼睛陣列集合最近一次變動的幀：深度取樣的「待定」靠它判斷集合是否已穩定
  if (g_mvs.mark_logs++ < 120)
    logfmt("MVS：影像 %llx %ux%u fmt=%d samples=%u 記成眼睛陣列（%s）", (unsigned long long) key, im.w, im.h, (int) im.format, (unsigned) im.samples, why);
}
// 2 層的深度（或深度／模板）陣列：只當 depth-stencil attachment 用，不當 color attachment
bool mvs_is_depth2(const Img &im) {
  return im.layers == 2 && (im.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && !(im.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
}
void mvs_dep_other(uint64_t key, Img &im, const char *why);
void mvs_unmark(uint64_t key, Img &im, const char *why) {
  if (im.mvs_eye == 2) return;
  im.mvs_eye = 2;
  g_mvs.n_arr_bad++;
  logfmt("MVS：影像 %llx %ux%u fmt=%d 不可分眼（%s）；用到它的繪圖之後兩張卡都畫兩眼", (unsigned long long) key, im.w, im.h, (int) im.format, why);
  // 若這張影像是由深度取樣正向規則認定的，撤回時必須連帶把來源深度標為不可分，否則另一眼的深度會殘留舊資料
  if (im.mvs_fwd_src) {
    const uint64_t src = im.mvs_fwd_src;
    im.mvs_fwd_src = 0;
    auto it = g.images.find(src);
    if (it != g.images.end()) mvs_dep_other(src, it->second, "由它正向認定的輸出影像不可分眼");
  }
}

// ---------------------------------------------------------------- SPIR-V 改寫

bool mvs_rewrite(const uint32_t *w, size_t n, uint32_t eye, std::vector<uint32_t> &out, const char **why) {
  *why = "";
  if (!w || n < 5 || w[0] != 0x07230203) return *why = "不是 SPIR-V", false;
  struct Ty {
    uint32_t op, a, b;
  };
  std::unordered_map<uint32_t, Ty> types;
  std::unordered_map<uint32_t, uint32_t> ptr, ptr_sc, var_type, var_sc;
  std::unordered_map<uint32_t, std::vector<uint32_t>> structs;
  uint32_t entry = 0, layer_var = 0, pos_var = 0, bound = w[3];
  uint32_t pos_struct = 0, pos_member = 0;
  bool pos_in_struct = false;
  size_t first_fn = 0;
  bool have_entry = false;
  for (size_t i = 5; i < n;) {
    const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
    if (!wc || i + wc > n) return *why = "指令長度不對", false;
    if (op == 15 && wc >= 3 && w[i + 1] == 0 && !have_entry) entry = w[i + 2], have_entry = true;
    else if (op == 71 && wc >= 4 && w[i + 2] == 11) {
      if (w[i + 3] == 9) layer_var = w[i + 1];
      else if (w[i + 3] == 0) pos_var = w[i + 1];
    } else if (op == 72 && wc >= 5 && w[i + 3] == 11 && w[i + 4] == 0) pos_struct = w[i + 1], pos_member = w[i + 2], pos_in_struct = true;  // gl_PerVertex 的 gl_Position（glslang 的樣式）
    else if (op == 30 && wc >= 2) structs[w[i + 1]].assign(w + i + 2, w + i + wc);
    else if (op == 20 && wc >= 2) types[w[i + 1]] = {op, 0, 0};
    else if ((op == 21 && wc >= 4) || (op == 23 && wc >= 4)) types[w[i + 1]] = {op, w[i + 2], w[i + 3]};
    else if (op == 22 && wc >= 3) types[w[i + 1]] = {op, w[i + 2], 0};
    else if (op == 32 && wc >= 4) ptr[w[i + 1]] = w[i + 3], ptr_sc[w[i + 1]] = w[i + 2];
    else if (op == 59 && wc >= 4) var_type[w[i + 2]] = w[i + 1], var_sc[w[i + 2]] = w[i + 3];
    else if (op == 54 && !first_fn) first_fn = i;
    i += wc;
  }
  if (!have_entry || !first_fn) return *why = "不是 vertex shader", false;
  uint32_t pos_t = 0;
  if (!pos_var && pos_in_struct) {  // gl_Position 在輸出的 struct 裡：找那個 struct 的 Output 變數
    for (auto &v : var_type)
      if (var_sc[v.first] == 3 && ptr.count(v.second) && ptr[v.second] == pos_struct) pos_var = v.first;
    auto st = structs.find(pos_struct);
    if (!pos_var || st == structs.end() || pos_member >= st->second.size()) return *why = "找不到 gl_Position 所在的輸出變數", false;
    pos_t = st->second[pos_member];
  } else pos_in_struct = false;
  if (!layer_var || !pos_var) return *why = "找不到 gl_Layer 或 gl_Position 變數", false;
  auto vl = var_type.find(layer_var), vp = var_type.find(pos_var);
  if (vl == var_type.end() || vp == var_type.end() || !ptr.count(vl->second) || !ptr.count(vp->second)) return *why = "找不到變數宣告", false;
  const uint32_t layer_t = ptr[vl->second];
  if (!pos_in_struct) pos_t = ptr[vp->second];
  if (!types.count(layer_t) || types[layer_t].op != 21) return *why = "gl_Layer 不是整數", false;
  if (!types.count(pos_t) || types[pos_t].op != 23 || types[pos_t].b != 4) return *why = "gl_Position 不是 vec4", false;
  const uint32_t float_t = types[pos_t].a;
  std::vector<uint32_t> decl;
  auto fresh = [&] { return bound++; };
  uint32_t bool_t = 0, bvec4_t = 0;
  for (auto &t : types)
    if (t.second.op == 20) bool_t = t.first;
  if (!bool_t) {
    bool_t = fresh();
    decl.insert(decl.end(), {(2u << 16) | 20, bool_t});
  }
  for (auto &t : types)
    if (t.second.op == 23 && t.second.a == bool_t && t.second.b == 4) bvec4_t = t.first;
  if (!bvec4_t) {
    bvec4_t = fresh();
    decl.insert(decl.end(), {(4u << 16) | 23, bvec4_t, bool_t, 4u});
  }
  const uint32_t c_eye = fresh(), c_m2 = fresh(), c_0 = fresh(), c_1 = fresh(), c_out = fresh();
  auto fl = [](float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    return u;
  };
  decl.insert(decl.end(), {(4u << 16) | 43, layer_t, c_eye, eye});
  decl.insert(decl.end(), {(4u << 16) | 43, float_t, c_m2, fl(-2.0f)});
  decl.insert(decl.end(), {(4u << 16) | 43, float_t, c_0, fl(0.0f)});
  decl.insert(decl.end(), {(4u << 16) | 43, float_t, c_1, fl(1.0f)});
  decl.insert(decl.end(), {(7u << 16) | 44, pos_t, c_out, c_m2, c_m2, c_0, c_1});
  uint32_t pos_ptr_t = 0, c_member = 0;
  if (pos_in_struct) {  // 要一個「指向輸出 vec4 的指標」型別與成員編號的常數
    for (auto &pt : ptr)
      if (pt.second == pos_t && ptr_sc[pt.first] == 3) pos_ptr_t = pt.first;
    if (!pos_ptr_t) {
      pos_ptr_t = fresh();
      decl.insert(decl.end(), {(4u << 16) | 32, pos_ptr_t, 3u, pos_t});
    }
    c_member = fresh();
    decl.insert(decl.end(), {(4u << 16) | 43, layer_t, c_member, pos_member});
  }
  out.clear();
  out.reserve(n + 96);
  out.insert(out.end(), w, w + 5);
  bool in_entry = false;
  int patched = 0;
  for (size_t i = 5; i < n;) {
    const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
    if (i == first_fn) out.insert(out.end(), decl.begin(), decl.end());
    if (op == 54) in_entry = w[i + 2] == entry;
    if (in_entry && op == 254) return *why = "進入點函式有回傳值", false;
    if (in_entry && op == 253) {
      const uint32_t l = fresh(), c = fresh(), cv = fresh(), p = fresh(), s = fresh();
      out.insert(out.end(), {(4u << 16) | 61, layer_t, l, layer_var});
      out.insert(out.end(), {(5u << 16) | 170, bool_t, c, l, c_eye});
      out.insert(out.end(), {(7u << 16) | 80, bvec4_t, cv, c, c, c, c});
      uint32_t dst = pos_var;
      if (pos_in_struct) {
        dst = fresh();
        out.insert(out.end(), {(5u << 16) | 65, pos_ptr_t, dst, pos_var, c_member});
      }
      out.insert(out.end(), {(4u << 16) | 61, pos_t, p, dst});
      out.insert(out.end(), {(6u << 16) | 169, pos_t, s, cv, p, c_out});
      out.insert(out.end(), {(3u << 16) | 62, dst, s});
      patched++;
    }
    out.insert(out.end(), w + i, w + i + wc);
    if (op == 56) in_entry = false;
    i += wc;
  }
  if (!patched) return *why = "進入點函式沒有 OpReturn", false;
  out[3] = bound;
  return true;
}

// ---------------------------------------------------------------- 單眼版 pipeline

// 複製 pipeline 的 pNext（白名單）；view_mask != ~0u 時改 VkPipelineRenderingCreateInfo::viewMask。遇到不認得的回 false。
bool mvs_clone_pnext(const void *pnext, std::vector<std::vector<uint8_t>> &store, uint32_t view_mask, const void **head) {
  store.clear();
  for (auto *n = (const VkBaseInStructure *) pnext; n; n = n->pNext) {
    size_t sz = 0;
    switch (n->sType) {
      case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: sz = sizeof(VkPipelineRenderingCreateInfo); break;
      case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO: sz = sizeof(VkPipelineCreateFlags2CreateInfo); break;
      case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO: sz = sizeof(VkPipelineRobustnessCreateInfo); break;
      case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO: sz = sizeof(VkRenderingAttachmentLocationInfo); break;
      case VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO: sz = sizeof(VkRenderingInputAttachmentIndexInfo); break;
      case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: sz = sizeof(VkAttachmentSampleCountInfoAMD); break;
      case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO: continue;
      case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR:
        if (!g.nvk) return false;
        sz = sizeof(VkPipelineFragmentShadingRateStateCreateInfoKHR);
        break;
      default: return false;
    }
    store.emplace_back(sz);
    std::memcpy(store.back().data(), n, sz);
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO && view_mask != ~0u) ((VkPipelineRenderingCreateInfo *) store.back().data())->viewMask = view_mask;
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO)
      ((VkPipelineCreateFlags2CreateInfo *) store.back().data())->flags &= ~(VkPipelineCreateFlags2) (VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT | VK_PIPELINE_CREATE_2_DERIVATIVE_BIT);
  }
  for (size_t i = 0; i < store.size(); i++) ((VkBaseOutStructure *) store[i].data())->pNext = i + 1 < store.size() ? (VkBaseOutStructure *) store[i + 1].data() : nullptr;
  *head = store.empty() ? nullptr : store[0].data();
  return true;
}

// ci：應用程式給的；bi：第二張卡用的那一份（handle 已換好；第二張卡沒有鏡像時是 nullptr）。不可以拿著 g.mu（編譯很慢）。
void mvs_pipe_eye(VkDevice dev_a, VkPipeline app, const VkGraphicsPipelineCreateInfo &ci, const VkGraphicsPipelineCreateInfo *bi, uint32_t pf, int64_t rp_vm) {
  // rp_vm：傳統 render pass 的 pipeline 所屬 subpass 的 viewMask（nvk_pipe_vm；-1＝不知道或不是原生 Vulkan 那條路）。
  // 0 才建：multiview 的 render pass 把 viewMask 定死在物件裡，換不成單眼
  if (ci.renderPass && rp_vm != 0) return;
  // pipeline library（或由 library 組成的 pipeline）：看不到完整的建立參數，建不出單眼版。instancing 的那一筆照原樣畫就好；
  // multiview 的繪圖卻是整層改 viewMask，裡面出現沒有單眼版的 pipeline 會對不上（那一筆只能不畫）。
  // 所以應用程式一用到 pipeline library，multiview 的分眼就整個關掉（查核時補的；之前要等到那一筆 draw 才發現、已經少畫一筆）。
  bool lib = !ci.pStages || (ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR);
  uint32_t vm = 0;
  for (auto *n = (const VkBaseInStructure *) ci.pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) vm = ((const VkPipelineRenderingCreateInfo *) n)->viewMask;
    if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) lib = true;
  }
  if (ci.renderPass) vm = 0;  // 有 render pass 時 VkPipelineRenderingCreateInfo 不算數
  if (lib) {
    if (g_mvs.mv_ok.exchange(false)) logf("MVS：應用程式用了 pipeline library（建不出單眼版）；multiview 的分眼從此關閉，instancing 的那幾筆照原樣畫");
    return;
  }
  int kind = 0;
  if (vm == 3) kind = 2;
  else if (vm == 0 && (pf & 0x001) && !(pf & 0x4c0)) kind = 1;
  if (!kind) return;
  const char *why = "";
  auto fail = [&](const char *what) {
    std::lock_guard lk(g_mvs.mu);
    g_mvs.n_pk_fail++;
    if (kind == 2) g_mvs.mv_ok.store(false);
    if (g_mvs.rw_logs++ < 40) logfmt("MVS：pipeline %llx 沒有單眼版（%s%s%s）%s", (unsigned long long) K(app), what, why[0] ? "：" : "", why, kind == 2 ? "；multiview 的分眼從此關閉" : "；這條兩張卡都照原樣畫");
  };
  int vsi = -1;
  for (uint32_t i = 0; i < ci.stageCount; i++)
    if (ci.pStages[i].stage == VK_SHADER_STAGE_VERTEX_BIT) vsi = (int) i;
  std::vector<uint32_t> code;
  bool head_ci = false;
  if (kind == 1) {
    if (vsi < 0) return fail("沒有 vertex stage");
    const auto &s = ci.pStages[vsi];
    for (auto *n = (const VkBaseInStructure *) s.pNext; n; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
        if ((const void *) n != s.pNext) return fail("shader 內容不在 pNext 的最前面");
        auto *m = (const VkShaderModuleCreateInfo *) n;
        code.assign(m->pCode, m->pCode + m->codeSize / 4);
        head_ci = true;
      }
    if (!head_ci && s.module) {
      std::lock_guard lk(g_mvs.mu);
      if (auto it = g_mvs.mod_code.find(K(s.module)); it != g_mvs.mod_code.end()) code = it->second;
    }
    if (code.empty()) return fail("看不到 vertex shader 的內容");
  }
  MvsGlobal::EyePipe ep;
  ep.kind = (uint8_t) kind;
  for (int side = 0; side < 2; side++) {
    if (side == 1 && (!bi || !g.dev_b)) continue;
    const VkGraphicsPipelineCreateInfo &src = side ? *bi : ci;
    Disp &d = side ? g.B : g.A;
    VkDevice dv = side ? g.dev_b : dev_a;
    if (!d.create_gp || !d.create_shader || !d.destroy_shader) continue;
    VkGraphicsPipelineCreateInfo x = src;
    std::vector<VkPipelineShaderStageCreateInfo> st(src.pStages, src.pStages + src.stageCount);
    x.pStages = st.data();
    x.flags &= ~(VkPipelineCreateFlags) (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT | VK_PIPELINE_CREATE_DERIVATIVE_BIT);
    x.basePipelineHandle = VK_NULL_HANDLE;
    x.basePipelineIndex = -1;
    std::vector<std::vector<uint8_t>> store;
    if (!mvs_clone_pnext(ci.pNext, store, kind == 2 ? (side ? 2u : 1u) : ~0u, &x.pNext)) {
      fail("pipeline 的 pNext 有不認得的結構");
      break;
    }
    if (side) vrs_pipe(x, store);  // 上面複製的是應用程式原本的設定：不補的話，單眼版會忽略掛上的密度附件
    VkShaderModule tmp = VK_NULL_HANDLE;
    if (kind == 1) {
      std::vector<uint32_t> rw;
      if (!mvs_rewrite(code.data(), code.size(), (uint32_t) side, rw, &why)) {
        {
          std::lock_guard lk(g_mvs.mu);
          g_mvs.n_rw_fail++;
        }
        fail("vertex shader 改寫不了");
        break;
      }
      VkShaderModuleCreateInfo mi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      mi.codeSize = rw.size() * 4;
      mi.pCode = rw.data();
      if (d.create_shader(dv, &mi, nullptr, &tmp) != VK_SUCCESS || !tmp) {
        fail(side ? "第二張卡建改寫後的 shader 失敗" : "第一張卡建改寫後的 shader 失敗");
        continue;
      }
      st[vsi].module = tmp;
      if (head_ci) st[vsi].pNext = ((const VkBaseInStructure *) st[vsi].pNext)->pNext;
      std::lock_guard lk(g_mvs.mu);
      if (!g_mvs.dump_dir.empty() && g_mvs.n_rw_ok < 16) {  // 改寫後的 shader 也存幾份，給 spirv-val 檢查
        char path[600];
        snprintf(path, sizeof path, "%s/mvs_rw_%016llx_e%d.spv", g_mvs.dump_dir.c_str(), (unsigned long long) K(app), side);
        log_push(2, path, std::string((const char *) rw.data(), rw.size() * 4));
      }
      g_mvs.n_rw_ok++;
    }
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult r = d.create_gp(dv, VK_NULL_HANDLE, 1, &x, nullptr, &p);
    if (tmp) d.destroy_shader(dv, tmp, nullptr);
    if (r != VK_SUCCESS || !p) {
      fail(side ? "第二張卡建單眼版失敗" : "第一張卡建單眼版失敗");
      continue;
    }
    (side ? ep.b : ep.a) = p;
  }
  if (kind == 2 && (!ep.a || !ep.b)) {  // multiview 兩張卡都要有，不然這一層繪圖的 viewMask 對不上
    if (ep.a && g.A.destroy_pipe) g.A.destroy_pipe(dev_a, ep.a, nullptr);
    if (ep.b && g.B.destroy_pipe) g.B.destroy_pipe(g.dev_b, ep.b, nullptr);
    g_mvs.mv_ok.store(false);
    return;
  }
  if (!ep.a && !ep.b) return;
  std::lock_guard lk(g_mvs.mu);
  g_mvs.eye_pipe[K(app)] = ep;
  g_mvs.n_eye_pipe.fetch_add(1);
  (kind == 1 ? g_mvs.n_pk_inst : g_mvs.n_pk_mv)++;
  if (g_mvs.rw_logs++ < 40)
    logfmt("MVS：pipeline %llx 的單眼版（%s）第一張卡=%llx 第二張卡=%llx", (unsigned long long) K(app), kind == 1 ? "instancing，改寫 vertex shader" : "multiview，viewMask 1／2", (unsigned long long) K(ep.a),
      (unsigned long long) K(ep.b));
}

// 呼叫端拿著 g.mu
void mvs_pipe_gone(VkDevice dev_a, VkPipeline app) {
  MvsGlobal::EyePipe ep;
  {
    std::lock_guard lk(g_mvs.mu);
    auto it = g_mvs.eye_pipe.find(K(app));
    if (it == g_mvs.eye_pipe.end()) return;
    ep = it->second;
    g_mvs.eye_pipe.erase(it);
    g_mvs.n_eye_pipe.fetch_sub(1);
  }
  if (ep.b && g.B.destroy_pipe) s1b_defer([b = ep.b] { g.B.destroy_pipe(g.dev_b, b, nullptr); });
  if (ep.a && g.A.destroy_pipe) g.A.destroy_pipe(dev_a, ep.a, nullptr);
}

void mvs_bind(Cb *c, VkPipeline pipe) {
  std::lock_guard lk(g_mvs.mu);
  if (g_mvs.on > 0 || g_mp.sbs) {
    auto it = g_mvs.pipe.find(K(pipe));
    c->mvs_pf = it == g_mvs.pipe.end() ? 0x400u : it->second;
  }
  auto it = g_mvs.eye_pipe.find(K(pipe));
  if (it == g_mvs.eye_pipe.end()) c->mvs_pk = 0, c->mvs_pa = c->mvs_pb = VK_NULL_HANDLE;
  else c->mvs_pk = it->second.kind, c->mvs_pa = it->second.a, c->mvs_pb = it->second.b;
}

// ---------------------------------------------------------------- 每一層繪圖、每一筆 draw

// mp_begin_rp 裡呼叫（拿著 g.mu 的內層）。at：這一層繪圖的附件。
void mvs_rp_decide(Cb *c, const VkRenderingInfo *info, MvsAt *at, int n) {
  c->mvs_split = c->mvs_tgt = c->mvs_shape = c->mvs_undec = c->mvs_all_full = false;
  c->mvs_vma = c->mvs_vmb = 0;
  c->mvs_ak[0] = c->mvs_ak[1] = 0;
  if (g_mvs.split <= 0 || n == 0) return;
  bool any_eye = false, all_full = true, bad = false, undec = false;
  int nk = 0;
  for (int i = 0; i < n; i++) {
    Img &im = *at[i].im;
    if (im.layers == 2 && im.mvs_eye == 0 && mp_is_sc(at[i].key)) mvs_mark(at[i].key, im, "XR swapchain");
    // 記下 2 層附件的 key（log 與深度正向傳遞用）；2 層的 color 附件還沒認定＝這一層繪圖是不是眼睛陣列目標還沒定（深度取樣先記待定）
    if (im.layers == 2 && nk < 2) c->mvs_ak[nk++] = at[i].key;
    if (im.layers == 2 && im.mvs_eye == 0 && !mvs_is_depth2(im)) undec = true;
    if (im.mvs_eye == 1) any_eye = true;
    if (im.mvs_eye == 2) bad = true;
    if (!(im.layers == 2 && at[i].base == 0 && at[i].n == 2)) all_full = false;
  }
  c->mvs_all_full = all_full;
  c->mvs_undec = undec && !any_eye && !bad;
  const bool inst = info->viewMask == 0 && info->layerCount == 2, mv = info->viewMask == 3;
  if (bad) {
    if ((inst || mv) && all_full && !c->nvk_sec) g_mvs.s[8].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (!any_eye) return;
  for (int i = 0; i < n; i++)
    if (at[i].im->layers == 2 && at[i].im->mvs_eye == 0) mvs_mark(at[i].key, *at[i].im, "和眼睛陣列在同一層繪圖");
  c->mvs_tgt = true;
  c->mvs_undec = false;
  c->mvs_shape = (inst || mv) && all_full;
  if (!c->mvs_shape) {
    // 深度取樣規則記下的深度陣列出現在不是整張 2 層立體繪圖的繪圖裡：不是我們預期的用法，撤回
    for (int i = 0; i < n; i++)
      if (at[i].im->mvs_dep && at[i].im->mvs_eye == 1) at[i].im->mvs_dbad = 1, g_mvs.n_dep_rev.fetch_add(1, std::memory_order_relaxed), mvs_unmark(at[i].key, *at[i].im, "深度陣列出現在不是整張 2 層立體繪圖的繪圖");
    return;
  }
  if ((mv && !g_mvs.mv_ok.load()) || !c->b_recording || !c->b_ok || g.split_off || g.b_failed) {
    if (!c->nvk_sec) g_mvs.s[1].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  c->mvs_split = true;
  if (mv) {
    // §DUAL-VERIFY：核對中的 command buffer 第一張卡照原樣兩眼都畫（等於 VERIFY=A）。stale 注入時每 3 層有一層（從第一層起）仍只畫左眼
    const bool a_both = g_mp.verify == 1 || (c->pv_a && !(g_pv_fault.load(std::memory_order_relaxed) == 2 && c->pv_n++ % 3 == 0));
    c->mvs_vma = a_both ? 0 : 1;
    c->mvs_vmb = g_mp.verify == 2 ? 0 : 2;
  }
  if (!c->nvk_sec) g_mvs.s[0].fetch_add(1, std::memory_order_relaxed);  // 次級：同一層由主 command buffer 算過
}

// 非分眼的用途：2 層深度陣列（由深度取樣規則記的，或還沒認的候選）從此不可分／不再是候選
void mvs_dep_other(uint64_t key, Img &im, const char *why) {
  if (!mvs_is_depth2(im) || !(im.mvs_dep || im.mvs_eye == 0)) return;
  if (!im.mvs_dbad && im.mvs_eye == 0) {  // 還沒認定的候選被標壞：也算進統計
    g_mvs.n_dep_bad.fetch_add(1, std::memory_order_relaxed);
    if (g_mvs.dep_logs.fetch_add(1, std::memory_order_relaxed) < 60) logfmt("MVS：深度候選 %llx %ux%u 標為不可分眼（%s）", (unsigned long long) key, im.w, im.h, why);
  }
  im.mvs_dbad = 1;
  im.mvs_dpend = 0;
  if (im.mvs_dep && im.mvs_eye == 1) g_mvs.n_dep_rev.fetch_add(1, std::memory_order_relaxed), mvs_unmark(key, im, why);
}

// 深度取樣規則：目標是眼睛陣列的繪圖取樣到 2 層深度陣列。呼叫端拿著 g.mu。
// 分眼的用途＝這一層繪圖長得像可分眼的立體繪圖，而且用整張 2 層（第 0 層起、2 層）的 view 取樣；其他一律是非分眼用途。
void mvs_dep_sample(Cb *c, uint64_t id, const ImgSub *x) {
  auto it = g.images.find(id);
  if (it == g.images.end()) return;
  Img &im = it->second;
  if (!mvs_is_depth2(im) || im.mvs_eye == 2 || (im.mvs_eye == 1 && !im.mvs_dep)) return;  // 別的規則認定的不管
  if (!(c->mvs_shape && x && x->base == 0 && x->n == 2)) {
    // 取樣的這一層繪圖還有 2 層 color 附件沒認定是不是眼睛陣列：眼睛陣列的認定是一層一層往回傳的，
    // 這時下結論會太早。只要 mvs_undec 為真，這次觀察一律只記待定（不標壞），不看全域穩定計時器；
    // 之後同一張深度陣列再被取樣時重新判斷：該 pass 的附件已認定（眼睛陣列→走分眼分支；非眼睛→落到下面標壞）。
    // 待定超過 MvsGlobal::kDepPendMax 幀仍未認定，保守視為非分眼用途。
    if (im.mvs_eye == 0 && !im.mvs_dbad && !im.mvs_dep && c->mvs_undec) {
      const uint64_t f = g_mp.frame.load(std::memory_order_relaxed);
      if (!im.mvs_dpend) {
        im.mvs_dpend = 1;
        im.mvs_dpend_f = f;
        if (g_mvs.dep_logs.fetch_add(1, std::memory_order_relaxed) < 60)
          logfmt("MVS：深度陣列 %llx %ux%u 被附件還沒認定的 pass 取樣，先記待定（pass %ux%u layers=%u shape=%d pend=1 attach=%llx/%llx）", (unsigned long long) id, im.w, im.h, c->render_w, c->render_h, (unsigned) c->rp_layers, c->mvs_shape ? 1 : 0, (unsigned long long) c->mvs_ak[0], (unsigned long long) c->mvs_ak[1]);
        return;
      }
      if (f < im.mvs_dpend_f + MvsGlobal::kDepPendMax) return;
      if (g_mvs.dep_logs.fetch_add(1, std::memory_order_relaxed) < 60)
        logfmt("MVS：深度陣列 %llx %ux%u 待定超過 %u 幀仍未認定，保守視為非分眼（pend=1 attach=%llx/%llx）", (unsigned long long) id, im.w, im.h, (unsigned) MvsGlobal::kDepPendMax, (unsigned long long) c->mvs_ak[0], (unsigned long long) c->mvs_ak[1]);
    }
    // 正向傳遞規則：已認定的深度眼睛陣列被「2 層 color 附件還沒認定、整張 2 層」的 pass 用整張 2 層 view 取樣時，
    // 代表這個 pass 也是逐眼寫入 2 層輸出；把還沒認定的非深度 2 層附件記成眼睛陣列並保留深度不撤回
    if (im.mvs_dep && im.mvs_eye == 1 && c->mvs_undec && c->mvs_all_full && x && x->base == 0 && x->n == 2 && c->rp_layers == 2) {
      bool any = false;
      for (int k = 0; k < 2; k++) {
        if (!c->mvs_ak[k]) continue;
        auto a = g.images.find(c->mvs_ak[k]);
        if (a == g.images.end() || a->second.layers != 2 || mvs_is_depth2(a->second) || a->second.mvs_eye == 2) continue;
        if (a->second.mvs_eye == 0) {
          a->second.mvs_fwd_src = id;
          mvs_mark(c->mvs_ak[k], a->second, "取樣眼睛深度陣列的 2 層立體繪圖的輸出");
        }
        any = true;
      }
      if (any) return;
    }
    // 非分眼的取樣：點名這一層繪圖（大小、是否立體形狀、附件 key）和影像（mvs_unmark 另外會記影像撤回的那一行）
    if ((im.mvs_dep && im.mvs_eye == 1) || (im.mvs_eye == 0 && !im.mvs_dbad)) {
      if (g_mvs.dep_logs.fetch_add(1, std::memory_order_relaxed) < 60)
        logfmt("MVS：深度陣列 %llx %ux%u 被非分眼的 pass 取樣（pass %ux%u layers=%u shape=%d push=%d attach=%llx/%llx pend=%d）；不可分眼", (unsigned long long) id, im.w, im.h, c->render_w, c->render_h, (unsigned) c->rp_layers, c->mvs_shape ? 1 : 0, x ? 0 : 1, (unsigned long long) c->mvs_ak[0], (unsigned long long) c->mvs_ak[1], (int) im.mvs_dpend);
    }
    return mvs_dep_other(id, im, "深度陣列被非分眼的繪圖或單層 view 取樣");
  }
  im.mvs_dpend = 0;  // 這一次是分眼用途：之前的待定作廢
  if (im.mvs_dbad || im.mvs_dep) return;
  const uint64_t f = g_mp.frame.load(std::memory_order_relaxed) + 1;
  if (im.mvs_dlast == f) return;
  im.mvs_dlast = f;
  if (++im.mvs_dseen < 2) return;
  im.mvs_dep = 1;
  g_mvs.n_dep++;
  mvs_mark(id, im, "深度陣列只被分眼的繪圖取樣");
}

void mvs_scan_depth(Cb *c);

// 所有 pass 的每一筆 draw：有深度候選時，學習期每筆、之後每 64 幀的那一幀，檢查綁到的深度陣列
// 沒有深度候選（n_depc==0）或分眼未啟用時只花兩次 relaxed 讀取
void mvs_depth_draw(Cb *c) {
  if (g_mvs.n_depc.load(std::memory_order_relaxed) <= 0 || g_mvs.split <= 0) return;
  const uint64_t f = g_mp.frame.load(std::memory_order_relaxed);
  if (f >= g_mvs.learn_until.load(std::memory_order_relaxed) && (f & 63) != 0) return;
  mvs_scan_depth(c);
}

// 目標是眼睛陣列的繪圖取樣到的 2 層 color 陣列：也是眼睛陣列（學習期才掃）
void mvs_scan_samples(Cb *c) {
  HotLock lk(g.mu);
  auto see = [&](uint64_t id) {
    auto it = g.images.find(id);
    if (it == g.images.end() || it->second.layers != 2 || it->second.mvs_eye) return;
    mvs_mark(id, it->second, "被畫進眼睛陣列的繪圖取樣");
  };
  for (VkDescriptorSet s : c->gsets)
    set_each_img(s, [&](bool st, const ImgSub &x) {
      if (!st) see(x.img);
    });
  for (uint64_t id : c->push_imgs) see(id);
  mvs_scan_depth(c);
}

// 這一筆 draw 的描述子集綁到的 2 層深度陣列（候選或已認的）：逐一檢查是不是非分眼的用途。
// 呼叫端拿著 g.mu（HotLock 可重入）。沒有深度候選時由呼叫端用 n_depc 提早離開。
// 走一個描述子集裡綁到的深度附件（set_each_img 不回報深度格式的 attachment，這裡自己走一遍）；fn(影像 id, view 範圍)
template <class F> void mvs_depth_sets(VkDescriptorSet s, F fn) {
  if (!s) return;
  SetRec &r = *set_rec(s);
  if (!r.px || !r.dsl) return;
  std::vector<uint32_t> seen;
  set_arena_imgs(r, seen, [&](uint32_t, bool, const ImgSub &x, bool dep) {
    if (dep) fn(x.img, &x);
  }, true);
  if (r.imgs)
    for (auto &e : *r.imgs)
      if (e.dep && std::find(seen.begin(), seen.end(), e.key) == seen.end()) fn(e.sub.img, &e.sub);
}

void mvs_scan_depth(Cb *c) {
  if (g_mvs.n_depc.load(std::memory_order_relaxed) <= 0) return;
  HotLock lk(g.mu);
  for (VkDescriptorSet s : c->gsets) mvs_depth_sets(s, [&](uint64_t id, const ImgSub *x) { mvs_dep_sample(c, id, x); });
  for (uint64_t id : c->push_imgs) mvs_dep_sample(c, id, nullptr);  // push descriptor 不知道 view 的範圍：有深度候選就當非分眼用途（保守）
}

// compute dispatch：compute 描述子集綁到候選或已認定的 2 層深度陣列，一律是非分眼用途。呼叫端拿著 g.mu。
void mvs_dep_compute(Cb *c) {
  if (!c || g_mvs.n_depc.load(std::memory_order_relaxed) <= 0 || g_mvs.split <= 0) return;
  const uint64_t f = g_mp.frame.load(std::memory_order_relaxed);
  if (f >= g_mvs.learn_until.load(std::memory_order_relaxed) && (f & 63) != 0) return;
  HotLock lk(g.mu);
  for (VkDescriptorSet s : c->csets)
    mvs_depth_sets(s, [&](uint64_t id, const ImgSub *) {
      auto it = g.images.find(id);
      if (it != g.images.end()) mvs_dep_other(id, it->second, "深度陣列被 compute 綁定");
    });
}

// image→buffer 拷貝：讀走深度陣列的內容，是非分眼用途。呼叫端拿著 g.mu。
void mvs_dep_img_use(VkImage img, const char *why) {
  if (g_mvs.n_depc.load(std::memory_order_relaxed) <= 0 || g_mvs.split <= 0) return;
  auto it = g.images.find(K(img));
  if (it != g.images.end()) mvs_dep_other(K(img), it->second, why);
}

// 每一筆 draw 之前：決定兩張卡各自要不要用單眼版；和已經綁的不同就重綁。回傳 true＝這一筆不能畫（multiview 對不上）。
bool mvs_draw_state(Cb *c) {
  uint8_t want = 0;
  bool skip = false;
  if (c->mvs_split) {
    if (c->mvs_vma || c->mvs_vmb) {
      if (c->mvs_pk == 2) {
        want = (uint8_t) ((c->mvs_vma ? 1 : 0) | (c->mvs_vmb ? 2 : 0));
        // multiview 是整層改 viewMask，沒辦法像 instancing 那樣逐筆退回：query 進行中的這一筆在每張卡上只算到一眼
        //（occlusion query 會少算另一眼看得到的部分）。看到一次就把 multiview 的分眼關掉，下一層繪圖起兩張卡都畫兩眼。（查核時補的）
        if ((c->q_active > 0 || !c->aq.empty()) && g_mvs.mv_ok.exchange(false)) logf("MVS：multiview 的分眼繪圖期間有 query 在進行（這一次的結果只算到一眼）；multiview 的分眼從此關閉");
      } else {
        skip = true;
        g_mvs.mv_ok.store(false);
        if (g_mvs.s[6].fetch_add(1, std::memory_order_relaxed) < 4) logf("MVS：multiview 的繪圖裡出現沒有單眼版的 pipeline，這一筆不畫；multiview 的分眼從此關閉");
      }
    } else if (c->mvs_pk == 1 && c->b_recording && c->b_ok && c->skip_rp == 0 && !g.split_off && !g.b_failed) {
      if (c->q_active > 0 || !c->aq.empty()) g_mvs.s[7].fetch_add(1, std::memory_order_relaxed);
      else {
        const bool a_both = g_mp.verify == 1 || (c->pv_a && !(g_pv_fault.load(std::memory_order_relaxed) == 2 && pv_fault_hit(c)));  // §DUAL-VERIFY
        if (c->mvs_pa && !a_both) want |= 1;
        if (c->mvs_pb && g_mp.verify != 2) want |= 2;
      }
    }
    g_mvs.s[want ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
    if (g.nvk && c->is_secondary) c->nvk_one |= want;  // 執行時要核對（nvk_exec_sec）
  }
  if (c->mvs_tgt) {
    const uint64_t f = g_mp.frame.load(std::memory_order_relaxed);
    if (f < g_mvs.learn_until.load(std::memory_order_relaxed) || (f & 63) == 0) mvs_scan_samples(c);
  }
  if (want != c->mvs_bound && c->has_pipe && c->cur_pipe) {
    c->mvs_want = want;
    bind_pipe_lazy(c, VK_PIPELINE_BIND_POINT_GRAPHICS, c->cur_pipe);
  }
  c->mvs_want = want;
  return skip;
}

// pipe_emit 用：這張卡現在要綁的單眼版（沒有回 VK_NULL_HANDLE）；順便記下已經綁了哪一種
VkPipeline mvs_pipe_for(Cb *c, const BindRec &r, bool on_b) {
  if (r.bp != VK_PIPELINE_BIND_POINT_GRAPHICS || r.pipe != c->cur_pipe) return VK_NULL_HANDLE;
  const uint8_t bit = on_b ? 2 : 1;
  VkPipeline ov = (c->mvs_want & bit) ? (on_b ? c->mvs_pb : c->mvs_pa) : VK_NULL_HANDLE;
  c->mvs_bound = (uint8_t) ((c->mvs_bound & ~bit) | (ov ? bit : 0));
  return ov;
}

// 每眼一個 XR swapchain（§VR-DUALGPU-WIN，2026-12-09）：OpenComposite 的 DX11 合成器每眼開一個只有一層的 swapchain，
// 每幀把遊戲 2 層陣列的第 k 層複製（CopySubresourceRegion→vkCmdCopyImage2）進第 k 眼的 swapchain；遊戲送的是 MSAA 陣列時
// 先 ResolveSubresource 第 k 層到一張單層的中間貼圖、再整張複製進去（中間貼圖記著它是從哪一層 resolve 來的：Img::mvs_rsrc）。
// swapchain 的眼別看 runtime 給的 proj_eye（mp_sc_eye）；第一幀交出去之前還不知道，這時不記也不撤（從下一幀開始認）。
// 兩層都各自進了自己那一眼才記成眼睛陣列（複製順序、只複製一部分都不影響）；第 k 層進了另一眼＝不是眼睛陣列，記成不可分。
// 回傳 true＝這一筆是「進單層 swapchain」的情形，處理完了（不再走下面 2 層 swapchain 的規則）。
bool mvs_note_eye_sc(uint64_t skey, Img &src, uint64_t dkey, const VkImageSubresourceLayers &ss) {
  uint64_t rk = skey;
  Img *r = &src;
  uint32_t rl = ss.baseArrayLayer;
  if (src.layers == 1 && src.mvs_rsrc) {  // 單層的中間貼圖：算到它 resolve 來源的那一層
    auto it = g.images.find(src.mvs_rsrc);
    if (it == g.images.end() || it->second.layers != 2) return true;
    rk = src.mvs_rsrc, r = &it->second, rl = src.mvs_rlayer;
  } else if (src.layers != 2 || ss.layerCount != 1) return true;
  const int se = mp_sc_eye(dkey);
  if (se < 0 || rl > 1) return true;
  if ((int) rl == se) {
    r->mvs_emask |= (uint8_t) (1u << se);
    if (r->mvs_emask == 3) mvs_mark(rk, *r, rk == skey ? "逐層複製進每眼各自的 XR swapchain" : "逐層 resolve 後複製進每眼各自的 XR swapchain");
  } else if (r->mvs_eye != 2) {
    mvs_unmark(rk, *r, "第 k 層複製進另一眼的 XR swapchain");
  }
  return true;
}

// 複製／blit：逐層對到 swapchain 或眼睛陣列的 2 層來源也是眼睛陣列；跨層的複製讓兩邊都不可分
void mvs_note_xfer(uint64_t skey, Img &src, uint64_t dkey, Img &dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, bool dst_is_sc) {
  if (g_mvs.split <= 0) return;
  mvs_dep_other(skey, src, "深度陣列被複製／blit");
  mvs_dep_other(dkey, dst, "深度陣列被複製／blit");
  if (dst_is_sc && dst.layers == 1) {
    if (ds.layerCount == 1) mvs_note_eye_sc(skey, src, dkey, ss);
    return;
  }
  if (dst.layers == 1) dst.mvs_rsrc = 0;  // 中間貼圖被別的複製蓋掉：resolve 來源不算數了
  const bool d_eye = dst.layers == 2 && (dst_is_sc || dst.mvs_eye == 1);
  if (dst_is_sc && dst.layers == 2 && dst.mvs_eye == 0) mvs_mark(dkey, dst, "XR swapchain");
  if (src.layers == 2 && d_eye) {
    if (ss.baseArrayLayer == ds.baseArrayLayer && ss.layerCount == ds.layerCount) mvs_mark(skey, src, "逐層複製到眼睛陣列");
    else if (src.mvs_eye != 2) mvs_unmark(skey, src, "跨層複製到眼睛陣列");
  } else if (src.layers == 2 && src.mvs_eye == 1 && dst.layers == 2 && (ss.baseArrayLayer != ds.baseArrayLayer || ss.layerCount != ds.layerCount)) {
    mvs_unmark(skey, src, "跨層複製到別的陣列");
  }
}

// vkCmdResolveImage／2（產生的包裝呼叫，拿著 g.mu）：只管目的是單層的情形——resolve 直接進某一眼的 XR swapchain，
// 或 resolve 到單層的中間貼圖（記下來源，之後整張複製進 swapchain 時算到來源的那一層）。目的是 2 層的照舊不看（Linux 的路徑不變）。
void mvs_note_resolve(VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds) {
  if (mp_mode() <= 0 || g_mvs.split <= 0) return;
  auto is = g.images.find(K(src)), id = g.images.find(K(dst));
  if (is == g.images.end() || id == g.images.end()) return;
  mvs_dep_other(K(src), is->second, "深度陣列被 resolve");
  mvs_dep_other(K(dst), id->second, "深度陣列被 resolve");
  if (id->second.layers != 1) return;
  Img &S = is->second, &D = id->second;
  if (mp_is_sc(K(dst))) {
    if (ds.layerCount == 1) mvs_note_eye_sc(K(src), S, K(dst), ss);
    return;
  }
  if (S.layers == 2 && ss.layerCount == 1 && ss.baseArrayLayer < 2) D.mvs_rsrc = K(src), D.mvs_rlayer = (uint8_t) ss.baseArrayLayer;
  else D.mvs_rsrc = 0;
}

// ---------------------------------------------------------------- 統計與核對用的傾印

void mvs_split_stats(double frames) {
  if (g_mvs.split <= 0) return;
  uint64_t v[MvsGlobal::kS];
  for (int i = 0; i < MvsGlobal::kS; i++) v[i] = g_mvs.s[i].exchange(0, std::memory_order_relaxed);
  uint64_t ni, nm, nf, ro, rf, na, nb, nd, nr, nbd;
  {
    std::lock_guard lk(g_mvs.mu);
    ni = g_mvs.n_pk_inst, nm = g_mvs.n_pk_mv, nf = g_mvs.n_pk_fail, ro = g_mvs.n_rw_ok, rf = g_mvs.n_rw_fail;
  }
  na = g_mvs.n_arr, nb = g_mvs.n_arr_bad, nd = g_mvs.n_dep, nr = g_mvs.n_dep_rev.load(std::memory_order_relaxed), nbd = g_mvs.n_dep_bad.load(std::memory_order_relaxed);
  const double d = frames > 0 ? frames : 1.0;
  logfmt("MVS-SPLIT 每幀：立體RP 分眼=%.1f 沒分=%.1f 因不可分附件沒分=%.1f | 立體RP 裡的 draw 分眼=%.1f 照原樣(沒有單眼版)=%.1f 其中query期間=%.1f multiview不合=%.1f | 逐層RP 左=%.1f 右=%.1f | 累計 眼睛陣列=%llu 其中深度陣列=%llu 深度陣列被非分眼用途撤回=%llu 深度候選被標壞=%llu 不可分=%llu 單眼pipeline instancing=%llu multiview=%llu 失敗=%llu shader改寫 ok=%llu fail=%llu multiview可分=%d",
    v[0] / d, v[1] / d, v[8] / d, v[2] / d, v[3] / d, v[7] / d, v[6] / d, v[4] / d, v[5] / d, (unsigned long long) na, (unsigned long long) nd, (unsigned long long) nr, (unsigned long long) nbd, (unsigned long long) nb, (unsigned long long) ni, (unsigned long long) nm, (unsigned long long) nf,
    (unsigned long long) ro, (unsigned long long) rf, g_mvs.mv_ok.load() ? 1 : 0);
}

// VIPLE_MIRROR_MVS_EYEDUMP=<目錄>:<起始幀>:<幀數>：那幾幀把兩張卡上 XR swapchain 的兩層各自讀回存檔
//（f<幀>_A0／A1＝第一張卡的第 0／1 層，B0／B1＝第二張卡）。分眼時只有 A0 與 B1 是對的。同步寫檔，只給測試用。
bool mvs_dump_layer(VkQueue queue, bool on_b, uint32_t layer, const Img &im, uint64_t sc, VkImageLayout lay, const char *path) {
  const VkDeviceSize bytes = (VkDeviceSize) im.w * im.h * 4;
  if (!split_ensure_pool(on_b) || !split_ensure_buf(on_b, bytes)) return false;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkCommandBuffer cb = on_b ? g.split_cb_b : g.split_cb_a;
  VkFence fen = on_b ? g.split_fence_b : g.split_fence_a;
  VkBuffer buf = on_b ? g.split_buf_b : g.split_buf_a;
  void *ptr = on_b ? g.split_ptr_b : g.split_ptr_a;
  VkImage src = on_b ? im.b : as_h<VkImage>(sc);
  if (!src || !d.cmd_barrier || !d.cmd_i2b) return false;
  if (d.reset_fences) d.reset_fences(dev, 1, &fen);
  if (d.reset_cb) d.reset_cb(cb, 0);
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (d.begin_cb(cb, &bi) != VK_SUCCESS) return false;
  const VkImageLayout sl = lay == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : lay;
  VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b.oldLayout = sl;
  b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = src;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
  d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  VkBufferImageCopy reg {};
  reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
  reg.imageExtent = {im.w, im.h, 1};
  d.cmd_i2b(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &reg);
  std::swap(b.oldLayout, b.newLayout);
  b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  d.end_cb(cb);
  if (s1_submit_one(on_b, on_b ? s1b_queue_b(queue) : queue, cb, fen) != VK_SUCCESS) return false;
  if (d.wait_fences(dev, 1, &fen, VK_TRUE, split_wait_ns()) != VK_SUCCESS) return false;
  FILE *f = fopen(path, "wb");
  if (!f) {
    const int e = errno;
    logfmt("MVS：傾印檔開不了 %s（errno=%d %s）", path, e, strerror(e));
    return false;
  }
  const bool ok = fwrite(ptr, 1, (size_t) bytes, f) == (size_t) bytes;
  return fclose(f) == 0 && ok;
}
void mvs_eyedump(VkQueue queue, const Img &im, uint64_t sc, VkImageLayout lay) {
  if (!g_mvs.eyedump_n) return;
  const uint64_t f = g_mp.frame.load();
  if (f < g_mvs.eyedump_from || f >= g_mvs.eyedump_from + g_mvs.eyedump_n) return;
  vos::make_dir(g_mvs.eyedump_dir.c_str());
  int n = 0;
  for (int on_b = 0; on_b < 2; on_b++)
    for (uint32_t l = 0; l < 2; l++) {
      char path[600];
      snprintf(path, sizeof path, "%s/f%06llu_%c%u.raw", g_mvs.eyedump_dir.c_str(), (unsigned long long) f, on_b ? 'B' : 'A', l);
      n += mvs_dump_layer(queue, on_b != 0, l, im, sc, lay, path) ? 1 : 0;
    }
  logfmt("MVS：第 %llu 幀的 XR swapchain 兩張卡各兩層存了 %d／4 張到 %s（%ux%u）", (unsigned long long) f, n, g_mvs.eyedump_dir.c_str(), im.w, im.h);
}
