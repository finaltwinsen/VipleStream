// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-QUAD（2026-12-20）：把 OpenXR 平面層（遊戲選單、螢幕、提示）畫進兩張卡各自的擷取影像。順序、混色、介面與「要不要等」的規則在
// ../common/viple_xr_quads.h（純邏輯、有單元測試），這裡只有 Vulkan 的部分。
//
// 時間點：擷取（mp_present）發生在兩眼都複製進 XR swapchain 的那一筆提交，這時還不知道這一幀有哪些平面層。最近有過平面層時，
// mp_present 照常送出兩眼的複製，只把「交給背景執行緒等 fence、再送 server」留著（QdDev::hold）；runtime 在 xrEndFrame 把清單交過來
//（viple_dualgpu_xr_quads → qd_end_frame），兩張卡各補一筆畫平面層，背景執行緒改等這一筆的 fence。沒有平面層的遊戲完全走原本的路。
// 等不到清單（runtime 不再交幀、清單來晚）時，下一次擷取或收場會把留著的照原樣交出去，一格都不會卡住。
//
// 怎麼畫：擷取環的影像只能當複製的目的與取樣（server 匯入時用同一組 usage，不可以只改一邊），所以每張卡多一張自己的合成圖：
// 先把這一格整張畫進合成圖，疊上平面層，再複製回去。全部在送眼睛複製的同一條 queue 上、用整段管線的 barrier 排序。
//
// 內容：第一張卡用應用程式自己的影像；第二張卡優先用鏡像出來的那一張。鏡像的內容不可靠時（延後配置、只在第一張卡畫過、從別的裝置匯入、
// 陣列影像），改從第一張卡讀回、上傳到第二張卡，兩眼都改用同一個版本的複本——兩眼看到的介面一定是同一份，只是晚幾幀。
// 複本的 CPU 搬移每幀有上限（kQdCopyPerFrame），大張的分幾幀搬完。
//
// 失敗：某一個平面層在需要的任一張卡上畫不了，兩眼都略過它；錄製或第一筆提交失敗，這一幀兩眼都不畫；第二筆提交才失敗，整對不送。
//
// 佇列：D3D11（DXVK）由 runtime 拿著 DXVK 的送出鎖呼叫；Vulkan 遊戲在 xrEndFrame 期間不可以用綁定的那條 queue，所以只有
//「擷取用的就是綁定的那條」才畫。第二張卡的提交都在 g.mu 底下，另外要等別的執行緒正在放鎖送的那一筆（in_submit）。

namespace xq = viple_xr_quads;

constexpr VkDeviceSize kQdCopyPerFrame = 4u << 20;  // 約 1 ms 以內
constexpr uint32_t kQdSnaps = 8;

struct QdDev {
  struct Card {  // 每張卡一份
    bool ready = false;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    // 以下跟著擷取環的格式與大小
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPipeline pipe[xq::kPipes] {};  // 第一次用到才建
    VkImage comp = VK_NULL_HANDLE;
    VkDeviceMemory comp_mem = VK_NULL_HANDLE;
    VkImageView comp_view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
  } card[2];
  struct Job {  // 每眼每格一份（跟 s1b_capcb 同一個週期）
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fen = VK_NULL_HANDLE;
    VkDescriptorSet set[1 + xq::kMaxQuads] {};  // [0] 是擷取環的那一格
    VkImageView view[1 + xq::kMaxQuads] {};
    uint64_t img[xq::kMaxQuads] {};  // 用到哪些應用程式的影像（它們銷毀前要等這一筆做完）
    uint32_t n = 0;
    bool busy = false;  // 送出過、還沒確認做完
  } job[2][2][3];  // [哪張卡][哪一眼][哪一格]
  struct Copy {  // 複本的其中一份，[0] 第一張卡、[1] 第二張卡
    enum St : uint8_t { Empty, Reading, Moving, Ready } st = Empty;
    uint64_t content = 0, src = 0;
    VkDeviceSize moved = 0;
    VkImage img[2] {};
    VkDeviceMemory mem[2] {};
    ShrBuf buf[2];
    VkCommandBuffer cb[2] {};
    VkFence fen[2] {};
    bool busy[2] {};
  };
  struct Snap {  // 一個平面層來源的複本：一份給兩眼用、一份在準備
    uint64_t source = 0;
    uint32_t array = 0, w = 0, h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkDeviceSize bytes = 0;
    uint64_t used = 0;  // 最近一次用到是第幾個 xrEndFrame
    int cur = -1;  // 兩眼現在用哪一份
    Copy copy[2];
  };
  std::deque<Snap> snaps;

  xq::HoldGate gate;
  struct Hold {
    bool on = false;
    uint64_t tick = 0;
    uint32_t slot = 0;
    VkQueue queue = VK_NULL_HANDLE;
    bool on_b[2] {};
  } hold;

  bool off = false;  // 設定關掉
  uint64_t ends = 0;  // 有呼叫過幾個 xrEndFrame
  uint64_t retry_at = 0, copy_retry_at = 0;  // 資源建不出來：過一陣子再試
  VkDeviceSize budget = 0;  // 這一幀還可以搬多少
  // 統計（一段一段印）
  uint64_t n_drawn = 0, n_partial = 0, n_not = 0, n_missed = 0, n_copy = 0, cpu_ns = 0, stat_at = 0;
  std::string last_why;
  uint64_t why_at = 0;
  uint32_t why_logs = 0, pause_logs = 0;
  bool first = true;
};

// ---------------------------------------------------------------- 留著、交出去

