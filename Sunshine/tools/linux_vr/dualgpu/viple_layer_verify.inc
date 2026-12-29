// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-VERIFY（2026-12-17）：執行中核對「第二張卡（B）畫的右眼對不對」。判斷的規則與門檻在 viple_layer_verify.h（純邏輯、有單元測試），
// 這裡只有 Vulkan 的部分：讓第一張卡（A）也畫右眼、縮圖、讀回、排程的進出。
//
// 怎麼切：g.pv_on 是「現在開始錄的 command buffer，A 也要畫右眼」。每條 command buffer 在 vkBeginCommandBuffer 記下當時的值（Cb::pv_a），
// 整條用同一個值（逐 pass、並排、multiview／instancing、compute 分眼、occlusion query 的歸屬都看它）。B 的畫法不變、擷取也不變，
// 所以頭盔看到的右眼在切換前後都是同一份。左眼由 A 畫：遊戲若從兩眼共用的畫面算曝光，A 在核對期間多看得到右眼，左眼亮度可能慢慢偏一點
//（從程式推論，還沒有在遊戲裡量過）。
//
// 哪一幀可以比：上一次擷取到這一次擷取之間送出的 command buffer，全部都是切換之後才錄的（g.pv_dirty）。不重錄就再送的、次級的也一樣看
// 它錄的當時。永遠湊不出這種幀的遊戲會得到 not possible，不會一直拖。§DUAL-TAINT 的幀（B 讀到沒有內容的影像）也不比：那是另一個機制處理的。
//
// 比什麼：A 的左眼、A 的右眼、B 的右眼各自一路對半縮再縮成 256×256（直接縮會只取到零星的點），拷到主機記憶體；背景執行緒等兩張卡的 fence
// 之後才算。mp_present 裡只錄命令、送出、收結果，不等 GPU。
//
// 結論只記 log、報給 server（LayerState::VerifyResult）；連續兩輪 B 的右眼空白或凍住才停分眼；內容不同
// 不停（kVerifyContentActs）。
// 影像屬主表（viple_layer_img.inc 的 g.verify）刻意不跟著切：核對期間 B 照樣畫右半，「左半在 A、右半在 B」一直都是對的；跟著切的話，
// 切換前錄的讀回會改去讀 A 還沒畫過的右半。
//
// 原生 Vulkan 引擎（viple_layer_nvk.inc）第一版不核對：它的次級 command buffer 可能比主的早錄、錄一次執行多次，切換會讓錄製時與執行時的
// 決定不符，被它自己的「600 幀 8 次不符」計數永久停掉次級分眼。

namespace vfy = viple_dual_verify;

constexpr VkDeviceSize kPvThumbBytes = (VkDeviceSize) vfy::kThumb * vfy::kThumb * 4;
constexpr int kPvSlots = 4;

struct PvDev {
  struct Card {  // 每張卡一份：一路對半縮的那張（mip 鏈）與最後 256×256 那張。同一個 queue 上依序使用，各格共用
    VkImage chain = VK_NULL_HANDLE, small = VK_NULL_HANDLE;
    VkDeviceMemory chain_mem = VK_NULL_HANDLE, small_mem = VK_NULL_HANDLE;
    uint32_t src_w = 0, src_h = 0, mips = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
  } card[2];
  struct Slot {
    enum St : uint8_t { Free, Busy, Stuck } st = Free;  // Stuck：等 fence 逾時，GPU 可能還在寫，等它真的做完才重用
    VkCommandBuffer cb[2] {};
    VkFence fen[2] {};
    VkBuffer buf[2] {};  // A：左眼＋右眼兩張；B：右眼一張
    VkDeviceMemory mem[2] {};
    void *ptr[2] {};
    uint64_t probe = 0;  // 0＝只看有沒有內容（watch）
    bool bgra = false;
    double draws = 0;  // watch：這段時間每幀幾個 draw
  } slot[kPvSlots];
  struct Result {
    uint64_t probe;
    double draws;
    vfy::FrameResult r;
  };

  std::mutex mu;  // 以下到 alive 由它保護（Slot::st 也是）；不可以拿著它去拿 g.mu
  std::condition_variable cv;
  std::deque<int> jobs;
  std::deque<Result> results;
  bool quit = false;
  int alive = 0;

