// SPDX-License-Identifier: GPL-3.0-only
// 異色瞳不對稱（docs/specs/odd_eye_asymmetric.md §2.1、§4）第一版：弱卡（第二張卡，B）那隻眼只降「周邊」的著色密度。
//
// 設定（開發用固定級數，預設關；server 的 layer 設定或環境變數，鍵名同其他 VIPLE_MIRROR_*）：
//   VIPLE_MIRROR_ASYM_VRS        = off｜2x1｜2x2｜4x4｜auto（§4.4 的 0～3 級：周邊最粗到哪一級；中央一律 1x1）
//                                  auto：依兩張卡每幀畫完那隻眼的時間自動升降級數（0＝不省、1＝2x2／清晰 0.75、
//                                  2＝4x4／0.6、3＝4x4／0.45；開場第 2 級）。純邏輯在 viple_layer_asym_level.h。
//   VIPLE_MIRROR_ASYM_VRS_CENTER = 中央 1x1 區的半徑，以「半寬／半高＝1」的橢圓座標量（預設 0.6，方形眼睛約占面積 28%）
//   VIPLE_MIRROR_ASYM_VRS_RING   = 每一圈過渡的寬度（同上座標，預設 0.15）：中央 → 2x1 → 2x2 → 4x4，做到設定的那一級為止
//   VIPLE_MIRROR_ASYM_VRS_GAZE   = 1｜0（預設 0）：清晰範圍的中心跟著視線走（§ASYM-VRS-GAZE）；沒開 VRS 時沒有作用
//   VIPLE_MIRROR_ASYM_VRS_GAZE_CENTER = 視線格的 1x1 半徑（預設 0.3，範圍 0.1～1；格點量化誤差會再加進去）
//   VIPLE_MIRROR_ASYM_VRS_GAZE_TEST   = circle：沒有頭盔時由 layer 自己產生繞圈視線（半徑 0.4、4 秒一圈）
//   - 視線開著時，每種尺寸／sample 數／整張或右半建一張 2D array 影像（1 層中央一般半徑那張＋9×9 層視線格點），
//     每層一個單層 view，一次上傳。每幀開頭只看一次視線（由 runtime 匯出的 viple_vr_gaze_ndc 換成 NDC），
//     同一幀所有繪圖層用同一層；選格有 0.6 格的遲滯。失效時先維持最後位置 300 ms，之後用第 0 層。
//
// 做法（VK_KHR_fragment_shading_rate 的「密度附件」）：
//   - 只在 B 的裝置開這個擴充（pipelineFragmentShadingRate＋attachmentFragmentShadingRate）；遊戲的裝置（A）不動。
//   - B 的所有 graphics pipeline 多帶 VkPipelineFragmentShadingRateStateCreateInfoKHR（1x1、combiner＝KEEP／REPLACE），
//     dynamic rendering 的 pipeline 另加 RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT 旗標。沒有綁密度附件的繪圖層，
//     附件的密度視為 1x1，所以結果和原本一樣。
//   - 只有「多 pass 分眼判定只送第二張卡（c->mp_side == 1）、而且有深度附件」的繪圖層，在 B 的 vkCmdBeginRendering 掛上
//     VkRenderingFragmentShadingRateAttachmentInfoKHR。陰影、共用的中間貼圖（兩張卡都畫）、旁觀鏡頭與後製都維持 1x1。
//   - 密度附件每種眼睛尺寸建一張（R8_UINT，一格＝shadingRateAttachmentTexelSize 個像素），在 B 的提交路徑上用自己的
//     command buffer 上傳一次、等它做完才標成可用；還沒好之前的繪圖層照 1x1 畫（頭幾幀）。
//   - 著色器寫深度、用到取樣遮罩、sample shading 等情況由驅動自動退回 1x1（規格 §4.5），layer 不另外處理。
//   - MSAA：每種密度能配幾個 sample 由裝置回報（vkGetPhysicalDeviceFragmentShadingRatesKHR）。驅動遇到不支援的組合會退到
//     「放得進要求大小的最大密度」，要 2x1 而 8x MSAA 只支援 1x2 時會退成 1x1、白做。所以附件依繪圖層的 sample 數各建一張，
//     每一級改填「面積不超過這一級、這個 sample 數支援的最大密度」（同面積時橫的優先）。
//     GTX 1660 Ti：1 sample 到 4x4、2／4 sample 到 2x2、8 sample 只有 1x2（Eleven Table Tennis 的眼睛是 8x MSAA）。
//
// 三種分眼都支援（2026-12-30）：
//   - 兩眼各畫一張（多 pass，例如 Eleven Table Tennis）：只送第二張卡的繪圖層。
//   - 一次畫兩眼（MVS，例如 Arizona Sunshine Remake）：第二張卡的單眼版只畫右眼那一層，附件只有一層、每一層都套用。
//   - 兩眼並排（例如 Moss II）：清晰區的中心放在右半，左半維持 1x1。
// B 一律畫右眼（A／B 對調是之後的事，§3）。

struct VrsAtt {
  std::atomic<int> st {0};  // 0 空、1 等提交路徑建、2 可用、3 建不起來
  uint32_t w = 0, h = 0;    // 眼睛繪圖目標的尺寸（st 變成非 0 之前寫好，之後不改）
  uint32_t samples = 1;     // 繪圖層的 sample 數（同上）
  vrsmap::kind_e kind = vrsmap::whole;  // 弱卡那隻眼在哪裡（同上）
  uint8_t enc[4] {};        // 0～3 級實際填的密度（依 sample 數挑過）
  uint32_t tw = 0, th = 0;  // 密度附件的格數
  uint32_t layers = 1;      // 密度附件層數（視線開＝1＋9×9；關＝1）
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;  // 第 0 層（中央＋一般半徑）
  VkImageView gviews[vrsmap::kGridCount] {};  // 視線格點的單層 view（第 1..81 層）
  // auto：每一級（1..3）× 每一個中心（0 固定中心、1..81 視線格點）的單層 view；一次建好，不中途重建
  VkImageView aviews[asymlevel::kAttachLevels][1 + vrsmap::kGridCount] {};
};