// 交給背景執行緒。fen：補畫平面層的那一筆（空＝沒有補，等原本的複製）；left_only：右眼那一筆沒送成，整對不送
void qd_publish(QdDev &p, const VkFence fen[2], bool left_only = false) {
  if (!std::exchange(p.hold.on, false)) return;
  const auto &h = p.hold;
  if (left_only) {  // 同 mp_present 裡第二筆提交失敗的做法：左眼那張卡還在寫這一格，等它做完才還
    if (State::CapFrame *cf = cap_find(h.tick)) cf->right_done = true, cf->t_sub[1] = -1;
  }
  {
    std::lock_guard ck(g.s1b_cmu);
    for (int e = 0; e < (left_only ? 1 : 2); e++) g.s1b_cjobs[e].push_back({h.tick, h.slot, fen && fen[e] ? fen[e] : g.s1b_capfen[e][h.slot], h.on_b[e]});
  }
  g.s1b_ccv.notify_all();
}

void qd_release() {
  if (g.qd) qd_publish(*g.qd, nullptr);
}

// mp_present 一開始：上一幀留著的沒有人來拿
void qd_release_old() {
  if (!g.qd || !g.qd->hold.on) return;
  const uint64_t tick = (g.eye && g.eye->frame_tick) ? g.eye->frame_tick : g.present_calls;
  if (g.qd->hold.tick != tick) qd_release();
}

// mp_present 送出兩眼的複製之後。回 true＝先留著，xrEndFrame 的清單來了再交
bool qd_hold(uint64_t tick, uint32_t slot, VkQueue queue) {
  if (!g.qd || g.qd->off || !g.qd->gate.hold(tick)) return false;
  qd_release();
  g.qd->hold = {true, tick, slot, queue, {cap_on_b(0), cap_on_b(1)}};
  return true;
}

// ---------------------------------------------------------------- 資源