  // 以下只在 mp_present（拿著 g.mu）裡用
  enum Phase : uint8_t { Idle, Run, Tail } phase = Idle;
  vfy::Sched sched;
  vfy::Probe probe;
  vfy::Pace pace;
  vfy::Why why = vfy::Why::None;
  uint64_t id = 0;  // 第幾次核對
  uint64_t at = 0;  // 從第幾個擷取幀開始（給 log）
  uint32_t seq = 0;  // server 要求時的序號
  int tail = 0;
  uint64_t watch_ns = 0, watch_frame = 0, watch_draws = 0;
  bool clean = false;  // 這一幀可以比
  bool captured = false;  // 上一幀有走到擷取（連線中斷、擷取重建時沒有）
  bool off = false;  // 這個裝置做不了（格式不能 blit、建不出資源、設定關掉）
  std::string off_why;
  uint32_t n_out[8] {};  // 各結論的次數（VerifyOutcome）
  bool watch_frozen = false;  // §DUAL-VERIFY-HARD：上一輪懷疑第二張卡凍住，下一輪要等看得出來才下結論
  double extra_ms = 0;
};

// 開發用注入（VIPLE_MIRROR_DEV_FAULT）：1＝badeye（B 的右眼每 3 個 draw 少 1 個）、2＝stale（核對時 A 的右眼每 3 個 draw 少 1 個）、
// 3＝bblank（核對看到的 B 右眼縮圖換成整片灰）、4＝bfreeze（B 右眼縮圖一直用注入後第一張；第一次核對抓、之後的核對拿它比）
bool pv_fault_hit(Cb *c) { return ++c->pv_n % 3 == 0; }

PvDev *pv_dev() {
  if (g.pv) return g.pv;
  g.pv = new PvDev;
  PvDev &p = *g.pv;
  // 開發用：VIPLE_MIRROR_VERIFY_SCHED=0 關掉；<開場>:<定期>:<第二輪>:<換場景>（毫秒）縮短時間
  if (const char *e = vcfg("VIPLE_MIRROR_VERIFY_SCHED"); e && e[0]) {
    unsigned long long a = 0, b = 0, c = 0, d = 0;
    const int n = sscanf(e, "%llu:%llu:%llu:%llu", &a, &b, &c, &d);
    if (n == 1 && a == 0) p.off = true, p.off_why = "turned off by VIPLE_MIRROR_VERIFY_SCHED";
    else {
      if (n >= 1) p.sched.t.start = a * 1000000ull;
      if (n >= 2) p.sched.t.period = b * 1000000ull, p.sched.t.period_max = std::max(p.sched.t.period, vfy::kPeriodMaxNs);
      if (n >= 3) p.sched.t.retry = c * 1000000ull;
      if (n >= 4) p.sched.t.scene_gap = d * 1000000ull, p.sched.t.req_gap = std::min(p.sched.t.req_gap, p.sched.t.scene_gap);
    }
  }
  if (g.nvk) p.off = true, p.off_why = "native Vulkan engine";
  else if (g.verify || g_mp.verify) p.off = true, p.off_why = "whole-session verify is on";
  else if (vrs_ok()) p.off = true, p.off_why = "reduced shading density on the second GPU";  // 核對中右眼那幾層不掛密度附件，頭盔看到的清晰度會跳一下
  else if (asym_ms_cap()) p.off = true, p.off_why = "fewer samples on the second GPU";
  if (p.off) logfmt("[VIPLE-DUAL-VERIFY] second-GPU check off: %s", p.off_why.c_str());
  else
    logfmt("[VIPLE-DUAL-VERIFY] second-GPU check on: first after %.0f s of content, then every %.0f s; %s", p.sched.t.start / 1e9, p.sched.t.period / 1e9,
      viple_vr_ipc::kVerifyContentActs ? "stops splitting after two rounds of a wrong second GPU" : "stops splitting only for a blank or frozen right eye, other differences are logged");
  return g.pv;
}

// ---------------------------------------------------------------- 資源

void pv_drop_card(PvDev &p, bool on_b, VkDevice dev) {
  PvDev::Card &k = p.card[on_b];
  Disp &d = own_disp(on_b);
  for (VkImage i : {k.chain, k.small})
    if (i && d.destroy_image) d.destroy_image(dev, i, nullptr);
  for (VkDeviceMemory m : {k.chain_mem, k.small_mem})
    if (m && d.free_mem) d.free_mem(dev, m, nullptr);
  k = {};
}