struct VrsState {
  int mode = -1;         // -1 還沒讀、0 關、1 周邊 2x1、2 周邊 2x2、3 周邊 4x4、4 auto
  float center = 0.6f;   // 中央 1x1 區的半徑
  float ring = 0.15f;    // 每一圈過渡的寬度
  bool ok = false;       // B 的裝置已開密度附件
  VkDevice dev = VK_NULL_HANDLE;  // 附件屬於哪一個 B 裝置
  uint32_t texel_w = 16, texel_h = 16;
  struct Rate {
    uint32_t w, h;
    VkSampleCountFlags samples;
  };
  std::vector<Rate> rates;  // 裝置回報的密度（含 1x1）；空＝沒查到，照要求的填、交給驅動退
  std::mutex mu;
  VrsAtt att[8];
  std::atomic<int> want {0};
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  VkFence fen = VK_NULL_HANDLE;
  std::atomic<uint64_t> n_pass {0}, n_wait {0};
  uint64_t s_pass = 0, s_wait = 0;
  // §ASYM-VRS-GAZE：視線選項（vrs_enable_b 讀一次，之後唯讀）
  bool gaze = false;
  float gaze_center = 0.3f;
  int gaze_test = 0;  // 0 不用、1 circle（開發測試）
  bool gaze_logged = false;  // 已印過張數與記憶體那行（g_vrs.mu 保護）
  // VIPLE_MIRROR_ASYM_VRS=auto（vrs_enable_b 決定一次，之後唯讀）
  bool auto_mode = false;
  // 每張卡每一幀的完成時刻：tick 當索引的小環。開始時刻由錄製執行緒寫，done[] 由擷取背景執行緒寫（s1b_cap_worker
  // 拿著 g.mu 呼叫 s1b_cap_finish → vrs_asym_note_done）；兩邊都拿著 g.mu，所以 g_vrs 的欄位不用另外的鎖。
  struct AsymSlot {
    uint64_t tick = 0;
    uint64_t start_ns = 0;
    uint64_t done[2] {};  // [0] 強卡（第一張，eye 0）、[1] 弱卡（第二張，eye 1）
  };
  static constexpr uint32_t kAsymSlots = 512;
  static constexpr uint64_t kAsymWaitTicks = 16;  // 某一幀缺一張卡的完成時刻，最多等這麼多幀就跳過（g.mu 保護）
  AsymSlot asym_slots[kAsymSlots] {};  // g.mu 保護（錄製執行緒與擷取完成執行緒都拿著）
  uint64_t asym_proc_tick = 0;         // 下一個還沒處理的 tick（frame_mu，錄製執行緒）
  asymlevel::Engine asym_engine;       // 只有錄製執行緒在幀開頭用（frame_mu）
  int frame_level = asymlevel::kInitialLevel;  // 這一幀所有繪圖層共用的級數（frame_mu；BeginCB 寫在 Cb 上）
  int64_t panel_ns = 0;                // 面板週期（frame_mu）
  bool panel_from_runtime = false;     // 已經從 runtime 的 LayerInfo 拿到更新率（frame_mu）
  int64_t panel_retry_ns = 0;          // 還沒拿到時下一次重試時刻（frame_mu）
  uint64_t level_dwell_ns[asymlevel::kLevelCount] {};  // 各級停留時間（frame_mu；vrs_stats 更新）
  int64_t level_since_ns = 0;          // 目前這一級從什麼時候開始算（frame_mu）
  // 每幀的視線狀態與統計：frame_mu 保護（BeginCB 在 g.mu 裡取一次；vrs_stats 印 log 時讀）
  std::mutex frame_mu;
  uint64_t frame_tick = ~0ull;
  uint32_t frame_layer = 0;  // 0＝中央一般半徑；1..81＝視線格點
  vrsmap::gaze_state_t gaze_state;
  using GazeFn = uint32_t (*)(float *, float *, int64_t *);
  GazeFn gaze_fn = nullptr;  // runtime 匯出的 viple_vr_gaze_ndc（找到才留著；找不到定期再試）
  bool gaze_fn_tried = false;
  int64_t gaze_fn_retry_ns = 0;
  int64_t gaze_log_ns = 0;
  uint64_t gaze_win_frames = 0, gaze_win_valid = 0, gaze_win_switches = 0, gaze_win_fallbacks = 0;
};
VrsState g_vrs;

const char *vrs_name(int m) { return m == 1 ? "2x1" : m == 2 ? "2x2" : m == 3 ? "4x4" : m == 4 ? "auto" : "off"; }

// 弱卡的多重取樣上限（開發用，預設關）：VIPLE_MIRROR_ASYM_MSAA = off｜4｜2
//   - GTX 1660 Ti 在 8 倍時貴得不成比例（2026-12-30 逐層計時：Arizona 兩個 8 倍的場景層占一張的 75%，是強卡的 6 倍）。
//   - 只改第二張卡：超過上限的影像、pipeline 與動態倍數全部壓到上限，彼此一致；resolve 與後面的繪圖不用改。
//   - 著色器自己讀第 N 個取樣點、而 N 超過上限時會讀到 0：第二張卡的著色器改成編號繞回有效範圍（viple_layer_spirv_ms.h）。
//   - 原生 Vulkan（傳統 render pass 另外宣告倍數）不支援，維持原倍數。
std::atomic<uint32_t> g_asym_ms {0};
uint32_t asym_ms_cap() { return g_asym_ms.load(std::memory_order_relaxed); }
VkSampleCountFlagBits asym_ms(VkSampleCountFlagBits n) { return (VkSampleCountFlagBits) vrsmap::cap_samples((uint32_t) n, asym_ms_cap()); }
void asym_ms_init() {
  const char *e = vcfg("VIPLE_MIRROR_ASYM_MSAA");
  const uint32_t cap = vrsmap::parse_cap(e);
  const bool on = cap && !g.nvk;
  g_asym_ms.store(on ? cap : 0, std::memory_order_relaxed);
  if (cap) logfmt("[VIPLE-VR-DUAL] asym-msaa: second GPU %s (at most %u samples)", on ? "limited" : "not limited, native Vulkan engine", cap);
  else if (e && e[0] && std::strcmp(e, "off") != 0 && std::strcmp(e, "0") != 0) logfmt("[VIPLE-VR-DUAL] asym-msaa: unknown VIPLE_MIRROR_ASYM_MSAA=%s (off|4|2), staying off", e);
}

// 會丟棄像素的 fragment shader module（第二張卡的 handle）。鎖在 g.mu 之內
std::unordered_set<uint64_t> g_asym_disc;
std::mutex g_asym_disc_mu;

VkResult asym_module(const VkShaderModuleCreateInfo *ci, VkShaderModule *out) {
  std::vector<uint32_t> fixed;
  VkShaderModuleCreateInfo c2 = *ci;
  if (asym_ms_cap() && vrsspv::ms_wrap(ci->pCode, ci->codeSize / 4, asym_ms_cap(), fixed)) c2.pCode = fixed.data(), c2.codeSize = fixed.size() * 4;
  const VkResult r = g.B.create_shader(g.dev_b, &c2, nullptr, out);
  if (r == VK_SUCCESS && vrs_ok()) {
    const bool disc = vrsspv::discards(ci->pCode, ci->codeSize / 4);
    std::lock_guard lk(g_asym_disc_mu);
    if (disc) g_asym_disc.insert(K(*out));
    else g_asym_disc.erase(K(*out));
  }
  return r;
}
void asym_module_gone(uint64_t b) {
  if (!vrs_ok()) return;
  std::lock_guard lk(g_asym_disc_mu);
  g_asym_disc.erase(b);
}