void qd_barrier(Disp &d, VkCommandBuffer cb, VkImage img, uint32_t layer, VkImageLayout o, VkImageLayout n, VkAccessFlags sa, VkAccessFlags da) {
  VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = sa;
  b.dstAccessMask = da;
  b.oldLayout = o;
  b.newLayout = n;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
  d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// 取樣用的格式：擷取環裡是 sRGB 編碼過的值，平面層也直接拿編碼過的值來疊（和單卡的 runtime 一樣）
VkFormat qd_view_fmt(VkFormat f) {
  return f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f;
}

VkImageView qd_view(bool on_b, VkImage img, VkFormat fmt, uint32_t layer) {
  Disp &d = own_disp(on_b);
  VkImageViewCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  ci.image = img;
  ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  ci.format = fmt;
  ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
  VkImageView v = VK_NULL_HANDLE;
  return d.create_view && d.create_view(on_b ? g.dev_b : devA(), &ci, nullptr, &v) == VK_SUCCESS ? v : VK_NULL_HANDLE;
}

// 失敗時什麼都不留
bool qd_make_image(bool on_b, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImage *img, VkDeviceMemory *mem) {
  if (pv_make_image(on_b, w, h, 1, fmt, img, mem, usage)) return true;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (*img && d.destroy_image) d.destroy_image(dev, *img, nullptr);
  if (*mem && d.free_mem) d.free_mem(dev, *mem, nullptr);
  *img = VK_NULL_HANDLE, *mem = VK_NULL_HANDLE;
  return false;
}

bool qd_wait(bool on_b, VkFence f) {
  if (on_b) return b_wait_fence(f, VK_NULL_HANDLE, nullptr, false) == VK_SUCCESS;
  return g.A.wait_fences && g.A.wait_fences(devA(), 1, &f, VK_TRUE, split_wait_ns()) == VK_SUCCESS;
}

bool qd_cb_fence(bool on_b, VkCommandBuffer *cb, VkFence *fen) {
  if (*cb && *fen) return true;
  if (!split_ensure_pool(on_b)) return false;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = on_b ? g.split_pool_b : g.split_pool_a;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (!*cb && d.alloc_cb(dev, &ai, cb) != VK_SUCCESS) {
    *cb = VK_NULL_HANDLE;
    return false;
  }
  if (!*fen && d.create_fence(dev, &fi, nullptr, fen) != VK_SUCCESS) {
    *fen = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

bool qd_begin(bool on_b, VkCommandBuffer cb, VkFence fen) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (!d.reset_fences || !d.reset_cb || !d.begin_cb || !d.end_cb || !d.cmd_barrier || !d.cmd_copy_img) return false;
  if (d.reset_fences(dev, 1, &fen) != VK_SUCCESS || d.reset_cb(cb, 0) != VK_SUCCESS) return false;
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  return d.begin_cb(cb, &bi) == VK_SUCCESS;
}

// 跟著擷取環的那一部分。呼叫前用到它的工作要都做完
void qd_card_drop_target(QdDev::Card &k, bool on_b, VkDevice dev) {
  Disp &d = own_disp(on_b);
  for (VkPipeline &x : k.pipe) {
    if (x && d.destroy_pipe) d.destroy_pipe(dev, x, nullptr);
    x = VK_NULL_HANDLE;
  }
  if (k.fb && d.destroy_fb) d.destroy_fb(dev, k.fb, nullptr);
  if (k.comp_view && d.destroy_view) d.destroy_view(dev, k.comp_view, nullptr);
  if (k.comp && d.destroy_image) d.destroy_image(dev, k.comp, nullptr);
  if (k.comp_mem && d.free_mem) d.free_mem(dev, k.comp_mem, nullptr);
  if (k.rp && d.destroy_rp) d.destroy_rp(dev, k.rp, nullptr);
  k.fb = VK_NULL_HANDLE, k.comp_view = VK_NULL_HANDLE, k.comp = VK_NULL_HANDLE, k.comp_mem = VK_NULL_HANDLE, k.rp = VK_NULL_HANDLE;
  k.w = k.h = 0, k.fmt = VK_FORMAT_UNDEFINED;
}

// 失敗時已經建好的留著，下次接著建（qd_drop 會放）
bool qd_card(QdDev &p, bool on_b) {
  QdDev::Card &k = p.card[on_b];
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  const auto made = [](VkResult r, auto &h) {
    if (r != VK_SUCCESS) h = VK_NULL_HANDLE;
    return r == VK_SUCCESS;
  };
  if (!k.ready) {
    if (!d.create_sampler || !d.create_dsl || !d.create_playout || !d.create_shader || !d.create_dpool || !d.alloc_sets || !d.update_sets || !d.create_rp || !d.create_fb || !d.create_gp ||
        !d.cmd_begin_rp || !d.cmd_end_rp || !d.cmd_bind_pipe || !d.cmd_bind_sets || !d.cmd_push || !d.cmd_vp || !d.cmd_scissor || !d.cmd_draw)
      return false;
    VkSamplerCreateInfo sci {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (!k.sampler && !made(d.create_sampler(dev, &sci, nullptr, &k.sampler), k.sampler)) return false;
    VkDescriptorSetLayoutBinding b {};
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dci {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = 1;
    dci.pBindings = &b;
    if (!k.dsl && !made(d.create_dsl(dev, &dci, nullptr, &k.dsl), k.dsl)) return false;
    const VkPushConstantRange pcr {VK_SHADER_STAGE_VERTEX_BIT, 0, 80};
    VkPipelineLayoutCreateInfo pli {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &k.dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (!k.pl && !made(d.create_playout(dev, &pli, nullptr, &k.pl), k.pl)) return false;
    VkShaderModuleCreateInfo smi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kQdVertSpv);
    smi.pCode = kQdVertSpv;
    if (!k.vs && !made(d.create_shader(dev, &smi, nullptr, &k.vs), k.vs)) return false;
    smi.codeSize = sizeof(kQdFragSpv);
    smi.pCode = kQdFragSpv;
    if (!k.fs && !made(d.create_shader(dev, &smi, nullptr, &k.fs), k.fs)) return false;
    constexpr uint32_t kSets = 2 * 3 * (1 + xq::kMaxQuads);
    const VkDescriptorPoolSize ps {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSets};
    VkDescriptorPoolCreateInfo pci {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = kSets;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &ps;
    if (!k.pool && !made(d.create_dpool(dev, &pci, nullptr, &k.pool), k.pool)) return false;
    k.ready = true;
  }
  if (k.fb && k.w == g.cap_w && k.h == g.cap_h && k.fmt == g.cap_fmt) return true;
  for (auto &je : p.job[on_b])
    for (auto &j : je)
      if (j.busy && !qd_wait(on_b, j.fen)) return false;  // 擷取環換尺寸時才會走到，這時都已經做完了
  qd_card_drop_target(k, on_b, dev);
  k.w = g.cap_w, k.h = g.cap_h, k.fmt = g.cap_fmt;
  VkAttachmentDescription att {};
  att.format = k.fmt;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // 第一個 draw 蓋滿整張
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  const VkAttachmentReference ref {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub {};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  VkRenderPassCreateInfo rci {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rci.attachmentCount = 1;
  rci.pAttachments = &att;
  rci.subpassCount = 1;
  rci.pSubpasses = &sub;
  bool ok = made(d.create_rp(dev, &rci, nullptr, &k.rp), k.rp) &&
            qd_make_image(on_b, k.w, k.h, k.fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &k.comp, &k.comp_mem);
  if (ok) {
    k.comp_view = qd_view(on_b, k.comp, k.fmt, 0);
    VkFramebufferCreateInfo fci {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = k.rp;
    fci.attachmentCount = 1;
    fci.pAttachments = &k.comp_view;
    fci.width = k.w;
    fci.height = k.h;
    fci.layers = 1;
    ok = k.comp_view && made(d.create_fb(dev, &fci, nullptr, &k.fb), k.fb);
  }
  if (!ok) qd_card_drop_target(k, on_b, dev);
  return ok;
}

bool qd_pipe(QdDev &p, bool on_b, uint32_t mode) {
  QdDev::Card &k = p.card[on_b];
  if (k.pipe[mode]) return true;
  const xq::PipeBlend pb = xq::pipe_blend(mode);
  const VkSpecializationMapEntry sme {0, 0, sizeof(pb.frag_alpha)};
  const VkSpecializationInfo spec {1, &sme, sizeof(pb.frag_alpha), &pb.frag_alpha};
  VkPipelineShaderStageCreateInfo st[2] {};
  st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  st[0].module = k.vs;
  st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  st[1].module = k.fs;
  st[1].pSpecializationInfo = &spec;
  st[0].pName = st[1].pName = "main";
  VkPipelineVertexInputStateCreateInfo vi {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  VkPipelineViewportStateCreateInfo vps {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vps.viewportCount = vps.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo ms {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineColorBlendAttachmentState ba {};
  ba.blendEnable = pb.enable ? VK_TRUE : VK_FALSE;
  ba.srcColorBlendFactor = (VkBlendFactor) pb.src;
  ba.dstColorBlendFactor = (VkBlendFactor) pb.dst;
  ba.srcAlphaBlendFactor = (VkBlendFactor) pb.src_a;
  ba.dstAlphaBlendFactor = (VkBlendFactor) pb.dst_a;
  ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo cbs {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cbs.attachmentCount = 1;
  cbs.pAttachments = &ba;
  const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dyn;
  VkGraphicsPipelineCreateInfo gp {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  gp.stageCount = 2;
  gp.pStages = st;
  gp.pVertexInputState = &vi;
  gp.pInputAssemblyState = &ia;
  gp.pViewportState = &vps;
  gp.pRasterizationState = &rs;
  gp.pMultisampleState = &ms;
  gp.pColorBlendState = &cbs;
  gp.pDynamicState = &ds;
  gp.layout = k.pl;
  gp.renderPass = k.rp;
  if (own_disp(on_b).create_gp(on_b ? g.dev_b : devA(), VK_NULL_HANDLE, 1, &gp, nullptr, &k.pipe[mode]) == VK_SUCCESS) return true;
  k.pipe[mode] = VK_NULL_HANDLE;
  return false;
}

void qd_job_views_drop(QdDev::Job &j, bool on_b, VkDevice dev) {
  Disp &d = own_disp(on_b);
  for (VkImageView &v : j.view) {
    if (v && d.destroy_view) d.destroy_view(dev, v, nullptr);
    v = VK_NULL_HANDLE;
  }
  j.n = 0;
}

// 這一眼這一格的 command buffer、fence、descriptor set。上一次用它的那一筆要先做完（這一格還得回來就表示做完了，正常不會真的等）
bool qd_job(QdDev &p, QdDev::Job &j, bool on_b) {
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  if (j.busy && !qd_wait(on_b, j.fen)) return false;
  j.busy = false;
  qd_job_views_drop(j, on_b, dev);
  if (!qd_cb_fence(on_b, &j.cb, &j.fen)) return false;
  if (j.set[0]) return true;
  VkDescriptorSetLayout l[1 + xq::kMaxQuads];
  std::fill(std::begin(l), std::end(l), p.card[on_b].dsl);
  VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = p.card[on_b].pool;
  ai.descriptorSetCount = 1 + xq::kMaxQuads;
  ai.pSetLayouts = l;
  if (d.alloc_sets(dev, &ai, j.set) == VK_SUCCESS) return true;
  for (VkDescriptorSet &x : j.set) x = VK_NULL_HANDLE;
  return false;
}

// ---------------------------------------------------------------- 複本（第一張卡 → 主機記憶體 → 第二張卡）

void qd_snap_free(QdDev::Snap &s, bool on_b, VkDevice dev) {
  Disp &d = own_disp(on_b);
  const VkCommandPool pool = on_b ? g.split_pool_b : g.split_pool_a;
  for (auto &c : s.copy) {
    ShrBuf &x = c.buf[on_b];
    if (c.img[on_b] && d.destroy_image) d.destroy_image(dev, c.img[on_b], nullptr);
    if (c.mem[on_b] && d.free_mem) d.free_mem(dev, c.mem[on_b], nullptr);
    if (x.ptr && d.unmap_mem) d.unmap_mem(dev, x.mem);
    if (x.buf && d.destroy_buffer) d.destroy_buffer(dev, x.buf, nullptr);
    if (x.mem && d.free_mem) d.free_mem(dev, x.mem, nullptr);
    if (c.cb[on_b] && pool && d.free_cb) d.free_cb(dev, pool, 1, &c.cb[on_b]);
    if (c.fen[on_b] && d.destroy_fence) d.destroy_fence(dev, c.fen[on_b], nullptr);
    x = {};
    c.img[on_b] = VK_NULL_HANDLE, c.mem[on_b] = VK_NULL_HANDLE, c.cb[on_b] = VK_NULL_HANDLE, c.fen[on_b] = VK_NULL_HANDLE;
    c.busy[on_b] = false;
  }
}

bool qd_fence_done(bool on_b, QdDev::Copy &c) {
  if (!c.busy[on_b]) return true;
  Disp &d = own_disp(on_b);
  if (!d.fence_status || d.fence_status(on_b ? g.dev_b : devA(), c.fen[on_b]) != VK_SUCCESS) return false;
  c.busy[on_b] = false;
  return true;
}

bool qd_copy_make(QdDev::Snap &s, QdDev::Copy &c) {
  for (int b = 0; b < 2; b++) {
    if (!c.img[b] && !qd_make_image(b, s.w, s.h, qd_view_fmt(s.fmt), VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &c.img[b], &c.mem[b])) return false;
    if (!c.buf[b].buf && !shr_buf_make(b, c.buf[b], s.bytes)) return false;
    if (!qd_cb_fence(b, &c.cb[b], &c.fen[b])) return false;
  }
  return true;
}

// 第一張卡：應用程式的影像 → 它自己的複本＋主機記憶體
bool qd_copy_read(QdDev &p, QdDev::Snap &s, QdDev::Copy &c, const xq::Quad &q) {
  Disp &d = g.A;
  if (!d.cmd_i2b || !qd_begin(false, c.cb[0], c.fen[0])) return false;
  const VkImage src = as_h<VkImage>(q.image);
  const VkImageLayout lay = (VkImageLayout) q.layout;
  VkCommandBuffer cb = c.cb[0];
  qd_barrier(d, cb, src, q.array_index, lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  qd_barrier(d, cb, c.img[0], 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
  VkImageCopy ic {};
  ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, q.array_index, 1};
  ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  ic.extent = {s.w, s.h, 1};
  d.cmd_copy_img(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
  VkBufferImageCopy bc {};
  bc.imageSubresource = ic.srcSubresource;
  bc.imageExtent = ic.extent;
  d.cmd_i2b(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.buf[0].buf, 1, &bc);
  VkMemoryBarrier mb {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  d.cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  qd_barrier(d, cb, c.img[0], 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  qd_barrier(d, cb, src, q.array_index, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, lay, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  if (d.end_cb(cb) != VK_SUCCESS || s1_submit_one(false, p.hold.queue, cb, c.fen[0]) != VK_SUCCESS) return false;
  c.busy[0] = true;
  c.st = QdDev::Copy::Reading;
  c.content = q.content;
  c.src = q.image;
  c.moved = 0;
  return true;
}

// 第二張卡：主機記憶體 → 它的複本。之後畫平面層的那一筆排在同一條 queue 後面，不用等它做完
bool qd_copy_write(QdDev &p, QdDev::Snap &s, QdDev::Copy &c) {
  Disp &d = own_disp(true);
  if (!d.cmd_b2i || !qd_begin(true, c.cb[1], c.fen[1])) return false;
  VkCommandBuffer cb = c.cb[1];
  qd_barrier(d, cb, c.img[1], 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
  VkBufferImageCopy bc {};
  bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  bc.imageExtent = {s.w, s.h, 1};
  d.cmd_b2i(cb, c.buf[1].buf, c.img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
  qd_barrier(d, cb, c.img[1], 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  if (d.end_cb(cb) != VK_SUCCESS || s1_submit_one(true, s1b_queue_b(p.hold.queue), cb, c.fen[1]) != VK_SUCCESS) return false;
  c.busy[1] = true;
  return true;
}

void qd_snap_trim(QdDev &p, uint64_t max_age);

// 這個平面層的複本：往前推一步，回現在可以用的那一份（兩張卡同一個版本）；還沒有＝nullptr
QdDev::Copy *qd_snap(QdDev &p, const xq::Quad &q, const Img &im, const char *reason, const char **why) {
  using Copy = QdDev::Copy;
  const int bpp = bpp_of_format(im.format);
  if (bpp <= 0 || !(im.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
    *why = "cannot be copied to the second GPU";
    return nullptr;
  }
  *why = "copy for the second GPU not ready yet";
  QdDev::Snap *s = nullptr;
  for (auto &x : p.snaps)
    if (x.source == q.source && x.array == q.array_index && x.w == im.w && x.h == im.h && x.fmt == im.format) s = &x;
  if (!s) {
    if (p.snaps.size() >= kQdSnaps) qd_snap_trim(p, 30);  // 換了場景或重開場次：舊的 swapchain 不再出現，讓位給新的
    if (p.snaps.size() >= kQdSnaps) {
      *why = "too many copied quad layers";
      return nullptr;
    }
    s = &p.snaps.emplace_back();
    s->source = q.source, s->array = q.array_index, s->w = im.w, s->h = im.h, s->fmt = im.format;
    s->bytes = (VkDeviceSize) im.w * im.h * (uint32_t) bpp;
    logfmt("[VIPLE-DUAL-QUAD] quad layer %llu (%ux%u fmt=%d) is copied from the first GPU: %s", (unsigned long long) q.source, im.w, im.h, (int) im.format, reason);
  }
  if (s->used == p.ends) return s->cur >= 0 ? &s->copy[s->cur] : nullptr;  // 同一幀用了兩次
  s->used = p.ends;
  bool moving = false;
  for (int k = 0; k < 2; k++) {
    Copy &c = s->copy[k];
    if (c.st == Copy::Reading && qd_fence_done(false, c)) c.st = Copy::Moving;
    if (c.st == Copy::Moving) {
      const VkDeviceSize n = std::min(p.budget, s->bytes - c.moved);
      memcpy((char *) c.buf[1].ptr + c.moved, (const char *) c.buf[0].ptr + c.moved, (size_t) n);
      c.moved += n, p.budget -= n;
      if (c.moved == s->bytes) {
        if (qd_copy_write(p, *s, c)) c.st = Copy::Ready, s->cur = k, p.n_copy++;
        else c.st = Copy::Empty;
      }
    }
    moving = moving || c.st == Copy::Reading || c.st == Copy::Moving;
  }
  if (!moving && now_ns() >= p.copy_retry_at && (s->cur < 0 || s->copy[s->cur].content != q.content)) {
    Copy &c = s->copy[s->cur == 0 ? 1 : 0];
    if (qd_fence_done(false, c) && qd_fence_done(true, c)) {  // 上一輪的上傳還在讀主機那一塊就下一幀再來
      c.st = Copy::Empty;
      if (!qd_copy_make(*s, c) || !qd_copy_read(p, *s, c, q)) {
        p.copy_retry_at = now_ns() + 5000000000ull;
        *why = "no resources for the copy";
      }
    }
  }
  return s->cur >= 0 ? &s->copy[s->cur] : nullptr;
}

// 很久沒用到的複本放掉（兩張卡都做完才放）
void qd_snap_trim(QdDev &p, uint64_t max_age) {
  for (auto it = p.snaps.begin(); it != p.snaps.end();) {
    bool idle = p.ends - it->used > max_age;
    for (auto &c : it->copy) idle = idle && qd_fence_done(false, c) && qd_fence_done(true, c);
    for (int b = 0; idle && b < 2; b++)  // 畫平面層的那一筆也可能還在讀它
      for (auto &je : p.job[b])
        for (auto &j : je)
          if (j.busy && own_disp(b).fence_status && own_disp(b).fence_status(b ? g.dev_b : devA(), j.fen) != VK_SUCCESS) idle = false;
    if (!idle) {
      ++it;
      continue;
    }
    qd_snap_free(*it, false, devA());
    qd_snap_free(*it, true, g.dev_b);
    it = p.snaps.erase(it);
  }
}

// ---------------------------------------------------------------- 畫

struct QdUse {
  const xq::Quad *q = nullptr;
  VkImage img[2] {};  // 每張卡
  VkFormat fmt = VK_FORMAT_UNDEFINED;
  uint32_t layer = 0;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;  // UNDEFINED＝複本，本來就在可取樣的 layout
};

// 這個平面層每張卡用哪一張影像。回 false＝畫不了（兩眼都略過）
bool qd_resolve(QdDev &p, const xq::Quad &q, QdUse &u, const char **why) {
  auto it = g.images.find(q.image);
  if (it == g.images.end() || q.array_index >= it->second.layers) {
    *why = "picture unknown to the layer";
    return false;
  }
  Img &im = it->second;
  const bool need_b = (q.eyes & 2) && cap_on_b(1);
  xq::Mirror m {};
  m.external = im.ext || im.proxy;
  if (!g.split_off) {  // 分眼停掉之後第一張卡什麼都畫，標記是舊的
    const bool part = !im.rects.empty() || im.dirty;  // 只有一部分在第一張卡上是對的
    m.one_eye = im.mp_tag == 1 || im.mvs_eye == 1;
    m.right_only = im.mp_tag == 2 || im.mp_tag == 4 || part || (im.mvs_eye == 1 && q.array_index != 0);
  }
  m.layers = im.layers, m.depth = im.depth, m.samples = im.samples;
  m.sampled = (im.usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
  if (need_b && im.vs == 1 && !m.right_only) {
    // 第二張卡上延後配置的：只記下「第二張卡要用」，等應用程式下一次畫它（vs_rp_need）或拷進它（vs_xfer0）時才配置，那裡會一併補 layout 的 barrier。
    // 不在這裡配：沒有 command buffer 可以補 barrier，影像會停在 UNDEFINED；延後的 clear 也會被丟掉。這一幀先用複本
    if (im.vs_spec && !im.vs_need) g_vs.revoke++;
    im.vs_need = true;
  }
  m.lazy = im.vs == 1, m.exists = im.b != VK_NULL_HANDLE, m.stale = im.b_old;
  const char *reason = "";
  const xq::Source src = xq::source_of(m, &reason);
  if (src == xq::Source::None) {
    *why = reason;
    return false;
  }
  u.q = &q;
  u.fmt = qd_view_fmt(im.format);
  for (int b = 0; b < (need_b ? 2 : 1); b++)
    if (!(mp_format_opt_features(b, u.fmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
      *why = "format cannot be sampled";
      return false;
    }
  if (!need_b || src == xq::Source::Both) {
    u.img[0] = as_h<VkImage>(q.image);
    u.img[1] = im.b;
    u.layer = q.array_index;
    u.layout = (VkImageLayout) q.layout;
    return true;
  }
  const QdDev::Copy *c = qd_snap(p, q, im, reason, why);
  if (!c) return false;
  u.img[0] = c->img[0], u.img[1] = c->img[1];
  return true;
}

bool qd_record(QdDev &p, QdDev::Job &j, int e, bool on_b, uint32_t slot, const std::vector<QdUse> &uses) {
  QdDev::Card &k = p.card[on_b];
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  const VkImage ring = g.cap_img[e][slot];
  std::vector<const QdUse *> us;
  for (const QdUse &u : uses)
    if (u.q->eyes & (1u << e)) us.push_back(&u);
  // view、descriptor、pipeline 先全部備好才錄
  VkDescriptorImageInfo ii[1 + xq::kMaxQuads];
  VkWriteDescriptorSet wr[1 + xq::kMaxQuads];
  for (size_t i = 0; i <= us.size(); i++) {
    j.view[i] = i ? qd_view(on_b, us[i - 1]->img[on_b], us[i - 1]->fmt, us[i - 1]->layer) : qd_view(on_b, ring, g.cap_fmt, 0);
    if (!j.view[i]) return false;
    ii[i] = {k.sampler, j.view[i], i ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
    wr[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr[i].dstSet = j.set[i];
    wr[i].descriptorCount = 1;
    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr[i].pImageInfo = &ii[i];
  }
  d.update_sets(dev, (uint32_t) us.size() + 1, wr, 0, nullptr);
  if (!qd_pipe(p, on_b, 0)) return false;
  for (const QdUse *u : us)
    if (!qd_pipe(p, on_b, u->q->pipe)) return false;
  if (!qd_begin(on_b, j.cb, j.fen)) return false;
  VkCommandBuffer cb = j.cb;
  auto quad_barriers = [&](bool in) {
    for (size_t i = 0; i < us.size(); i++) {
      const QdUse &u = *us[i];
      bool skip = u.layout == VK_IMAGE_LAYOUT_UNDEFINED;
      for (size_t n = 0; n < i; n++) skip = skip || (us[n]->img[on_b] == u.img[on_b] && us[n]->layer == u.layer);
      if (skip) continue;
      if (in) qd_barrier(d, cb, u.img[on_b], u.layer, u.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      else qd_barrier(d, cb, u.img[on_b], u.layer, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, u.layout, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
  };
  quad_barriers(true);
  qd_barrier(d, cb, ring, 0, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  // 合成圖每一筆都重用（停分眼之後兩眼也共用第一張卡的）：上一筆的複製讀完才可以再畫
  qd_barrier(d, cb, k.comp, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  VkRenderPassBeginInfo rbi {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = k.rp;
  rbi.framebuffer = k.fb;
  rbi.renderArea = {{0, 0}, {k.w, k.h}};
  d.cmd_begin_rp(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  const VkViewport vp {0.0f, 0.0f, (float) k.w, (float) k.h, 0.0f, 1.0f};
  d.cmd_vp(cb, 0, 1, &vp);
  d.cmd_scissor(cb, 0, 1, &rbi.renderArea);
  auto draw = [&](uint32_t pipe, VkDescriptorSet set, const float mvp[16], const float uv[4]) {
    float pc[20];
    memcpy(pc, mvp, 64);
    memcpy(pc + 16, uv, 16);
    d.cmd_bind_pipe(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, k.pipe[pipe]);
    d.cmd_bind_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, k.pl, 0, 1, &set, 0, nullptr);
    d.cmd_push(cb, k.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
    d.cmd_draw(cb, 4, 1, 0, 0);
  };
  draw(0, j.set[0], xq::kFullMvp, xq::kFullUv);  // 眼圖原樣（像素對像素，線性取樣取到的就是那一點）
  for (size_t i = 0; i < us.size(); i++) draw(us[i]->q->pipe, j.set[i + 1], us[i]->q->mvp[e], us[i]->q->uv);
  d.cmd_end_rp(cb);
  quad_barriers(false);
  qd_barrier(d, cb, k.comp, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  qd_barrier(d, cb, ring, 0, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
  VkImageCopy ic {};
  ic.srcSubresource = ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  ic.extent = {k.w, k.h, 1};
  d.cmd_copy_img(cb, k.comp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ring, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
  qd_barrier(d, cb, ring, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
  if (d.end_cb(cb) != VK_SUCCESS) return false;
  j.n = 0;
  for (const QdUse *u : us) j.img[j.n++] = u->q->image;
  return true;
}

// 兩張卡都備好、錄好才送。留著的那一對一定會在這裡交出去
xq::Status qd_draw(QdDev &p, const xq::Frame &f, const char **why) {
  const auto h = p.hold;
  bool skipped = false;
  std::vector<QdUse> uses;
  auto give_up = [&](const char *w) {
    *why = w;
    qd_publish(p, nullptr);
    return xq::Status::NotDrawn;
  };
  if (h.on_b[1] && b_unused()) return give_up("second GPU unavailable");
  if (h.on_b[1] != cap_on_b(1)) return give_up("right eye just moved to the first GPU");
  if (f.queue && f.queue != K(h.queue)) return give_up("the eyes were copied on another queue");
  if (now_ns() < p.retry_at) return give_up("waiting to retry after failing to prepare");
  for (uint32_t i = 0; i < f.count; i++) {
    const xq::Quad &q = f.quads[i];
    QdUse u;
    if (!(q.eyes & 3) || q.pipe >= xq::kPipes) continue;
    if (qd_resolve(p, q, u, why)) uses.push_back(u);
    else skipped = true;
  }
  if (uses.empty()) return give_up(*why);
  QdDev::Job *job[2] {};
  for (int e = 0; e < 2; e++) {
    bool any = false;
    for (const QdUse &u : uses) any = any || (u.q->eyes & (1u << e));
    if (!any) continue;
    const bool on_b = h.on_b[e];
    job[e] = &p.job[on_b][e][h.slot];
    if (!qd_card(p, on_b) || !qd_job(p, *job[e], on_b) || !qd_record(p, *job[e], e, on_b, h.slot, uses)) {
      p.retry_at = now_ns() + 5000000000ull;
      return give_up(on_b ? "cannot prepare drawing on the second GPU" : "cannot prepare drawing on the first GPU");
    }
  }
  VkFence fen[2] {};
  for (int e = 0; e < 2; e++) {
    if (!job[e]) continue;
    const bool on_b = h.on_b[e];
    if (s1_submit_one(on_b, on_b ? s1b_queue_b(h.queue) : h.queue, job[e]->cb, job[e]->fen) != VK_SUCCESS) {
      *why = on_b ? "submit failed on the second GPU" : "submit failed on the first GPU";
      qd_publish(p, fen, fen[0] != VK_NULL_HANDLE);  // 左眼已經畫上去了、右眼沒有：整對不送
      return xq::Status::NotDrawn;
    }
    job[e]->busy = true;
    fen[e] = job[e]->fen;
  }
  qd_publish(p, fen);
  return skipped ? xq::Status::Partial : xq::Status::Drawn;
}

void qd_note(QdDev &p, xq::Status st, const char *why, uint64_t tick, uint32_t count) {
  const uint64_t now = now_ns();
  const bool drawn = st == xq::Status::Drawn || st == xq::Status::Partial;
  if (drawn && std::exchange(p.first, false))
    logfmt("[VIPLE-DUAL-QUAD] quad layers drawn into both eyes: tick=%llu quads=%u right eye on the %s GPU", (unsigned long long) tick, count, cap_on_b(1) ? "second" : "first");
  // 原因變了才印，同一個原因最多 10 秒一次
  if (why[0] && st != xq::Status::Drawn && p.why_logs < 60 && (p.last_why != why || now - p.why_at >= 10000000000ull)) {
    p.last_why = why, p.why_at = now, p.why_logs++;
    logfmt("[VIPLE-DUAL-QUAD] %s in both eyes: %s (tick=%llu quads=%u)", st == xq::Status::Partial ? "some quad layers left out" : "quad layers not drawn", why, (unsigned long long) tick, count);
  }
  if (!p.stat_at) p.stat_at = now;
  if (now - p.stat_at < 60000000000ull) return;
  p.stat_at = now;
  const uint64_t n = p.n_drawn + p.n_partial + p.n_not;
  logfmt("[VIPLE-DUAL-QUAD] 60s: drawn=%llu partly=%llu not-drawn=%llu missed=%llu copies=%llu cpu=%.2fms/frame last-problem=%s", (unsigned long long) p.n_drawn, (unsigned long long) p.n_partial,
    (unsigned long long) p.n_not, (unsigned long long) p.n_missed, (unsigned long long) p.n_copy, n ? (double) p.cpu_ns / 1e6 / (double) n : 0.0, p.last_why.empty() ? "none" : p.last_why.c_str());
  p.n_drawn = p.n_partial = p.n_not = p.n_missed = p.n_copy = p.cpu_ns = 0;
}

// runtime 在 xrEndFrame 叫的（viple_dualgpu_xr_quads）。拿著 g.mu
xq::Status qd_end_frame(const xq::Frame &f) {
  if (!g.out_local || g_mp.mode != 1 || !g.dev_b) return xq::Status::Inactive;
  if (!g.qd) {
    if (!f.count) return xq::Status::Released;
    g.qd = new QdDev;
    const char *e = vcfg("VIPLE_MIRROR_QUADS");  // 預設開；server 下發的遊戲設定可以單獨關掉
    g.qd->off = e && name_is(e, "0");
    if (g.qd->off) logf("[VIPLE-DUAL-QUAD] quad layers not drawn: turned off by VIPLE_MIRROR_QUADS");
  }
  QdDev &p = *g.qd;
  if (p.off) return xq::Status::Off;
  const uint64_t t0 = now_ns();
  p.ends++;
  p.budget = kQdCopyPerFrame;
  p.gate.end(f.tick, f.count);
  const bool hit = p.hold.on && p.hold.tick == f.tick;
  if (!hit || !f.count) qd_release();
  if (!f.count) return xq::Status::Released;
  if (p.gate.matched(hit)) {
    if (p.pause_logs++ < 20) logfmt("[VIPLE-DUAL-QUAD] %u frames in a row without a capture to draw into: quad layers pause for 10 s", xq::HoldGate::kMissMax);
    return xq::Status::Backoff;
  }
  if (!hit) {
    p.n_missed++;
    return xq::Status::Missed;
  }
  const char *why = "";
  const xq::Status st = qd_draw(p, f, &why);
  (st == xq::Status::Drawn ? p.n_drawn : st == xq::Status::Partial ? p.n_partial : p.n_not)++;
  if (!b_unused() && p.ends % 128 == 0) qd_snap_trim(p, 900);
  p.cpu_ns += now_ns() - t0;
  qd_note(p, st, why, f.tick, f.count);
  return st;
}

// ---------------------------------------------------------------- 收場

// 應用程式要銷毀這張影像：還在讀它的那幾筆先做完（第二張卡的這幾筆不在 s1b_subs 裡，s1b_defer 等不到）
void qd_image_gone(uint64_t key) {
  if (!g.qd) return;
  for (int b = 0; b < 2; b++) {
    if (b && b_unused()) continue;
    for (auto &je : g.qd->job[b])
      for (auto &j : je)
        if (j.busy && std::find(j.img, j.img + j.n, key) != j.img + j.n && qd_wait(b, j.fen)) j.busy = false;
  }
  for (auto &s : g.qd->snaps)
    for (auto &c : s.copy)
      if (c.busy[0] && c.src == key) qd_wait(false, c.fen[0]);
}

// 關裝置：放掉這張卡上的東西。背景執行緒已經停了
void qd_drop(bool on_b, VkDevice dev) {
  if (!g.qd) return;
  QdDev &p = *g.qd;
  p.hold.on = false;
  Disp &d = own_disp(on_b);
  const VkCommandPool pool = on_b ? g.split_pool_b : g.split_pool_a;
  auto wait = [&](bool busy, VkFence f) {
    if (busy && f && d.wait_fences) d.wait_fences(dev, 1, &f, VK_TRUE, split_wait_ns());
  };
  for (auto &je : p.job[on_b])
    for (auto &j : je) {
      wait(j.busy, j.fen);
      qd_job_views_drop(j, on_b, dev);
      if (j.cb && pool && d.free_cb) d.free_cb(dev, pool, 1, &j.cb);
      if (j.fen && d.destroy_fence) d.destroy_fence(dev, j.fen, nullptr);
      j = {};
    }
  for (auto &s : p.snaps) {
    for (auto &c : s.copy) wait(c.busy[on_b], c.fen[on_b]);
    qd_snap_free(s, on_b, dev);
  }
  QdDev::Card &k = p.card[on_b];
  qd_card_drop_target(k, on_b, dev);
  if (k.pool && d.destroy_dpool) d.destroy_dpool(dev, k.pool, nullptr);
  if (k.fs && d.destroy_shader) d.destroy_shader(dev, k.fs, nullptr);
  if (k.vs && d.destroy_shader) d.destroy_shader(dev, k.vs, nullptr);
  if (k.pl && d.destroy_playout) d.destroy_playout(dev, k.pl, nullptr);
  if (k.dsl && d.destroy_dsl) d.destroy_dsl(dev, k.dsl, nullptr);
  if (k.sampler && d.destroy_sampler) d.destroy_sampler(dev, k.sampler, nullptr);
  k = {};
}

void qd_free() {
  delete g.qd;
  g.qd = nullptr;
}