// 失敗時已經建好的部分留在 *img／*mem，由 pv_drop_card 放
bool pv_make_image(bool on_b, uint32_t w, uint32_t h, uint32_t mips, VkFormat fmt, VkImage *img, VkDeviceMemory *mem,
                   VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (!d.create_image || !d.img_req || !d.alloc_mem || !d.bind_img) return false;
  VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = mips;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (d.create_image(dev, &ci, nullptr, img) != VK_SUCCESS) {
    *img = VK_NULL_HANDLE;
    return false;
  }
  VkMemoryRequirements req {};
  d.img_req(dev, *img, &req);
  const uint32_t ty = pick_type(on_b ? g.mem_b : g.mem_a, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  if (ty == UINT32_MAX || d.alloc_mem(dev, &ai, nullptr, mem) != VK_SUCCESS) {
    *mem = VK_NULL_HANDLE;
    return false;
  }
  return d.bind_img(dev, *img, *mem, 0) == VK_SUCCESS;
}

// 縮圖用的格式：8 位元的照原樣（sRGB 的縮放在線性光裡做、寫回 sRGB 編碼）；浮點的是線性光，轉成 sRGB 暗部才不會被壓掉。兩張卡用同一種
VkFormat pv_fmt(VkFormat f, bool *bgra) {
  *bgra = f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
  if (*bgra || f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB) return f;
  if (f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32) return VK_FORMAT_R8G8B8A8_SRGB;
  return VK_FORMAT_R8G8B8A8_UNORM;
}

bool pv_ensure_card(PvDev &p, bool on_b, uint32_t w, uint32_t h, VkFormat src_fmt, VkFormat fmt) {
  PvDev::Card &k = p.card[on_b];
  if (k.small && k.src_w == w && k.src_h == h && k.fmt == fmt) return true;
  VkDevice dev = on_b ? g.dev_b : devA();
  constexpr VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  const VkFormatFeatureFlags have = mp_format_opt_features(on_b, fmt);
  if ((mp_format_opt_features(on_b, src_fmt) & need) != need || (have & need) != need || !(have & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
    p.off_why = "this picture format cannot be scaled";
    return false;
  }
  pv_drop_card(p, on_b, dev);
  const uint32_t bw = std::max(1u, w / 2), bh = std::max(1u, h / 2);
  uint32_t mips = 1;
  while ((bw >> mips) >= (uint32_t) vfy::kThumb && (bh >> mips) >= (uint32_t) vfy::kThumb) mips++;
  if (!pv_make_image(on_b, bw, bh, mips, fmt, &k.chain, &k.chain_mem) || !pv_make_image(on_b, vfy::kThumb, vfy::kThumb, 1, fmt, &k.small, &k.small_mem)) {
    pv_drop_card(p, on_b, dev);
    p.off_why = on_b ? "no memory on the second GPU" : "no memory on the first GPU";
    return false;
  }
  k.src_w = w, k.src_h = h, k.mips = mips, k.fmt = fmt;
  return true;
}

// 失敗時已經建好的部分留在 Slot 裡，由 pv_drop 放（呼叫端會把整個功能關掉）
bool pv_ensure_slot(PvDev::Slot &s, bool on_b) {
  if (s.ptr[on_b]) return true;
  if (!split_ensure_pool(on_b)) return false;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (!d.create_buffer || !d.buf_req || !d.bind_buf || !d.map_mem) return false;
  VkCommandBufferAllocateInfo ci {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ci.commandPool = on_b ? g.split_pool_b : g.split_pool_a;
  ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ci.commandBufferCount = 1;
  if (d.alloc_cb(dev, &ci, &s.cb[on_b]) != VK_SUCCESS) return false;
  VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (d.create_fence(dev, &fi, nullptr, &s.fen[on_b]) != VK_SUCCESS) {
    s.fen[on_b] = VK_NULL_HANDLE;
    return false;
  }
  VkBufferCreateInfo bi {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = kPvThumbBytes * (on_b ? 1 : 2);
  bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (d.create_buffer(dev, &bi, nullptr, &s.buf[on_b]) != VK_SUCCESS) {
    s.buf[on_b] = VK_NULL_HANDLE;
    return false;
  }
  VkMemoryRequirements req {};
  d.buf_req(dev, s.buf[on_b], &req);
  // 要用 CPU 逐位元組讀：有 cached 的先用，沒有再退
  const auto &mp = on_b ? g.mem_b : g.mem_a;
  const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  uint32_t ty = pick_type(mp, req.memoryTypeBits, vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  if (ty == UINT32_MAX) ty = pick_type(mp, req.memoryTypeBits, vis);
  if (ty == UINT32_MAX) return false;
  VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = ty;
  if (d.alloc_mem(dev, &ai, nullptr, &s.mem[on_b]) != VK_SUCCESS) {
    s.mem[on_b] = VK_NULL_HANDLE;
    return false;
  }
  void *ptr = nullptr;
  if (d.bind_buf(dev, s.buf[on_b], s.mem[on_b], 0) != VK_SUCCESS || d.map_mem(dev, s.mem[on_b], 0, VK_WHOLE_SIZE, 0, &ptr) != VK_SUCCESS) return false;
  s.ptr[on_b] = ptr;
  return true;
}

// 關裝置時放掉這張卡上的東西（背景執行緒已經停了）
void pv_drop(bool on_b, VkDevice dev) {
  if (!g.pv || g.pv->alive) return;  // 執行緒沒停下來（GPU 卡死）：寧可漏掉也不要放掉它還在讀的記憶體
  PvDev &p = *g.pv;
  Disp &d = own_disp(on_b);
  const VkCommandPool pool = on_b ? g.split_pool_b : g.split_pool_a;
  for (auto &s : p.slot) {
    if (s.st != PvDev::Slot::Free && s.fen[on_b] && d.wait_fences) d.wait_fences(dev, 1, &s.fen[on_b], VK_TRUE, vfy::kSec);
    if (s.fen[on_b] && d.destroy_fence) d.destroy_fence(dev, s.fen[on_b], nullptr);
    if (s.cb[on_b] && pool && d.free_cb) d.free_cb(dev, pool, 1, &s.cb[on_b]);
    if (s.ptr[on_b] && d.unmap_mem) d.unmap_mem(dev, s.mem[on_b]);
    if (s.buf[on_b] && d.destroy_buffer) d.destroy_buffer(dev, s.buf[on_b], nullptr);
    if (s.mem[on_b] && d.free_mem) d.free_mem(dev, s.mem[on_b], nullptr);
    s.fen[on_b] = VK_NULL_HANDLE, s.buf[on_b] = VK_NULL_HANDLE, s.mem[on_b] = VK_NULL_HANDLE, s.ptr[on_b] = nullptr, s.cb[on_b] = VK_NULL_HANDLE;
  }
  pv_drop_card(p, on_b, dev);
}

// ---------------------------------------------------------------- 背景執行緒：等兩張卡做完、比、記結果

void pv_worker() {
  PvDev &p = *g.pv;
  vfy::Planes l, ra, rb, frozen;  // frozen：bfreeze 注入用
  uint64_t cur = 0;
  uint32_t n_diff = 0;
  for (;;) {
    int si;
    {
      std::unique_lock lk(p.mu);
      p.cv.wait(lk, [&] { return p.quit || !p.jobs.empty(); });
      if (p.quit) return;
      si = p.jobs.front();
      p.jobs.pop_front();
    }
    PvDev::Slot &s = p.slot[si];
    const uint64_t t0 = now_ns();
    bool ok = true, quit = false;
    for (int e = 0; e < (s.probe ? 2 : 1) && ok; e++) {
      Disp &d = own_disp(e == 1);
      VkDevice dev = e ? g.dev_b : devA();
      for (;;) {
        // 分小段等：關裝置時要停得下來；正常一幀內就好，2 秒還沒好就當成這一幀拿不到（絕不當成「不一樣」）
        const VkResult r = d.wait_fences(dev, 1, &s.fen[e], VK_TRUE, 100000000ull);
        if (r == VK_SUCCESS) break;
        {
          std::lock_guard lk(p.mu);
          quit = p.quit;
        }
        if (r != VK_TIMEOUT || quit || now_ns() - t0 > 2 * vfy::kSec) {
          ok = false;
          break;
        }
      }
    }
    if (quit) return;
    PvDev::Result r {s.probe, s.draws, {}};
    r.r.ok = ok;
    if (ok) {
      vfy::to_planes((const uint8_t *) s.ptr[0], s.bgra, l);
      if (!s.probe) r.r.blank = vfy::blank(l);
      else {
        if (s.probe != cur) cur = s.probe, n_diff = 0;
        vfy::to_planes((const uint8_t *) s.ptr[0] + kPvThumbBytes, s.bgra, ra);
        vfy::to_planes((const uint8_t *) s.ptr[1], s.bgra, rb);
        const int pvf = g_pv_fault.load(std::memory_order_relaxed);
        if (pvf == 3) {
          std::fill(rb.y.begin(), rb.y.end(), (uint8_t) 90), std::fill(rb.cb.begin(), rb.cb.end(), (uint8_t) 128), std::fill(rb.cr.begin(), rb.cr.end(), (uint8_t) 128);
        } else if (pvf == 4) {
          if (frozen.y.empty()) frozen = rb;
          else rb = frozen;
        }
        r.r = vfy::compare(l, ra, rb, n_diff);
      }
    }
    std::lock_guard lk(p.mu);
    s.st = ok ? PvDev::Slot::Free : PvDev::Slot::Stuck;
    p.results.push_back(std::move(r));
  }
}

// 關裝置前停掉背景執行緒（不可以拿著 g.mu 呼叫，同 s1b_stop_workers）
void pv_stop() {
  PvDev *p = g.pv;
  if (!p) return;
  {
    std::unique_lock lk(p->mu);
    p->quit = true;
    p->cv.notify_all();
    p->cv.wait_for(lk, std::chrono::seconds(5), [&] { return p->alive == 0; });
  }
  if (p->id)
    logfmt("[VIPLE-DUAL-VERIFY] session summary: checks=%llu same=%u converged=%u second-wrong=%u first-stale=%u unsure=%u not-possible=%u extra=%.0fms periodic=%s", (unsigned long long) p->id,
      p->n_out[1], p->n_out[2], p->n_out[3], p->n_out[4], p->n_out[5], p->n_out[6], p->extra_ms, p->sched.halted() ? "halted" : (p->sched.periodic_off() ? "off(stutter)" : "on"));
}

void pv_free() {
  if (g.pv && !g.pv->alive) delete g.pv;
  g.pv = nullptr;
}

// ---------------------------------------------------------------- 縮圖

// src 的一塊（一隻眼）→ 對半縮的鏈 → 256×256 → 主機 buffer 的 off。結束後 src 的 layout 還原
void pv_record(bool on_b, VkCommandBuffer cb, VkImage src, uint32_t layer, VkImageLayout src_layout, int32_t sx, int32_t sy, uint32_t w, uint32_t h, const PvDev::Card &k, VkBuffer buf, VkDeviceSize off) {
  Disp &d = own_disp(on_b);
  constexpr VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, xfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
  constexpr VkAccessFlags rd = VK_ACCESS_TRANSFER_READ_BIT, wr = VK_ACCESS_TRANSFER_WRITE_BIT;
  auto bar = [&](VkImage img, uint32_t mip, uint32_t nm, uint32_t lyr, VkImageLayout o, VkImageLayout n, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.oldLayout = o;
    b.newLayout = n;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, nm, lyr, 1};
    d.cmd_barrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
  };
  auto blit = [&](VkImage s, uint32_t smip, uint32_t slayer, int32_t x0, int32_t y0, int32_t x1, int32_t y1, VkImage t, uint32_t tmip, int32_t tw, int32_t th) {
    VkImageBlit bl {};
    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, smip, slayer, 1};
    bl.srcOffsets[0] = {x0, y0, 0};
    bl.srcOffsets[1] = {x1, y1, 1};
    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, tmip, 0, 1};
    bl.dstOffsets[1] = {tw, th, 1};
    d.cmd_blit(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
  };
  constexpr VkImageLayout LU = VK_IMAGE_LAYOUT_UNDEFINED, LS = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, LD = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  const VkImageLayout sl = src_layout == LU || src_layout == VK_IMAGE_LAYOUT_PREINITIALIZED ? VK_IMAGE_LAYOUT_GENERAL : src_layout;  // 同 mp_record_eye
  bar(src, 0, 1, layer, sl, LS, VK_ACCESS_MEMORY_WRITE_BIT, rd, all, xfer);
  // 兩張暫存圖上一次（上一幀或同一條的前一隻眼）最後是被讀；同一個 queue 上依序使用
  bar(k.chain, 0, k.mips, 0, LU, LD, wr, wr, xfer, xfer);
  bar(k.small, 0, 1, 0, LU, LD, wr, wr, xfer, xfer);
  const uint32_t bw = std::max(1u, w / 2), bh = std::max(1u, h / 2);
  blit(src, 0, layer, sx, sy, sx + (int32_t) w, sy + (int32_t) h, k.chain, 0, (int32_t) bw, (int32_t) bh);
  for (uint32_t m = 0; m < k.mips; m++) {
    bar(k.chain, m, 1, 0, LD, LS, wr, rd, xfer, xfer);
    const int32_t mw = (int32_t) std::max(1u, bw >> m), mh = (int32_t) std::max(1u, bh >> m);
    if (m + 1 < k.mips) blit(k.chain, m, 0, 0, 0, mw, mh, k.chain, m + 1, (int32_t) std::max(1u, bw >> (m + 1)), (int32_t) std::max(1u, bh >> (m + 1)));
    else blit(k.chain, m, 0, 0, 0, mw, mh, k.small, 0, vfy::kThumb, vfy::kThumb);
  }
  bar(k.small, 0, 1, 0, LD, LS, wr, rd, xfer, xfer);
  VkBufferImageCopy reg {};
  reg.bufferOffset = off;
  reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  reg.imageExtent = {(uint32_t) vfy::kThumb, (uint32_t) vfy::kThumb, 1};
  d.cmd_i2b(cb, k.small, LS, buf, 1, &reg);
  VkBufferMemoryBarrier hb {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
  hb.srcAccessMask = wr;
  hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  hb.buffer = buf;
  hb.offset = off;
  hb.size = kPvThumbBytes;
  d.cmd_barrier(cb, xfer, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
  bar(src, 0, 1, layer, LS, sl, rd, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, xfer, all);
}

// 擷取拷貝送出之後（mp_present 的尾端）：這一幀要比的話，錄縮圖、送出、交給背景執行緒。排在擷取後面，不會拖慢頭盔要的那一份
void pv_capture(VkQueue queue, const Img *ims, const uint64_t *key, const uint32_t *layer, const VkImageLayout *lays, const int32_t *sx, const int32_t *sy, uint32_t w, uint32_t h) {
  PvDev *pp = g.pv;
  if (!pp || pp->off || g.split_off) return;
  PvDev &p = *pp;
  p.captured = true;
  const uint64_t now = now_ns();
  const bool cmp = p.phase == PvDev::Run && p.clean && !p.probe.done();
  const bool watch = p.phase == PvDev::Idle && !p.sched.halted() && now - p.watch_ns >= vfy::kSec;
  if (!cmp && !watch) return;
  Disp &da = own_disp(false), &db = own_disp(true);
  for (Disp *d : {&da, &db})
    if (!d->cmd_blit || !d->cmd_i2b || !d->cmd_barrier || !d->begin_cb || !d->end_cb || !d->reset_cb || !d->reset_fences || !d->wait_fences) return;
  bool bgra = false;
  const VkFormat fmt = pv_fmt(ims[0].format, &bgra);
  int si = -1;
  bool any_busy = false;
  {
    std::lock_guard lk(p.mu);
    for (int i = 0; i < kPvSlots; i++) {
      PvDev::Slot &s = p.slot[i];
      // 逾時過的：GPU 真的做完才拿回來用
      if (s.st == PvDev::Slot::Stuck && da.fence_status && db.fence_status && da.fence_status(devA(), s.fen[0]) == VK_SUCCESS &&
          (!s.probe || db.fence_status(g.dev_b, s.fen[1]) == VK_SUCCESS))
        s.st = PvDev::Slot::Free;
      if (s.st != PvDev::Slot::Free) any_busy = true;
      else if (si < 0) si = i;
    }
  }
  if (si < 0) return;  // 背景還沒算完：少比一幀
  const int ncard = cmp ? 2 : 1;
  for (int e = 0; e < ncard; e++) {
    const PvDev::Card &k = p.card[e];
    if (k.small && (k.src_w != w || k.src_h != h || k.fmt != fmt) && any_busy) return;  // 要重建的圖還有人在用：等下一幀
    if (pv_ensure_card(p, e == 1, w, h, ims[e].format, fmt) && pv_ensure_slot(p.slot[si], e == 1)) continue;
    p.off = true;
    if (p.off_why.empty()) p.off_why = "cannot create the readback";
    logfmt("[VIPLE-DUAL-VERIFY] second-GPU check off: %s (%ux%u fmt=%d)", p.off_why.c_str(), w, h, (int) ims[e].format);
    return;
  }
  bool start = false;
  {
    std::lock_guard lk(p.mu);
    if (!p.alive) p.alive = 1, start = true;
  }
  if (start)
    std::thread([st = t_dev] {
      t_dev = st;  // 背景執行緒一輩子只服務這個裝置
      PvDev &q = *g.pv;
      pv_worker();
      std::lock_guard lk2(q.mu);
      q.alive = 0;
      q.cv.notify_all();
    }).detach();
  PvDev::Slot &s = p.slot[si];
  bool sent_a = false, ok = true;
  for (int e = 0; e < ncard && ok; e++) {
    const bool on_b = e == 1;
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    d.reset_fences(dev, 1, &s.fen[e]);
    d.reset_cb(s.cb[e], 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (d.begin_cb(s.cb[e], &bi) != VK_SUCCESS) {
      ok = false;
      break;
    }
    if (on_b) pv_record(true, s.cb[1], ims[1].b, layer[1], lays[1], sx[1], sy[1], w, h, p.card[1], s.buf[1], 0);
    else {
      pv_record(false, s.cb[0], as_h<VkImage>(key[0]), layer[0], lays[0], sx[0], sy[0], w, h, p.card[0], s.buf[0], 0);
      if (cmp) pv_record(false, s.cb[0], as_h<VkImage>(key[1]), layer[1], lays[1], sx[1], sy[1], w, h, p.card[0], s.buf[0], kPvThumbBytes);
    }
    ok = d.end_cb(s.cb[e]) == VK_SUCCESS && s1_submit_one(on_b, on_b ? s1b_queue_b(queue) : queue, s.cb[e], s.fen[e]) == VK_SUCCESS;
    if (ok && !on_b) sent_a = true;
  }
  s.probe = cmp ? p.id : 0;
  s.bgra = bgra;
  if (!ok) {
    std::lock_guard lk(p.mu);
    if (sent_a) s.probe = 0, s.st = PvDev::Slot::Stuck;  // A 還在寫這一格；B 的 fence 沒有人會觸發，只等 A 的
    return;
  }
  if (watch) {
    const uint64_t f = g_mp.frame.load(std::memory_order_relaxed), n = g_mp.n_eye[0] + g_mp.n_eye[1] + g_mp.n_eye[2];
    s.draws = p.watch_ns && f > p.watch_frame ? (double) (n - p.watch_draws) / (double) (f - p.watch_frame) : 0.0;
    p.watch_ns = now, p.watch_frame = f, p.watch_draws = n;
  }
  {
    std::lock_guard lk(p.mu);
    s.st = PvDev::Slot::Busy;
    p.jobs.push_back(si);
  }
  p.cv.notify_one();
}

// ---------------------------------------------------------------- 每一幀（mp_present 的開頭，拿著 g.mu）

// 一次核對結束：記 log、報給 server、決定下一步
void pv_finish(PvDev &p, uint64_t now) {
  const vfy::Outcome o = p.probe.outcome();
  const bool inj = g_pv_fault.load(std::memory_order_relaxed) != 0;
  const bool confirmed = p.sched.ended(now, o, p.probe.compared(), p.pace.ratio(), p.probe.interrupted());
  // §DUAL-VERIFY-HARD：內容不同只記 log；第二張卡的右眼空白或凍住（明確故障）才停分眼，不看 kVerifyContentActs
  const char *hard = o == vfy::Outcome::SecondWrong ? p.probe.hard_fault() : nullptr;
  const bool act = confirmed && (viple_vr_ipc::kVerifyContentActs || hard != nullptr);
  if (!act) g.pv_on = false;  // 要停分眼的話讓 A 繼續畫右眼，接手時沒有空窗
  p.phase = PvDev::Idle;
  p.watch_ns = now, p.watch_frame = g_mp.frame.load(std::memory_order_relaxed), p.watch_draws = g_mp.n_eye[0] + g_mp.n_eye[1] + g_mp.n_eye[2];
  p.n_out[std::min<uint32_t>((uint32_t) o, 7)]++;
  p.extra_ms += std::max(0.0, p.pace.extra_ms());
  const vfy::Diff &d = p.probe.shown();
  char next[48], from[40];
  if (act) snprintf(next, sizeof next, "stop splitting%s%s", hard ? ": " : "", hard ? hard : "");
  else if (confirmed) snprintf(next, sizeof next, "confirmed (log only), halted");
  else if (o == vfy::Outcome::SecondWrong) snprintf(next, sizeof next, "second round in %.0fs", p.sched.t.retry / 1e9);
  else if (p.sched.retrying()) snprintf(next, sizeof next, "retry in %.0fs", p.sched.t.retry / 1e9);
  else if (p.sched.halted()) snprintf(next, sizeof next, "halted");
  else if (p.probe.interrupted()) snprintf(next, sizeof next, "again once capture is back");
  else if (p.sched.periodic_off()) snprintf(next, sizeof next, "periodic off (stutter)");
  else snprintf(next, sizeof next, "periodic %.0fs", p.sched.period() / 1e9);
  p.watch_frozen = hard && !act && strcmp(hard, "frozen") == 0;
  if (hard && !act) {  // 第一輪：先記下來，第二輪也一樣才停
    const size_t n = strlen(next);
    snprintf(next + n, sizeof next - n, " (right eye %s)", hard);
  }
  if (p.seq) snprintf(from, sizeof from, "%s seq=%u", vfy::why_name(p.why), p.seq);
  else snprintf(from, sizeof from, "%s", vfy::why_name(p.why));
  logfmt("[VIPLE-DUAL-VERIFY] #%llu why=%s: %s | at=%llu frames=%d compared=%d worst=%.1f bad=%d/%d luma=%.1f/%.1f gain=%.2f | like-left A=%d B=%d gain=%d of %d (votes %d:%d clean=%d orphans=%d) | "
         "hard empty=%d moved=%d frozen=%d | extra=%.1fms ratio=%.2f base=%.1fms max=%.1fms | next: %s%s",
    (unsigned long long) p.id, from, viple_vr_ipc::verify_outcome_name((uint32_t) o), (unsigned long long) p.at, p.probe.frames(), p.probe.compared(), d.worst, d.bad, vfy::kBlocks, d.mean_a, d.mean_b, p.probe.gain(), p.probe.ref_a(),
    p.probe.ref_b(), p.probe.ref_gain(), p.probe.ref_n(), p.probe.votes_a(), p.probe.votes_b(), p.probe.clean(), p.probe.orphans(), p.probe.b_empty(), p.probe.a_moved(), p.probe.b_frozen(), p.pace.extra_ms(), p.pace.ratio(), p.pace.base_ms(), p.pace.worst_ms(), next, inj ? " | fault injected" : "");
  char det[96];
  snprintf(det, sizeof det, "%s worst=%.0f bad=%d/%d like-left A=%d B=%d extra=%.0fms%s", from, d.worst, d.bad, vfy::kBlocks, p.probe.ref_a(), p.probe.ref_b(), p.pace.extra_ms(), inj ? " injected" : "");
  report_verify(o, (uint32_t) (d.worst + 0.5f), (uint32_t) d.permille(), (uint32_t) p.probe.frames(), det);
  p.seq = 0;
  if (act) {
    char w[96];
    if (hard) snprintf(w, sizeof w, "second GPU right eye is %s (worst block %.0f/255, %d of %d blocks)", hard, d.worst, d.bad, vfy::kBlocks);
    else snprintf(w, sizeof w, "second GPU draws the right eye wrong (worst block %.0f/255, %d of %d blocks)", d.worst, d.bad, vfy::kBlocks);
    // 注入的場次不可以留下「這款遊戲核對不符」的紀錄
    split_disable(w, (uint32_t) (inj ? viple_vr_ipc::DegradeReason::DevInjected : viple_vr_ipc::DegradeReason::VerifyMismatch));
  }
}

void pv_frame() {
  PvDev &p = *pv_dev();
  const uint64_t now = now_ns();
  const bool captured = p.captured;
  p.captured = false;
  // 上一次擷取到現在送出的 command buffer 有沒有切換之前錄的（s1b_submit2、ExecCmds 記的）
  p.clean = g.pv_on && !g.pv_dirty;
  g.pv_dirty = false;
  const uint32_t req = g_mp.verify_req.exchange(0, std::memory_order_acq_rel);
  if (p.off || g.split_off) {
    if (p.phase != PvDev::Idle) {  // 核對到一半發現做不了，或分眼被別的原因停掉
      p.probe.abort();
      pv_finish(p, now);
    }
    if (req) {
      const char *why = g.split_off ? "not splitting" : p.off_why.c_str();
      logfmt("[VIPLE-DUAL-VERIFY] server asked for a check (seq=%u): not possible (%s)", req, why);
      report_verify(vfy::Outcome::NotPossible, 0, 0, 0, why);
    }
    return;
  }
  p.pace.frame(now, p.phase != PvDev::Idle);
  if (req) {
    if (p.phase != PvDev::Idle) p.seq = req;  // 正在做：這一次的結果就是答覆
    else if (p.sched.request(now)) p.seq = req;
    else {
      logfmt("[VIPLE-DUAL-VERIFY] server asked for a check (seq=%u): skipped, checks are halted and the last one ended less than %.0f s ago", req, p.sched.t.halt_req_gap / 1e9);
      report_verify(vfy::Outcome::NotPossible, 0, 0, 0, "halted, asked too soon");  // 每一次要求都要有回覆（同上面做不了的情況）
    }
  }
  std::deque<PvDev::Result> res;
  {
    std::lock_guard lk(p.mu);
    res.swap(p.results);
  }
  for (auto &r : res) {
    if (!r.probe) {
      if (r.r.ok) p.sched.watch(now, r.r.blank, r.draws);
    } else if (p.phase == PvDev::Run && r.probe == p.id) p.probe.add(r.r);  // 上一次核對晚到的不算
  }
  if (p.phase == PvDev::Idle) {
    if (!captured) return;  // 頭盔沒在收：開始了也比不成
    p.why = p.sched.poll(now);
    if (p.why == vfy::Why::None) return;
    p.sched.begun(p.why);
    p.probe.start(p.watch_frozen);
    p.pace.start();
    p.id++;
    p.at = g_mp.frame.load(std::memory_order_relaxed);
    p.phase = PvDev::Run;
    g.pv_on = true;
  } else if (p.phase == PvDev::Run) {
    if (!p.probe.tick(captured)) return;
    if (p.probe.outcome() == vfy::Outcome::SecondWrong && (viple_vr_ipc::kVerifyContentActs || p.probe.hard_fault())) return pv_finish(p, now);  // 可能要停分眼：A 不要先停畫右眼
    g.pv_on = false;
    p.phase = PvDev::Tail;
    p.tail = 2;  // 已經排在 GPU 上的那兩幀還是重的：算進耗時再結算
  } else if (--p.tail <= 0) pv_finish(p, now);
}

// §DUAL-TAINT 說這一幀 B 用到沒同步的內容：照送也不比
void pv_frame_taint() {
  if (g.pv) g.pv->clean = false;
}