// 階段直接帶 SPIR-V（DXVK 的 pipeline library 都這樣）：要改寫就換成自己的一份。module 的那種在 asym_module 處理過了
void asym_stage(VkPipelineShaderStageCreateInfo &s, std::vector<std::unique_ptr<AsymStage>> &store) {
  if (!asym_ms_cap() || s.module || !s.pNext) return;
  auto *head = (const VkBaseInStructure *) s.pNext;
  for (auto *n = head; n; n = n->pNext) {
    if (n->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
    auto *m = (const VkShaderModuleCreateInfo *) n;
    auto a = std::make_unique<AsymStage>();
    if (!vrsspv::ms_wrap(m->pCode, m->codeSize / 4, asym_ms_cap(), a->code)) return;
    if (n != head) {  // 前面還有別的節點：不重接，照原樣（會讀到超出的取樣點）
      static std::atomic<int> logs {0};
      if (logs++ < 4) logfmt("[VIPLE-VR-DUAL] asym-msaa: a shader that reads samples by number was not adjusted (extension chain starts with %d)", (int) head->sType);
      return;
    }
    a->ci = *m;
    a->ci.pCode = a->code.data();
    a->ci.codeSize = a->code.size() * 4;
    s.pNext = &a->ci;
    store.push_back(std::move(a));
    static std::atomic<int> fixed {0};
    if (const int k = ++fixed; k == 1 || k == 10 || k == 100) logfmt("[VIPLE-VR-DUAL] asym-msaa: %d shaders that read samples by number adjusted for the second GPU", k);
    return;
  }
}

// 這條 pipeline 的 fragment shader 會不會丟棄像素
bool asym_discards(const VkGraphicsPipelineCreateInfo &bi) {
  for (uint32_t i = 0; bi.pStages && i < bi.stageCount; i++) {
    const auto &s = bi.pStages[i];
    if (s.stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
    if (s.module) {
      std::lock_guard lk(g_asym_disc_mu);
      return g_asym_disc.count(K(s.module)) != 0;
    }
    for (auto *n = (const VkBaseInStructure *) s.pNext; n; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) return vrsspv::discards(((const VkShaderModuleCreateInfo *) n)->pCode, ((const VkShaderModuleCreateInfo *) n)->codeSize / 4);
  }
  return false;
}

int vrs_mode() {
  if (g_vrs.mode >= 0) return g_vrs.mode;
  const char *e = vcfg("VIPLE_MIRROR_ASYM_VRS");
  int m = 0;
  if (e && e[0]) {
    if (std::strcmp(e, "2x1") == 0) m = 1;
    else if (std::strcmp(e, "2x2") == 0) m = 2;
    else if (std::strcmp(e, "4x4") == 0) m = 3;
    else if (std::strcmp(e, "auto") == 0) m = 4;
    else if (std::strcmp(e, "off") != 0 && std::strcmp(e, "0") != 0) logfmt("[VIPLE-VR-DUAL] asym-vrs: unknown VIPLE_MIRROR_ASYM_VRS=%s (off|2x1|2x2|4x4|auto), staying off", e);
  }
  if (m) {
    if (const char *c = vcfg("VIPLE_MIRROR_ASYM_VRS_CENTER"); c && c[0]) {
      const float v = std::strtof(c, nullptr);
      if (v >= 0.05f && v <= 2.f) g_vrs.center = v;
    }
    if (const char *r = vcfg("VIPLE_MIRROR_ASYM_VRS_RING"); r && r[0]) {
      const float v = std::strtof(r, nullptr);
      if (v >= 0.f && v <= 1.f) g_vrs.ring = v;
    }
  }
  g_vrs.auto_mode = (m == 4);
  g_vrs.mode = m;
  return m;
}

bool vrs_ok() { return g_vrs.ok; }

// 面板週期：runtime 的 LayerInfo.hz_milli 是這一場實際用的更新率（同 eye_state 的行程內查詢點）
int64_t asym_panel_from_runtime() {
  viple_vr_ipc::LayerInfoFn info = nullptr;
  if (viple_vr_ipc::find_runtime_entry(&info, nullptr) && info) {
    const viple_vr_ipc::LayerInfo *li = info();
    if (li && li->struct_size >= offsetof(viple_vr_ipc::LayerInfo, hz_milli) + sizeof(li->hz_milli) && li->hz_milli >= 1000u && li->hz_milli <= 240000u)
      return (int64_t) (1000000000000ull / li->hz_milli);
  }
  return 0;
}

// 自動省工級數：vrs_enable_b 建好第二張卡的裝置時初始化一次（g_vrs.mode 已確定）。開場第 2 級。
void vrs_asym_start() {
  const int64_t now = (int64_t) now_ns();
  int64_t panel = asym_panel_from_runtime();
  const bool from_rt = panel > 0;
  if (!panel) panel = 11111111;  // 90 Hz 備援，之後每 200 ms 再問 runtime
  const int64_t target = asymlevel::target_ns_from_panel(panel);
  std::lock_guard lk(g_vrs.frame_mu);
  g_vrs.panel_ns = panel;
  g_vrs.panel_from_runtime = from_rt;
  g_vrs.panel_retry_ns = from_rt ? 0 : now + 200000000ll;
  g_vrs.asym_engine.reset(asymlevel::kInitialLevel);
  g_vrs.asym_engine.set_target(target, panel);
  g_vrs.frame_level = asymlevel::kInitialLevel;
  g_vrs.asym_proc_tick = 0;
  for (auto &s : g_vrs.asym_slots) s = {};
  for (auto &d : g_vrs.level_dwell_ns) d = 0;
  g_vrs.level_since_ns = now;
  logfmt("[VIPLE-VR-DUAL] asym-vrs auto: starts at level %d, target %.2f ms (%s %.0f Hz)", asymlevel::kInitialLevel, (double) target / 1e6,
    from_rt ? "runtime" : "fallback", 1e9 / (double) panel);
}

// 擷取背景執行緒在某一張卡的 fence 完成時呼叫（s1b_cap_worker 拿著 g.mu；不是每筆 draw）
void vrs_asym_note_done(uint64_t tick, int eye, uint64_t t) {
  if (!g_vrs.auto_mode || !tick || !t || (eye != 0 && eye != 1)) return;
  VrsState::AsymSlot &s = g_vrs.asym_slots[tick % VrsState::kAsymSlots];
  if (s.tick == tick) s.done[eye] = t;
}

void vrs_asym_log_change(const asymlevel::Change &ch) {
  logfmt("[VIPLE-DUAL-ASYM] level %d -> %d weak=%.2fms strong=%.2fms target=%.2fms why=%s", ch.from, ch.to, ch.weak_ms, ch.strong_ms, ch.target_ms, ch.why);
}

// 每幀開頭（錄製執行緒、拿著 g.mu 和 frame_mu）：把已完成的幀交給純邏輯，選這一幀的級數
void vrs_asym_new_frame(uint64_t tick, uint64_t now) {
  if (!g_vrs.panel_from_runtime && (int64_t) now >= g_vrs.panel_retry_ns) {
    const int64_t panel = asym_panel_from_runtime();
    if (panel > 0) {
      g_vrs.panel_ns = panel;
      g_vrs.panel_from_runtime = true;
      g_vrs.asym_engine.set_target(asymlevel::target_ns_from_panel(panel), panel);
      logfmt("[VIPLE-VR-DUAL] asym-vrs auto: panel period %.2f ms from runtime, target %.2f ms", (double) panel / 1e6,
        (double) asymlevel::target_ns_from_panel(panel) / 1e6);
    } else {
      g_vrs.panel_retry_ns = (int64_t) now + 200000000ll;
    }
  }
  // 各級停留時間
  if (g_vrs.level_since_ns != 0 && (int64_t) now >= g_vrs.level_since_ns) {
    if (g_vrs.frame_level >= 0 && g_vrs.frame_level < asymlevel::kLevelCount) g_vrs.level_dwell_ns[g_vrs.frame_level] += now - (uint64_t) g_vrs.level_since_ns;
    g_vrs.level_since_ns = (int64_t) now;
  } else if (g_vrs.level_since_ns == 0) {
    g_vrs.level_since_ns = (int64_t) now;
  }
  if (tick == 0) {
    g_vrs.frame_level = g_vrs.asym_engine.level();
    return;
  }
  // 依 tick 順序處理比這一幀早、兩張卡都完成的幀；缺一張的等最多 kAsymWaitTicks 幀就跳過，不擋後面的
  uint64_t k = g_vrs.asym_proc_tick;
  if (k == 0) k = tick > VrsState::kAsymSlots ? tick - VrsState::kAsymSlots + 1 : 1;
  while (k < tick) {
    VrsState::AsymSlot &s = g_vrs.asym_slots[k % VrsState::kAsymSlots];
    if (s.tick != k) {
      ++k;  // 這一幀沒有 command buffer／被丟掉；或 tick 跳號
      continue;
    }
    if (!s.start_ns || !s.done[0] || !s.done[1]) {
      if (tick - k > VrsState::kAsymWaitTicks) {
        ++k;
        continue;
      }
      break;  // 還在等這幀的完成時刻，保留順序
    }
    const asymlevel::Change ch = g_vrs.asym_engine.observe((int64_t) k, (int64_t) s.start_ns, (int64_t) s.done[0], (int64_t) s.done[1]);
    s.tick = 0;
    s.start_ns = 0;
    s.done[0] = s.done[1] = 0;
    if (ch.changed) vrs_asym_log_change(ch);
    ++k;
  }
  g_vrs.asym_proc_tick = k;
  VrsState::AsymSlot &ns = g_vrs.asym_slots[tick % VrsState::kAsymSlots];
  ns.done[0] = ns.done[1] = 0;
  ns.start_ns = now;
  ns.tick = tick;
  g_vrs.frame_level = g_vrs.asym_engine.level();
}

// ensure_b：建第二張卡的裝置之前。不支援或條件不成立就不開（記 log），其他行為不變
void vrs_enable_b(VkDeviceCreateInfo &ci, VkPhysicalDeviceFragmentShadingRateFeaturesKHR &f) {
  g_vrs.ok = false;
  const int m = vrs_mode();
  if (!m) return;
  auto no = [&](const char *why) { logfmt("[VIPLE-VR-DUAL] asym-vrs %s not enabled: %s", vrs_name(m), why); };
  if (mp_mode() != 1) return no("only the multi-pass eye split (VIPLE_MIRROR_MP=1) is supported");
  for (auto &s : g.exts)
    if (s == "VK_KHR_fragment_shading_rate" || s == "VK_NV_shading_rate_image" || s == "VK_EXT_fragment_density_map")
      return no("the application already enables a shading-rate or density-map extension");
  for (auto &n : g.feat_nodes) {
    const VkStructureType st = ((const VkBaseOutStructure *) n.data())->sType;
    if (st == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR || st == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_FEATURES_NV ||
        st == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT)
      return no("the application's feature chain already carries shading-rate features");
  }
  if (!g.next_gipa || !g.instance || !g.phys_b) return no("no second GPU");
  auto en = (PFN_vkEnumerateDeviceExtensionProperties) g.next_gipa(g.instance, "vkEnumerateDeviceExtensionProperties");
  auto f2 = (PFN_vkGetPhysicalDeviceFeatures2) g.next_gipa(g.instance, "vkGetPhysicalDeviceFeatures2");
  if (!f2) f2 = (PFN_vkGetPhysicalDeviceFeatures2) g.next_gipa(g.instance, "vkGetPhysicalDeviceFeatures2KHR");
  auto p2 = (PFN_vkGetPhysicalDeviceProperties2) g.next_gipa(g.instance, "vkGetPhysicalDeviceProperties2");
  if (!p2) p2 = (PFN_vkGetPhysicalDeviceProperties2) g.next_gipa(g.instance, "vkGetPhysicalDeviceProperties2KHR");
  auto fp = (PFN_vkGetPhysicalDeviceFormatProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceFormatProperties");
  auto rates = (PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR) g.next_gipa(g.instance, "vkGetPhysicalDeviceFragmentShadingRatesKHR");
  if (!en || !f2 || !p2 || !fp) return no("missing instance entry points");
  uint32_t n = 0;
  bool sup = false;
  if (en(g.phys_b, nullptr, &n, nullptr) == VK_SUCCESS && n) {
    std::vector<VkExtensionProperties> props(n);
    if (en(g.phys_b, nullptr, &n, props.data()) >= VK_SUCCESS)
      for (uint32_t i = 0; i < n; i++) sup = sup || std::strcmp(props[i].extensionName, "VK_KHR_fragment_shading_rate") == 0;
  }
  if (!sup) return no("the second GPU has no VK_KHR_fragment_shading_rate");
  VkPhysicalDeviceFragmentShadingRateFeaturesKHR qf {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
  VkPhysicalDeviceFeatures2 qf2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  qf2.pNext = &qf;
  f2(g.phys_b, &qf2);
  if (!qf.pipelineFragmentShadingRate || !qf.attachmentFragmentShadingRate) return no("the second GPU has no pipeline/attachment fragment shading rate");
  VkPhysicalDeviceFragmentShadingRatePropertiesKHR qp {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 qp2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  qp2.pNext = &qp;
  p2(g.phys_b, &qp2);
  VkFormatProperties fmt {};
  fp(g.phys_b, VK_FORMAT_R8_UINT, &fmt);
  if (!(fmt.optimalTilingFeatures & VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR)) return no("R8_UINT cannot be a shading-rate attachment on the second GPU");
  // 一格用最小的格子（格子小，圈的邊界比較貼近圓）；寬高都是 2 的次方（規格保證）
  g_vrs.texel_w = std::max<uint32_t>(1, qp.minFragmentShadingRateAttachmentTexelSize.width);
  g_vrs.texel_h = std::max<uint32_t>(1, qp.minFragmentShadingRateAttachmentTexelSize.height);
  std::string rl;
  g_vrs.rates.clear();
  if (rates) {
    uint32_t nr = 0;
    if (rates(g.phys_b, &nr, nullptr) == VK_SUCCESS && nr) {
      std::vector<VkPhysicalDeviceFragmentShadingRateKHR> rv(nr, {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_KHR});
      if (rates(g.phys_b, &nr, rv.data()) >= VK_SUCCESS)
        for (uint32_t i = 0; i < nr; i++) {
          char b[48];
          snprintf(b, sizeof b, " %ux%u:0x%x", rv[i].fragmentSize.width, rv[i].fragmentSize.height, (unsigned) rv[i].sampleCounts);
          rl += b;
          g_vrs.rates.push_back({rv[i].fragmentSize.width, rv[i].fragmentSize.height, rv[i].sampleCounts});
        }
    }
  }
  // §ASYM-VRS-GAZE：視線選項只在 VRS 開著時讀；預設關，設定錯了照預設
  {
    const char *ge = vcfg("VIPLE_MIRROR_ASYM_VRS_GAZE");
    bool gz = false;
    if (ge && ge[0]) {
      if (std::strcmp(ge, "1") == 0) gz = true;
      else if (std::strcmp(ge, "off") != 0 && std::strcmp(ge, "0") != 0)
        logfmt("[VIPLE-VR-DUAL] asym-vrs gaze: unknown VIPLE_MIRROR_ASYM_VRS_GAZE=%s (0|1), staying off", ge);
    }
    g_vrs.gaze = gz;
    g_vrs.gaze_center = 0.3f;
    g_vrs.gaze_test = 0;
    if (gz) {
      if (const char *c = vcfg("VIPLE_MIRROR_ASYM_VRS_GAZE_CENTER"); c && c[0]) {
        const float v = std::strtof(c, nullptr);
        if (v >= 0.1f && v <= 1.0f) g_vrs.gaze_center = v;
      }
      if (const char *t = vcfg("VIPLE_MIRROR_ASYM_VRS_GAZE_TEST"); t && t[0]) {
        if (std::strcmp(t, "circle") == 0) g_vrs.gaze_test = 1;
        else if (std::strcmp(t, "off") != 0 && std::strcmp(t, "0") != 0)
          logfmt("[VIPLE-VR-DUAL] asym-vrs gaze: unknown VIPLE_MIRROR_ASYM_VRS_GAZE_TEST=%s (circle|off)", t);
      }
    }
    std::lock_guard lk(g_vrs.frame_mu);
    g_vrs.frame_tick = ~0ull;
    g_vrs.frame_layer = 0;
    g_vrs.gaze_state = vrsmap::gaze_state_t {};
    g_vrs.gaze_fn = nullptr;
    g_vrs.gaze_fn_tried = false;
    g_vrs.gaze_fn_retry_ns = 0;
    g_vrs.gaze_log_ns = 0;
    g_vrs.gaze_win_frames = g_vrs.gaze_win_valid = g_vrs.gaze_win_switches = g_vrs.gaze_win_fallbacks = 0;
    g_vrs.gaze_logged = false;
  }
  if (g_vrs.auto_mode) vrs_asym_start();
  g.exts.emplace_back("VK_KHR_fragment_shading_rate");
  g.ext_ptrs.clear();
  g.ext_ptrs.reserve(g.exts.size());
  for (auto &s : g.exts) g.ext_ptrs.push_back(s.c_str());
  ci.enabledExtensionCount = (uint32_t) g.ext_ptrs.size();
  ci.ppEnabledExtensionNames = g.ext_ptrs.data();
  f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
  f.pipelineFragmentShadingRate = VK_TRUE;
  f.attachmentFragmentShadingRate = VK_TRUE;
  f.pNext = (void *) ci.pNext;
  ci.pNext = &f;
  g_vrs.ok = true;
  logfmt("[VIPLE-VR-DUAL] asym-vrs %s enabled on the second GPU: centre radius %.2f, ring %.2f, attachment texel %ux%u (max %ux%u), max fragment %ux%u, "
         "nonTrivialCombiner=%d, rates(size:samples)%s",
    vrs_name(m), g_vrs.center, g_vrs.ring, g_vrs.texel_w, g_vrs.texel_h, qp.maxFragmentShadingRateAttachmentTexelSize.width, qp.maxFragmentShadingRateAttachmentTexelSize.height,
    qp.maxFragmentSize.width, qp.maxFragmentSize.height, (int) qp.fragmentShadingRateNonTrivialCombinerOps, rl.c_str());
}

// CreateGP：B 的 pipeline 改成「pipeline 密度 1x1、附件的密度取代」。store 是 filter_pipe_pnext 留下的鏈（內層 vector 的位址不會動）
void vrs_pipe(VkGraphicsPipelineCreateInfo &bi, std::vector<std::vector<uint8_t>> &store) {
  if (!g_vrs.ok) return;
  if (bi.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) return;
  bool f2 = false;
  for (auto &nd : store) {
    auto *b = (VkBaseOutStructure *) nd.data();
    if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR) return;
    if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
      auto *x = (VkPipelineCreateFlags2CreateInfo *) b;
      if (x->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) return;
      if (!bi.renderPass) x->flags |= VK_PIPELINE_CREATE_2_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
      f2 = true;  // 有 flags2 時 bi.flags 不算數
    }
  }
  if (bi.pDynamicState)
    for (uint32_t i = 0; i < bi.pDynamicState->dynamicStateCount; i++)
      if (bi.pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR) return;
  if (!f2 && !bi.renderPass) bi.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
  store.emplace_back(sizeof(VkPipelineFragmentShadingRateStateCreateInfoKHR));
  auto *s = (VkPipelineFragmentShadingRateStateCreateInfoKHR *) store.back().data();
  *s = {VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
  s->fragmentSize = {1, 1};
  s->combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
  // 會丟棄像素的不理會附件、維持 1x1：粗著色時一次丟一整塊，Moss II 的葉子與角色會變半透明
  s->combinerOps[1] = asym_discards(bi) ? VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR : VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
  if (store.size() >= 2) ((VkBaseOutStructure *) store[store.size() - 2].data())->pNext = (VkBaseOutStructure *) s;
  bi.pNext = store[0].data();
}

// 密度編碼＝(log2 寬 << 2) | log2 高
uint8_t vrs_enc(uint32_t w, uint32_t h) {
  auto lg = [](uint32_t v) { return v >= 4 ? 2u : v >= 2 ? 1u : 0u; };
  return (uint8_t) ((lg(w) << 2) | lg(h));
}

// 第 lv 級（0 1x1、1 2x1、2 2x2、3 4x4）在這個 sample 數下實際能用的密度：面積不超過這一級的最大者，同面積時橫的（寬≥高）優先
uint8_t vrs_pick(int lv, uint32_t samples, char *name, size_t nn) {
  static const uint32_t want[4][2] = {{1, 1}, {2, 1}, {2, 2}, {4, 4}};
  uint32_t bw = 1, bh = 1;
  if (g_vrs.rates.empty()) bw = want[lv][0], bh = want[lv][1];
  else
    for (auto &r : g_vrs.rates) {
      if (!(r.samples & samples) || r.w * r.h > want[lv][0] * want[lv][1]) continue;
      if (r.w * r.h > bw * bh || (r.w * r.h == bw * bh && r.w > bw)) bw = r.w, bh = r.h;
    }
  if (name) snprintf(name, nn, "%ux%u", bw, bh);
  return vrs_enc(bw, bh);
}

// 一格在第幾級：中央 1x1，往外一圈一圈變粗，做到設定的級數為止
int vrs_level(float r) {
  return vrsmap::level_for(r, g_vrs.center, g_vrs.ring, g_vrs.mode);
}

// 視線格點那張的 1x1 半徑已加寬（半格的對角）
int vrs_level_gaze(float r, float clear_radius) {
  return vrsmap::level_for(r, clear_radius, g_vrs.ring, g_vrs.mode);
}

// 每幀開頭（BeginCB 在 g.mu 之內、tick 換了才進來這裡）：取一次視線並選這一幀的附件層。
// 同一幀後續的 BeginCB 沿用 frame_layer，cell 存在各自的 Cb 裡，vrs_attach 只讀 c->vrs_layer（不拿鎖、不查設定、不找匯出）。
void vrs_frame_begin(Cb *c) {
  c->vrs_layer = 0;
  c->vrs_level = 0;
  if (!g_vrs.ok || (!g_vrs.gaze && !g_vrs.auto_mode)) return;
  std::lock_guard lk(g_vrs.frame_mu);
  if (c->tick == g_vrs.frame_tick) {
    c->vrs_layer = g_vrs.frame_layer;
    if (g_vrs.auto_mode) c->vrs_level = (uint8_t) g_vrs.frame_level;
    return;
  }
  g_vrs.frame_tick = c->tick;
  const uint64_t now = now_ns();
  if (g_vrs.auto_mode) vrs_asym_new_frame(c->tick, now);
  if (!g_vrs.gaze) {
    g_vrs.frame_layer = 0;
  } else {
    if (!g_vrs.gaze_log_ns) g_vrs.gaze_log_ns = (int64_t) now;
    bool raw_valid = false;
    float nx = 0.0f, ny = 0.0f;
    int64_t arrival = 0;
    if (g_vrs.gaze_test == 1) {
      // 開發測試：半徑 0.4、4 秒一圈的合成視線（不看頭盔，也不經 runtime）
      const double period_ns = 4000000000.0;
      const double ang = (double) (now % 4000000000ull) * (6.28318530717958647692 / period_ns);
      nx = (float) (0.4 * std::cos(ang));
      ny = (float) (0.4 * std::sin(ang));
      arrival = (int64_t) now;
      raw_valid = true;
    } else {
      if (!g_vrs.gaze_fn && (!g_vrs.gaze_fn_tried || (int64_t) now >= g_vrs.gaze_fn_retry_ns)) {
        g_vrs.gaze_fn = (VrsState::GazeFn) viple_vr_ipc::find_runtime_export("viple_vr_gaze_ndc");
        g_vrs.gaze_fn_tried = true;
        g_vrs.gaze_fn_retry_ns = (int64_t) now + 2000000000ll;
      }
      if (g_vrs.gaze_fn) raw_valid = g_vrs.gaze_fn(&nx, &ny, &arrival) != 0;
    }
    const auto step = vrsmap::gaze_step(g_vrs.gaze_state, raw_valid, nx, ny, arrival, (int64_t) now);
    g_vrs.frame_layer = (uint32_t) step.layer;
    ++g_vrs.gaze_win_frames;
    if (step.valid) ++g_vrs.gaze_win_valid;
    if (step.switched) ++g_vrs.gaze_win_switches;
    if (step.fell_back) ++g_vrs.gaze_win_fallbacks;
  }
  c->vrs_layer = g_vrs.frame_layer;
  if (g_vrs.auto_mode) c->vrs_level = (uint8_t) g_vrs.frame_level;
}

void vrs_request(uint32_t w, uint32_t h, uint32_t samples, vrsmap::kind_e kind) {
  std::lock_guard lk(g_vrs.mu);
  for (auto &a : g_vrs.att) {
    const int st = a.st.load(std::memory_order_acquire);
    if (st && a.w == w && a.h == h && a.samples == samples && a.kind == kind) return;
  }
  for (auto &a : g_vrs.att)
    if (a.st.load(std::memory_order_acquire) == 0) {
      a.w = w, a.h = h, a.samples = samples, a.kind = kind;
      a.layers = 0;
      a.view = VK_NULL_HANDLE;
      for (auto &v : a.gviews) v = VK_NULL_HANDLE;
      for (auto &row : a.aviews)
        for (auto &v : row) v = VK_NULL_HANDLE;
      a.st.store(1, std::memory_order_release);
      g_vrs.want.fetch_add(1, std::memory_order_relaxed);
      logfmt("[VIPLE-VR-DUAL] asym-vrs: weak-eye pass target %ux%u with %u samples (%s), building its shading-rate attachment on the next GPU B submit", w, h, samples, kind == vrsmap::right_half ? "right half" : "whole");
      return;
    }
}

// CmdBeginRendering（B 那一份）：符合條件就掛上密度附件。A 那一份不動
void vrs_attach(Cb *c, const VkRenderingInfo *info, VkRenderingInfo &bi, VkRenderingFragmentShadingRateAttachmentInfoKHR &fsr) {
  if (!c || !info) return;
  // 弱卡只畫自己那隻眼的三種情形（見檔頭）；其他（陰影、兩張卡都畫的中間貼圖）維持 1x1
  const bool mvs = c->mvs_split;
  const bool sbs = !mvs && c->mp_side == 2 && c->mp_tag == 0 && c->rp_eye && g_mp.mode == 1 && g_mp.sbs.load(std::memory_order_relaxed);
  if (c->mp_side != 1 && !mvs && !sbs) return;
  const vrsmap::kind_e kind = sbs ? vrsmap::right_half : vrsmap::whole;
  if (!info->pDepthAttachment || !info->pDepthAttachment->imageView) return;  // 沒有深度附件＝全畫面後製，維持 1x1（§4.3）
  if (bi.pNext || (!mvs && (bi.viewMask || bi.layerCount > 1))) return;
  if (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT)) return;  // 分段的繪圖層兩段的附件要一樣：一律不掛
  if (g_vrs.dev != g.dev_b && g_vrs.dev) return;
  const uint32_t w = c->render_w, h = c->render_h;
  if (w < 64 || h < 64) return;
  uint32_t samples = 0;  // 繪圖層的 sample 數：看深度附件那張影像（呼叫端拿著錄製鎖，表可以讀）
  if (auto vt = g.views.find(K(info->pDepthAttachment->imageView)); vt != g.views.end())
    if (auto im = g.images.find(K(vt->second.image)); im != g.images.end()) samples = vrsmap::cap_samples(im->second.samples, asym_ms_cap());
  if (!samples) return;
  for (auto &a : g_vrs.att) {
    const int st = a.st.load(std::memory_order_acquire);
    if (!st || a.w != w || a.h != h || a.samples != samples || a.kind != kind) continue;
    if (st != 2) {
      if (st == 1) g_vrs.n_wait.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    const uint64_t x1 = (uint64_t) std::max<int32_t>(0, bi.renderArea.offset.x) + bi.renderArea.extent.width;
    const uint64_t y1 = (uint64_t) std::max<int32_t>(0, bi.renderArea.offset.y) + bi.renderArea.extent.height;
    if (x1 > (uint64_t) a.tw * g_vrs.texel_w || y1 > (uint64_t) a.th * g_vrs.texel_h) return;
    const uint32_t sel = (g_vrs.gaze && c->vrs_layer > 0 && c->vrs_layer <= (uint32_t) vrsmap::kGridCount) ? c->vrs_layer : 0u;
    VkImageView picked = VK_NULL_HANDLE;
    if (g_vrs.auto_mode) {
      const int lv = (int) c->vrs_level;
      if (lv <= 0 || lv >= asymlevel::kLevelCount) return;  // 第 0 級不省：不掛附件（維持 1x1）
      picked = a.aviews[lv - 1][sel];
    } else {
      picked = sel ? a.gviews[sel - 1] : a.view;
    }
    if (!picked) return;
    fsr = {VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR};
    fsr.imageView = picked;  // 陣列影像用單層 view（規格要求）
    fsr.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
    fsr.shadingRateAttachmentTexelSize = {g_vrs.texel_w, g_vrs.texel_h};
    bi.pNext = &fsr;
    g_vrs.n_pass.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  g_vrs.n_wait.fetch_add(1, std::memory_order_relaxed);
  vrs_request(w, h, samples, kind);
}

// 建一張密度附件並上傳（拿著 g_vrs.mu；在 B 的提交路徑上，queue 由呼叫端同步）。d 是真正的驅動函式（不經錄製佇列）
bool vrs_build(Disp &d, VkDevice dev, VkQueue qb, uint32_t famb, VrsAtt &a) {
  if (!d.create_image || !d.img_req || !d.alloc_mem || !d.bind_img || !d.create_view || !d.create_buffer || !d.buf_req || !d.bind_buf || !d.map_mem ||
      !d.create_cpool || !d.alloc_cb || !d.begin_cb || !d.end_cb || !d.cmd_barrier || !d.cmd_b2i || !d.queue_submit || !d.create_fence || !d.wait_fences || !d.reset_fences)
    return false;
  const bool gz = g_vrs.gaze;
  const bool auto_lv = g_vrs.auto_mode;
  const uint32_t center_n = gz ? (1u + (uint32_t) vrsmap::kGridCount) : 1u;
  const uint32_t layer_n = auto_lv ? center_n * (uint32_t) asymlevel::kAttachLevels : center_n;
  a.layers = layer_n;
  a.tw = (a.w + g_vrs.texel_w - 1) / g_vrs.texel_w;
  a.th = (a.h + g_vrs.texel_h - 1) / g_vrs.texel_h;
  VkImageCreateInfo ic {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ic.imageType = VK_IMAGE_TYPE_2D;
  ic.format = VK_FORMAT_R8_UINT;
  ic.extent = {a.tw, a.th, 1};
  ic.mipLevels = 1;
  ic.arrayLayers = layer_n;
  ic.samples = VK_SAMPLE_COUNT_1_BIT;
  ic.tiling = VK_IMAGE_TILING_OPTIMAL;
  ic.usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (d.create_image(dev, &ic, nullptr, &a.img) != VK_SUCCESS) return false;
  VkMemoryRequirements req {};
  d.img_req(dev, a.img, &req);
  const VkDeviceSize mem_bytes = req.size;
  uint32_t ty = pick_type(g.mem_b, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (ty == UINT32_MAX) return false;
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  if (d.alloc_mem(dev, &ai, nullptr, &a.mem) != VK_SUCCESS || d.bind_img(dev, a.img, a.mem, 0) != VK_SUCCESS) return false;
  auto make_view = [&](uint32_t layer, VkImageView &out) -> bool {
    VkImageViewCreateInfo vc {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vc.image = a.img;
    vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vc.format = VK_FORMAT_R8_UINT;
    vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
    return d.create_view(dev, &vc, nullptr, &out) == VK_SUCCESS;
  };
  if (!auto_lv) {
    if (!make_view(0, a.view)) return false;
    if (gz)
      for (uint32_t l = 1; l < layer_n; l++)
        if (!make_view(l, a.gviews[l - 1])) return false;
  } else {
    for (uint32_t li = 0; li < (uint32_t) asymlevel::kAttachLevels; li++)
      for (uint32_t ci = 0; ci < center_n; ci++)
        if (!make_view(li * center_n + ci, a.aviews[li][ci])) return false;
  }
  // 內容：以眼睛中心為原點、半寬／半高為 1 的橢圓距離；視線開著時第 0 層是原本那張，其他層各自以格點為中心
  char lvn[4][12];
  for (int lv = 0; lv < 4; lv++) a.enc[lv] = vrs_pick(lv, a.samples, lvn[lv], sizeof lvn[lv]);
  std::vector<uint8_t> px((size_t) a.tw * a.th * layer_n);
  size_t n1 = 0;
  if (!auto_lv) {
    for (uint32_t y = 0; y < a.th; y++)
      for (uint32_t x = 0; x < a.tw; x++) {
        const uint8_t v = a.enc[vrs_level(vrsmap::radius((x + 0.5f) * g_vrs.texel_w, (y + 0.5f) * g_vrs.texel_h, a.w, a.h, a.kind))];
        px[(size_t) y * a.tw + x] = v;
        n1 += v == 0;
      }
    if (gz) {
      n1 = 0;  // log 的比例改報「看正中央」那一張
      for (int gy = 0; gy < vrsmap::kGridN; gy++)
        for (int gx = 0; gx < vrsmap::kGridN; gx++) {
          const int li = vrsmap::grid_layer(gx, gy);
          const float cx = vrsmap::grid_pos(gx), cy = vrsmap::grid_pos(gy);
          const float gaze_clear = vrsmap::widen_radius_cell(g_vrs.gaze_center, gx, gy);
          uint8_t *dst = px.data() + (size_t) li * a.tw * a.th;
          for (uint32_t y = 0; y < a.th; y++)
            for (uint32_t x = 0; x < a.tw; x++) {
              const float r = vrsmap::radius_at((x + 0.5f) * g_vrs.texel_w, (y + 0.5f) * g_vrs.texel_h, a.w, a.h, a.kind, cx, cy);
              const uint8_t v = a.enc[vrs_level_gaze(r, gaze_clear)];
              dst[(size_t) y * a.tw + x] = v;
              n1 += v == 0 && gx == vrsmap::kGridN / 2 && gy == vrsmap::kGridN / 2;
            }
        }
    }
  } else {
    // 各級一次建好：第 1 級周邊最粗 2x2、清晰 0.75；第 2／3 級 4x4、清晰 0.6／0.45
    for (int lv = 1; lv < asymlevel::kLevelCount; lv++) {
      const uint32_t li = (uint32_t) (lv - 1);
      const int max_density = asymlevel::max_density_level(lv);
      const float clear = asymlevel::clear_radius(lv, g_vrs.center);
      uint8_t *lvpx = px.data() + (size_t) li * center_n * a.tw * a.th;
      size_t lv_n1 = 0;
      for (uint32_t y = 0; y < a.th; y++)
        for (uint32_t x = 0; x < a.tw; x++) {
          const float r = vrsmap::radius((x + 0.5f) * g_vrs.texel_w, (y + 0.5f) * g_vrs.texel_h, a.w, a.h, a.kind);
          const uint8_t v = a.enc[vrsmap::level_for(r, clear, g_vrs.ring, max_density)];
          lvpx[(size_t) y * a.tw + x] = v;
          lv_n1 += v == 0;
        }
      if (gz) {
        for (int gy = 0; gy < vrsmap::kGridN; gy++)
          for (int gx = 0; gx < vrsmap::kGridN; gx++) {
            const uint32_t ci = (uint32_t) vrsmap::grid_layer(gx, gy);
            const float cx = vrsmap::grid_pos(gx), cy = vrsmap::grid_pos(gy);
            const float gaze_clear = vrsmap::widen_radius_cell(clear, gx, gy);
            uint8_t *dst = lvpx + (size_t) ci * a.tw * a.th;
            for (uint32_t y = 0; y < a.th; y++)
              for (uint32_t x = 0; x < a.tw; x++) {
                const float r = vrsmap::radius_at((x + 0.5f) * g_vrs.texel_w, (y + 0.5f) * g_vrs.texel_h, a.w, a.h, a.kind, cx, cy);
                dst[(size_t) y * a.tw + x] = a.enc[vrsmap::level_for(r, gaze_clear, g_vrs.ring, max_density)];
              }
          }
      }
      if (lv == 2) n1 = lv_n1;  // log 的比例報第 2 級（預設級）固定中心那一張
    }
  }
  VkBuffer sb = VK_NULL_HANDLE;
  VkDeviceMemory sm = VK_NULL_HANDLE;
  bool ok = false;
  do {
    VkBufferCreateInfo bc {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size = px.size();
    bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (d.create_buffer(dev, &bc, nullptr, &sb) != VK_SUCCESS) break;
    VkMemoryRequirements br {};
    d.buf_req(dev, sb, &br);
    uint32_t bt = pick_type(g.mem_b, br.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (bt == UINT32_MAX) break;
    VkMemoryAllocateInfo ba {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ba.allocationSize = br.size;
    ba.memoryTypeIndex = bt;
    if (d.alloc_mem(dev, &ba, nullptr, &sm) != VK_SUCCESS || d.bind_buf(dev, sb, sm, 0) != VK_SUCCESS) break;
    void *p = nullptr;
    if (d.map_mem(dev, sm, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) break;
    std::memcpy(p, px.data(), px.size());
    if (d.unmap_mem) d.unmap_mem(dev, sm);
    if (!g_vrs.pool) {
      VkCommandPoolCreateInfo pc {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pc.queueFamilyIndex = famb;
      if (d.create_cpool(dev, &pc, nullptr, &g_vrs.pool) != VK_SUCCESS) {
        g_vrs.pool = VK_NULL_HANDLE;
        break;
      }
    }
    if (!g_vrs.cb) {  // 同 split_ensure_pool
      VkCommandBufferAllocateInfo ca {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      ca.commandPool = g_vrs.pool;
      ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      ca.commandBufferCount = 1;
      if (d.alloc_cb(dev, &ca, &g_vrs.cb) != VK_SUCCESS) {
        g_vrs.cb = VK_NULL_HANDLE;
        break;
      }
    }
    if (!g_vrs.fen) {
      VkFenceCreateInfo fc {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      if (d.create_fence(dev, &fc, nullptr, &g_vrs.fen) != VK_SUCCESS) {
        g_vrs.fen = VK_NULL_HANDLE;
        break;
      }
    }
    if (d.reset_cb) d.reset_cb(g_vrs.cb, 0);
    VkCommandBufferBeginInfo cbi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d.begin_cb(g_vrs.cb, &cbi) != VK_SUCCESS) break;
    VkImageMemoryBarrier ib {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = a.img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layer_n};  // 所有層一起轉 layout
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    d.cmd_barrier(g_vrs.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    VkBufferImageCopy cp {};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layer_n};
    cp.imageExtent = {a.tw, a.th, 1};
    d.cmd_b2i(g_vrs.cb, sb, a.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
    d.cmd_barrier(g_vrs.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR, 0, 0, nullptr, 0, nullptr, 1, &ib);
    if (d.end_cb(g_vrs.cb) != VK_SUCCESS) break;
    d.reset_fences(dev, 1, &g_vrs.fen);
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vrs.cb;
    if (dev == g.dev_b) upload_wait_all();  // §UPLOAD-PAR：B 的提交之前等上傳拷貝做完
    if (d.queue_submit(qb, 1, &si, g_vrs.fen) != VK_SUCCESS) break;
    ok = d.wait_fences(dev, 1, &g_vrs.fen, VK_TRUE, 2000000000ull) == VK_SUCCESS;
  } while (false);
  if (sb && d.destroy_buffer) d.destroy_buffer(dev, sb, nullptr);
  if (sm && d.free_mem) d.free_mem(dev, sm, nullptr);
  if (!auto_lv) {
    logfmt("[VIPLE-VR-DUAL] asym-vrs %s attachment for %ux%u %u samples: %ux%u tiles of %ux%u px, %.0f%% of tiles at 1x1, rings 2x1/2x2/4x4 use %s/%s/%s -> %s", vrs_name(g_vrs.mode), a.w, a.h, a.samples,
      a.tw, a.th, g_vrs.texel_w, g_vrs.texel_h, px.empty() ? 0.0 : 100.0 * (double) n1 / ((double) a.tw * a.th), lvn[1], lvn[2], lvn[3], ok ? "ready" : "FAILED (this size stays 1x1)");
  } else {
    logfmt("[VIPLE-VR-DUAL] asym-vrs auto attachment for %ux%u %u samples: %ux%u tiles of %ux%u px, %d levels x %u centres, 2x2/4x4 use %s/%s, level 2 clear %.2f has %.0f%% of tiles at 1x1 -> %s", a.w, a.h, a.samples,
      a.tw, a.th, g_vrs.texel_w, g_vrs.texel_h, asymlevel::kAttachLevels, center_n, lvn[2], lvn[3], asymlevel::clear_radius(2, g_vrs.center),
      px.empty() ? 0.0 : 100.0 * (double) n1 / ((double) a.tw * a.th), ok ? "ready" : "FAILED (this size stays 1x1)");
  }
  if (gz && ok && !g_vrs.gaze_logged) {
    g_vrs.gaze_logged = true;
    if (!auto_lv)
      logfmt("[VIPLE-VR-DUAL] asym-vrs gaze: %u maps per target (%dx%d grid + 1 centre fallback), %llu bytes per target, centre radius %.2f (inner %.3f / corner %.3f 1x1)",
        layer_n, vrsmap::kGridN, vrsmap::kGridN, (unsigned long long) mem_bytes, g_vrs.gaze_center,
        vrsmap::widen_radius_cell(g_vrs.gaze_center, 4, 4), vrsmap::widen_radius_cell(g_vrs.gaze_center, 0, 0));
    else
      logfmt("[VIPLE-VR-DUAL] asym-vrs gaze: %u maps per target (%d levels x (%dx%d grid + 1 centre fallback)), %llu bytes per target, level clear %.2f/%.2f/%.2f",
        layer_n, asymlevel::kAttachLevels, vrsmap::kGridN, vrsmap::kGridN, (unsigned long long) mem_bytes, asymlevel::clear_radius(1, g_vrs.center),
        asymlevel::clear_radius(2, g_vrs.center), asymlevel::clear_radius(3, g_vrs.center));
  }
  return ok;
}

// B 的提交路徑（第 1b 階段，拿著 g.mu、即將送 qb）：把等著的密度附件建好。只在圖形 family 的 queue 上做
void vrs_flush(VkQueue queue, VkQueue qb) {
  if (!g_vrs.ok || !qb || !g.dev_b) return;
  if (g_vrs.dev != g.dev_b) {  // 第二張卡的裝置換了：舊的附件與 command buffer 跟著舊裝置，不再用
    std::lock_guard lk(g_vrs.mu);
    for (auto &a : g_vrs.att) {
      a.st.store(0, std::memory_order_release), a.img = VK_NULL_HANDLE, a.mem = VK_NULL_HANDLE, a.view = VK_NULL_HANDLE, a.layers = 0;
      for (auto &v : a.gviews) v = VK_NULL_HANDLE;
      for (auto &row : a.aviews)
        for (auto &v : row) v = VK_NULL_HANDLE;
    }
    g_vrs.want.store(0, std::memory_order_relaxed);
    g_vrs.gaze_logged = false;
    g_vrs.pool = VK_NULL_HANDLE, g_vrs.cb = VK_NULL_HANDLE, g_vrs.fen = VK_NULL_HANDLE;
    g_vrs.dev = g.dev_b;
    return;
  }
  if (!g_vrs.want.load(std::memory_order_relaxed)) return;
  uint32_t fam = g.qfam_a;
  if (auto it = g.qfam_of.find(K(queue)); it != g.qfam_of.end()) fam = it->second;
  if (fam != g.qfam_a) return;
  std::lock_guard lk(g_vrs.mu);
  Disp &d = g.bq_on ? g.Br : g.B;
  for (auto &a : g_vrs.att)
    if (a.st.load(std::memory_order_acquire) == 1) {
      const bool ok = vrs_build(d, g.dev_b, qb, map_fam_b(fam), a);
      if (!ok) logfmt("[VIPLE-VR-DUAL] asym-vrs: could not build the attachment for %ux%u %u samples; those passes stay 1x1", a.w, a.h, a.samples);
      a.st.store(ok ? 2 : 3, std::memory_order_release);
      g_vrs.want.fetch_sub(1, std::memory_order_relaxed);
    }
}

// MP-STAT 每 5 秒一次
void vrs_stats(double df) {
  if (!g_vrs.ok) return;
  const uint64_t p = g_vrs.n_pass.load(std::memory_order_relaxed), w = g_vrs.n_wait.load(std::memory_order_relaxed);
  const double d = df > 0 ? df : 1.0;
  if (!g_vrs.auto_mode) {
    logfmt("[VIPLE-VR-DUAL] asym-vrs %s: weak-eye passes with the attachment %.2f/frame, without (not ready) %.2f/frame", vrs_name(g_vrs.mode), (p - g_vrs.s_pass) / d, (w - g_vrs.s_wait) / d);
  } else {
    int lv = 0;
    double dwell_s[asymlevel::kLevelCount] {};
    {
      std::lock_guard lk(g_vrs.frame_mu);
      const uint64_t now = now_ns();
      if (g_vrs.level_since_ns != 0 && (int64_t) now >= g_vrs.level_since_ns) {
        if (g_vrs.frame_level >= 0 && g_vrs.frame_level < asymlevel::kLevelCount) g_vrs.level_dwell_ns[g_vrs.frame_level] += now - (uint64_t) g_vrs.level_since_ns;
        g_vrs.level_since_ns = (int64_t) now;
      }
      lv = g_vrs.frame_level;
      for (int i = 0; i < asymlevel::kLevelCount; i++) dwell_s[i] = (double) g_vrs.level_dwell_ns[i] / 1e9;
    }
    logfmt("[VIPLE-VR-DUAL] asym-vrs %s: weak-eye passes with the attachment %.2f/frame, without (not ready) %.2f/frame | level=%d dwell_s=%.1f/%.1f/%.1f/%.1f",
      vrs_name(g_vrs.mode), (p - g_vrs.s_pass) / d, (w - g_vrs.s_wait) / d, lv, dwell_s[0], dwell_s[1], dwell_s[2], dwell_s[3]);
  }
  g_vrs.s_pass = p, g_vrs.s_wait = w;
  if (g_vrs.gaze) {
    std::lock_guard lk(g_vrs.frame_mu);
    const uint64_t now = now_ns();
    if (!g_vrs.gaze_log_ns) {
      g_vrs.gaze_log_ns = (int64_t) now;
    } else if (now - (uint64_t) g_vrs.gaze_log_ns >= 10000000000ull) {
      const double secs = (double) (now - (uint64_t) g_vrs.gaze_log_ns) / 1e9;
      const double valid_pct = g_vrs.gaze_win_frames ? 100.0 * (double) g_vrs.gaze_win_valid / (double) g_vrs.gaze_win_frames : 0.0;
      logfmt("[VIPLE-VR-DUAL] asym-vrs gaze: %.1fs switches=%llu fallbacks=%llu valid=%.1f%% (%llu/%llu frames)", secs,
        (unsigned long long) g_vrs.gaze_win_switches, (unsigned long long) g_vrs.gaze_win_fallbacks, valid_pct,
        (unsigned long long) g_vrs.gaze_win_valid, (unsigned long long) g_vrs.gaze_win_frames);
      g_vrs.gaze_log_ns = (int64_t) now;
      g_vrs.gaze_win_frames = g_vrs.gaze_win_valid = g_vrs.gaze_win_switches = g_vrs.gaze_win_fallbacks = 0;
    }
  }
}
