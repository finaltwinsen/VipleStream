// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-VERIFY 的實機小程式：不啟動 server、不開遊戲，自己扮「經 DXVK 的 VR 遊戲＋OpenXR runtime＋擷取端」，
// 讓雙卡 layer 走正式場次的多 pass 路徑（mp_present），驗執行中切換核對。畫面只由幀序號決定，每次跑都一樣。
//   --mode mp   每眼一張貼圖，各自複製進兩層 swapchain 的一層
//   --mode taa  同上，之後再混進每眼自己的累積貼圖（歷史緩衝）：分眼時第一張卡沒有右眼的歷史
//   --mode sbs  兩眼並排畫在同一張貼圖（viewport 左右半）
//   --mode mv   一次畫兩眼（multiview）進兩層陣列
//   --mode inst 一次畫兩眼（instancing、vertex shader 寫 gl_Layer）進兩層陣列
//   --mode isr  一次畫兩眼（instancing、ClipDistance）進並排貼圖
//   --mode eye2 同 mp，但每眼一個單層 swapchain（OpenComposite 的做法）
//   --resubmit  畫場景的 command buffer 錄一次、每幀重送，只有複製進 swapchain 的那條每幀重錄（核對湊不出「切換後才錄」的幀）
//   --load N    牆重畫 N 次，把顯示卡吃滿（量核對多花的時間；配 --fps 0）
//   --dark N    前 N 幀全黑（載入畫面）
//   --ref DIR   不經 layer 的參考：把兩層各自讀回存成 t<tick>_A.raw／_B.raw（和 layer 的抽樣傾印同名，直接比）
// occlusion query 的樣本數與每幀的 CPU 時間寫到 --stat FILE。XDG_RUNTIME_DIR 一定要是私人的目錄（dual_verify.sh 會建）。
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "../../../tools/linux_vr/runtime/viple_eye_state.h"
#include "../../../tools/linux_vr/runtime/viple_xr_proto.h"

static const uint32_t scene_vert[] =
#include "scene_vert.h"
  ;
static const uint32_t scene_frag[] =
#include "scene_frag.h"
  ;
static const uint32_t blend_vert[] =
#include "blend_vert.h"
  ;
static const uint32_t blend_frag[] =
#include "blend_frag.h"
  ;
static const uint32_t inst_vert[] =
#include "inst_vert.h"
  ;
static const uint32_t isr_vert[] =
#include "isr_vert.h"
  ;

#define VK(x) \
  do { \
    const VkResult r_ = (x); \
    if (r_ != VK_SUCCESS) { \
      fprintf(stderr, "FAILED %s = %d (line %d)\n", #x, (int) r_, __LINE__); \
      exit(2); \
    } \
  } while (0)

namespace {
  constexpr uint32_t W = 1024, H = 1024, FRAMES = 2;
  constexpr VkFormat FMT = VK_FORMAT_B8G8R8A8_SRGB;
  VkInstance inst;
  VkPhysicalDevice phys;
  VkDevice dev;
  VkQueue queue;
  uint32_t fam = 0;
  std::atomic<bool> quit {false};
  std::atomic<uint32_t> got[2] {};

  double ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
  }

  // 擷取端：收 InitMsg（fd 關掉，不匯入）與 FrameMsg，馬上回 ack
  void receiver(int ls) {
    std::vector<std::pair<int, int>> c;  // fd, 眼別
    while (!quit) {
      std::vector<pollfd> p {{ls, POLLIN, 0}};
      for (auto &x : c) p.push_back({x.first, POLLIN, 0});
      if (poll(p.data(), p.size(), 50) <= 0) continue;
      const size_t had = c.size();
      if (p[0].revents & POLLIN)
        if (int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC); fd >= 0) c.push_back({fd, -1});
      for (size_t i = 0; i < had; i++) {
        if (!(p[i + 1].revents & (POLLIN | POLLHUP))) continue;
        alignas(8) char buf[512];
        alignas(8) char ctl[256];
        iovec iov {buf, sizeof buf};
        msghdr m {};
        m.msg_iov = &iov, m.msg_iovlen = 1, m.msg_control = ctl, m.msg_controllen = sizeof ctl;
        const ssize_t n = recvmsg(c[i].first, &m, MSG_CMSG_CLOEXEC);
        for (cmsghdr *h = CMSG_FIRSTHDR(&m); n > 0 && h; h = CMSG_NXTHDR(&m, h))
          if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS)
            for (size_t k = 0; k < (h->cmsg_len - CMSG_LEN(0)) / sizeof(int); k++) {
              int f;
              memcpy(&f, CMSG_DATA(h) + k * sizeof(int), sizeof f);
              close(f);
            }
        if (n == (ssize_t) sizeof(viple_xr::InitMsg)) c[i].second = (((viple_xr::InitMsg *) buf)->reserved >> 16) & 1;
        else if (n == (ssize_t) sizeof(viple_xr::FrameMsg)) {
          auto *f = (viple_xr::FrameMsg *) buf;
          viple_xr::AckMsg a {f->epoch, f->slot};
          if (c[i].second >= 0) got[c[i].second]++;
          (void) !send(c[i].first, &a, sizeof a, MSG_NOSIGNAL);
        } else if (n <= 0) close(c[i].first), c[i].first = -1;
      }
      std::erase_if(c, [](auto &x) { return x.first < 0; });
    }
    for (auto &x : c) close(x.first);
  }

  uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags need) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & need) == need) return i;
    exit(3);
  }
  struct Img {
    VkImage i;
    VkDeviceMemory m;
    VkImageView v[2], all;
  };
  Img image(uint32_t w, uint32_t h, uint32_t layers) {
    Img r {};
    VkImageCreateInfo c {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    c.imageType = VK_IMAGE_TYPE_2D, c.format = FMT, c.extent = {w, h, 1}, c.mipLevels = 1, c.arrayLayers = layers, c.samples = VK_SAMPLE_COUNT_1_BIT;
    c.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VK(vkCreateImage(dev, &c, nullptr, &r.i));
    VkMemoryRequirements q;
    vkGetImageMemoryRequirements(dev, r.i, &q);
    VkMemoryDedicatedAllocateInfo d {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, r.i, VK_NULL_HANDLE};
    VkMemoryAllocateInfo a {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &d, q.size, mem_type(q.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VK(vkAllocateMemory(dev, &a, nullptr, &r.m));
    VK(vkBindImageMemory(dev, r.i, r.m, 0));
    VkImageViewCreateInfo v {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = r.i, v.format = FMT, v.viewType = VK_IMAGE_VIEW_TYPE_2D;
    for (uint32_t l = 0; l < layers; l++) {
      v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, l, 1};
      VK(vkCreateImageView(dev, &v, nullptr, &r.v[l]));
    }
    v.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VK(vkCreateImageView(dev, &v, nullptr, &r.all));
    return r;
  }
  void drop(Img &r) {
    for (VkImageView v : {r.v[0], r.v[1], r.all})
      if (v) vkDestroyImageView(dev, v, nullptr);
    vkDestroyImage(dev, r.i, nullptr);
    vkFreeMemory(dev, r.m, nullptr);
  }
  void bar(VkCommandBuffer cb, VkImage i, VkImageLayout o, VkImageLayout n) {
    VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = o, b.newLayout = n, b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, b.image = i;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  }
  VkShaderModule shader(const uint32_t *c, size_t n) {
    VkShaderModuleCreateInfo i {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, n, c};
    VkShaderModule m;
    VK(vkCreateShaderModule(dev, &i, nullptr, &m));
    return m;
  }
  VkPipeline pipeline(VkPipelineLayout l, VkShaderModule v, VkShaderModule f, uint32_t view_mask, bool blend) {
    VkPipelineShaderStageCreateInfo st[2] {};
    for (int k = 0; k < 2; k++) st[k].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, st[k].pName = "main", st[k].stage = k ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, st[k].module = k ? f : v;
    VkPipelineVertexInputStateCreateInfo vi {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vp {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rs {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL, rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba {};
    ba.colorWriteMask = 15, ba.blendEnable = blend;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA, ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, ba.alphaBlendOp = VK_BLEND_OP_ADD;
    VkPipelineColorBlendStateCreateInfo cb {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1, cb.pAttachments = &ba, cb.blendConstants[3] = 0.06f;
    const VkDynamicState dy[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dy};
    VkPipelineRenderingCreateInfo rc {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rc.viewMask = view_mask, rc.colorAttachmentCount = 1, rc.pColorAttachmentFormats = &FMT;
    VkGraphicsPipelineCreateInfo g {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rc};
    g.stageCount = 2, g.pStages = st, g.pVertexInputState = &vi, g.pInputAssemblyState = &ia, g.pViewportState = &vp, g.pRasterizationState = &rs, g.pMultisampleState = &ms, g.pColorBlendState = &cb, g.pDynamicState = &ds, g.layout = l;
    VkPipeline p;
    VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &g, nullptr, &p));
    return p;
  }
}  // namespace

int main(int argc, char **argv) {
  std::string mode = "mp", ref, stat;
  int frames = 600, dark = 0, fps = 90, gpu = 0, load = 1;
  bool resubmit = false;
  std::vector<int> ticks;
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    auto next = [&] { return std::string(i + 1 < argc ? argv[++i] : ""); };
    if (a == "--mode") mode = next();
    else if (a == "--frames") frames = atoi(next().c_str());
    else if (a == "--dark") dark = atoi(next().c_str());
    else if (a == "--fps") fps = atoi(next().c_str());
    else if (a == "--load") load = std::max(1, atoi(next().c_str()));
    else if (a == "--gpu") gpu = atoi(next().c_str());
    else if (a == "--ref") ref = next();
    else if (a == "--stat") stat = next();
    else if (a == "--resubmit") resubmit = true;
  }
  if (const char *t = getenv("VIPLE_MIRROR_DUMP_TICKS"))
    for (const char *p = t; *p;) {
      char *e;
      ticks.push_back((int) strtol(p, &e, 10));
      p = *e ? e + 1 : e;
    }
  const bool isr = mode == "isr", inst_l = mode == "inst", eye2 = mode == "eye2";
  const bool sbs = mode == "sbs" || isr, mv = mode == "mv" || inst_l, taa = mode == "taa";  // mv：兩眼在同一張兩層陣列

  // ── runtime 與擷取端的替身（都在私人的 XDG_RUNTIME_DIR 裡）
  const char *xdg = getenv("XDG_RUNTIME_DIR");
  if (!xdg || !strstr(xdg, "viple-dual-verify")) return fprintf(stderr, "XDG_RUNTIME_DIR must be the private directory made by dual_verify.sh\n"), 2;
  const std::string dir = std::string(xdg) + "/viple-vr";
  mkdir(dir.c_str(), 0700);
  const int ef = open((dir + "/eye_state").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (ef < 0 || ftruncate(ef, sizeof(VipleEyeState))) return 2;
  auto *eye = (VipleEyeState *) mmap(nullptr, sizeof(VipleEyeState), PROT_READ | PROT_WRITE, MAP_SHARED, ef, 0);
  if (eye == MAP_FAILED) return 2;
  eye->active_eye = -1;
  eye->magic = kVipleEyeMagic;
  int ls = -1;
  std::thread rx;
  if (ref.empty()) {
    ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un ad {};
    ad.sun_family = AF_UNIX;
    snprintf(ad.sun_path, sizeof ad.sun_path, "%s/%s", dir.c_str(), viple_xr::kSocketName);
    unlink(ad.sun_path);
    if (bind(ls, (sockaddr *) &ad, sizeof ad) || listen(ls, 4)) return perror("capture socket"), 2;
    rx = std::thread(receiver, ls);
  }

  // ── Vulkan
  VkApplicationInfo ai {VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_3, ai.pEngineName = "DXVK", ai.pApplicationName = "viple_dual_verify";  // layer 只替 DXVK 的裝置建第二張卡
  VkInstanceCreateInfo ic {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ic.pApplicationInfo = &ai;
  VK(vkCreateInstance(&ic, nullptr, &inst));
  uint32_t n = 8;
  VkPhysicalDevice pd[8];
  vkEnumeratePhysicalDevices(inst, &n, pd);
  std::vector<VkPhysicalDevice> nv;
  for (uint32_t i = 0; i < n; i++) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(pd[i], &p);
    if (p.vendorID == 0x10de) nv.push_back(pd[i]);
  }
  if ((int) nv.size() <= gpu) return fprintf(stderr, "not enough NVIDIA GPUs\n"), 77;
  phys = nv[(size_t) gpu];
  VkPhysicalDeviceVulkan13Features f13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  f13.dynamicRendering = f13.synchronization2 = VK_TRUE;
  VkPhysicalDeviceVulkan12Features f12 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
  f12.timelineSemaphore = f12.hostQueryReset = f12.shaderOutputLayer = VK_TRUE;
  VkPhysicalDeviceVulkan11Features f11 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
  f11.multiview = VK_TRUE;
  VkPhysicalDeviceFeatures2 f2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
  f2.features.occlusionQueryPrecise = f2.features.shaderClipDistance = VK_TRUE;
  const float prio = 1;
  VkDeviceQueueCreateInfo qi {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, fam, 1, &prio};
  VkDeviceCreateInfo dc {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
  dc.queueCreateInfoCount = 1, dc.pQueueCreateInfos = &qi;
  const char *ext[] = {"VK_KHR_external_memory_fd"};  // layer 匯出擷取環要用（遊戲是 runtime 要求開的）
  dc.enabledExtensionCount = 1, dc.ppEnabledExtensionNames = ext;
  VK(vkCreateDevice(phys, &dc, nullptr, &dev));
  vkGetDeviceQueue(dev, fam, 0, &queue);

  Img sc[6] {}, tex[FRAMES][2] {}, acc[2] {};  // eye2：前三張左眼、後三張右眼
  for (int i = 0; i < (eye2 ? 6 : 3); i++) sc[i] = image(W, H, eye2 ? 1 : 2);
  for (auto &t : tex)
    for (int e = 0; e < (sbs || mv ? 1 : 2); e++) t[e] = image(sbs ? W * 2 : W, H, mv ? 2 : 1);
  if (taa)
    for (auto &a : acc) a = image(W, H, 1);
  eye->pid = (uint32_t) getpid();
  eye->sc_count = eye2 ? 6 : 3;
  for (uint32_t i = 0; i < eye->sc_count; i++) eye->sc_image[i] = eye->proj_image[i] = (uint64_t) sc[i].i, eye->proj_eye[i] = (int8_t) (i / 3);
  eye->proj_count = eye->sc_count;
  eye->sc_width = W, eye->sc_height = H, eye->sc_layers = eye2 ? 1 : 2, eye->sc_format = FMT, eye->color_swapchains = 1;
  __atomic_store_n(&eye->flags, kVipleEyeFlagImages | kVipleEyeFlagLayerCapture | (eye2 ? kVipleEyeFlagProj | kVipleEyeFlagProjEye : 0u), __ATOMIC_RELEASE);

  VkSamplerCreateInfo smi {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  VkSampler smp;
  VK(vkCreateSampler(dev, &smi, nullptr, &smp));
  VkDescriptorSetLayoutBinding lb {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo lc {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &lb};
  VkDescriptorSetLayout dl;
  VK(vkCreateDescriptorSetLayout(dev, &lc, nullptr, &dl));
  VkDescriptorPoolSize ps {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, FRAMES * 2};
  VkDescriptorPoolCreateInfo pc {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, FRAMES * 2, 1, &ps};
  VkDescriptorPool dp;
  VK(vkCreateDescriptorPool(dev, &pc, nullptr, &dp));
  VkDescriptorSet set[FRAMES][2] {};
  for (uint32_t k = 0; k < FRAMES && taa; k++)
    for (int e = 0; e < 2; e++) {
      VkDescriptorSetAllocateInfo sa {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dl};
      VK(vkAllocateDescriptorSets(dev, &sa, &set[k][e]));
      VkDescriptorImageInfo ii {smp, tex[k][e].v[0], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set[k][e], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr};
      vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    }
  VkPushConstantRange pr {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
  VkPipelineLayoutCreateInfo plc {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dl, 1, &pr};
  VkPipelineLayout pl;
  VK(vkCreatePipelineLayout(dev, &plc, nullptr, &pl));
  VkShaderModule sm[4] = {inst_l ? shader(inst_vert, sizeof inst_vert) : isr ? shader(isr_vert, sizeof isr_vert) : shader(scene_vert, sizeof scene_vert), shader(scene_frag, sizeof scene_frag), shader(blend_vert, sizeof blend_vert), shader(blend_frag, sizeof blend_frag)};
  VkPipeline scene = pipeline(pl, sm[0], sm[1], mv && !inst_l ? 3 : 0, false), blend = pipeline(pl, sm[2], sm[3], 0, true);

  VkCommandPoolCreateInfo cpi {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
  VkCommandPool pool;
  VK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));
  VkCommandBuffer cbs[FRAMES], pre[FRAMES];
  VkCommandBufferAllocateInfo cai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, FRAMES};
  VK(vkAllocateCommandBuffers(dev, &cai, cbs));
  VK(vkAllocateCommandBuffers(dev, &cai, pre));
  VkFence fen[FRAMES];
  VkFenceCreateInfo fci {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
  for (auto &f : fen) VK(vkCreateFence(dev, &fci, nullptr, &f));
  VkQueryPoolCreateInfo qci {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_OCCLUSION, FRAMES * 2, 0};
  VkQueryPool qp;
  VK(vkCreateQueryPool(dev, &qci, nullptr, &qp));
  VkBuffer rb = VK_NULL_HANDLE;
  VkDeviceMemory rbm = VK_NULL_HANDLE;
  void *rbp = nullptr;
  if (!ref.empty()) {
    VkBufferCreateInfo bc {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size = (VkDeviceSize) W * H * 8, bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateBuffer(dev, &bc, nullptr, &rb));
    VkMemoryRequirements q;
    vkGetBufferMemoryRequirements(dev, rb, &q);
    VkMemoryAllocateInfo a {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, q.size, mem_type(q.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VK(vkAllocateMemory(dev, &a, nullptr, &rbm));
    VK(vkBindBufferMemory(dev, rb, rbm, 0));
    VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, &rbp));
  }

  FILE *sf = stat.empty() ? nullptr : fopen(stat.c_str(), "w");
  long pend[FRAMES] = {-1, -1};
  double worst = 0, sum = 0;
  bool first = true, recorded[FRAMES] {};
  double t_next = ms();
  for (int fr = 0; fr < frames; fr++) {
    const int tick = fr + 1;
    const uint32_t k = (uint32_t) fr % FRAMES;
    VK(vkWaitForFences(dev, 1, &fen[k], VK_TRUE, UINT64_MAX));
    auto read_q = [&](uint32_t s) {
      if (pend[s] < 0 || mv || taa) return;
      uint64_t v[2] {};
      VK(vkGetQueryPoolResults(dev, qp, s * 2, 2, sizeof v, v, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      if (sf) fprintf(sf, "q %ld %llu %llu\n", pend[s], (unsigned long long) v[0], (unsigned long long) v[1]);
      pend[s] = -1;
    };
    read_q(k);
    VK(vkResetFences(dev, 1, &fen[k]));
    if (fps) {
      t_next = std::max(t_next + 1000.0 / fps, ms() - 1000.0 / fps);
      if (const double w = t_next - ms(); w > 0) usleep((useconds_t) (w * 1000));
    }
    __atomic_store_n(&eye->frame_tick, (uint64_t) tick, __ATOMIC_RELEASE);
    const double t0 = ms();
    VkCommandBuffer cb = resubmit ? pre[k] : cbs[k];
    const int show = resubmit ? 1 : tick;  // 重送的畫面不能隨時間變
    const uint32_t si = (uint32_t) fr % 3;
    if (!resubmit || !recorded[k]) {
      VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = resubmit ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      VK(vkBeginCommandBuffer(cb, &bi));
      if (!mv && !taa) vkCmdResetQueryPool(cb, qp, k * 2, 2);
      const int np = sbs || mv ? 1 : 2;
      for (int e = 0; e < np; e++) {
        Img &t = tex[k][e];
        bar(cb, t.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        VkRenderingAttachmentInfo at {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        at.imageView = mv ? t.all : t.v[0], at.imageLayout = VK_IMAGE_LAYOUT_GENERAL, at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = {sbs ? W * 2 : W, H}, ri.layerCount = inst_l ? 2 : 1, ri.viewMask = mv && !inst_l ? 3 : 0, ri.colorAttachmentCount = 1, ri.pColorAttachments = &at;
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, scene);
        if (fr >= dark)
          for (int ob = 0; ob < 13; ob++) {
            const bool query = ob == 7 && !mv && !taa;
            if (query) vkCmdBeginQuery(cb, qp, k * 2 + (uint32_t) e, VK_QUERY_CONTROL_PRECISE_BIT);
            for (int s = 0; s < (sbs && !isr ? 2 : 1); s++) {
              const uint32_t vw = isr ? W * 2 : W;
              const VkViewport vp {sbs && s ? (float) W : 0.f, 0, (float) vw, (float) H, 0, 1};
              const VkRect2D rc {{sbs && s ? (int32_t) W : 0, 0}, {vw, H}};
              vkCmdSetViewport(cb, 0, 1, &vp);
              vkCmdSetScissor(cb, 0, 1, &rc);
              const int i = ob - 1;
              const float pc2[12] = {-0.66f + 0.44f * (float) (i % 4) + 0.04f * std::sin((float) show * 0.02f + (float) i), -0.6f + 0.6f * (float) (i / 4), 0.16f, 0.2f,
                ob ? 0.3f + 0.05f * (float) i : 0.6f, ob ? 0.9f - 0.06f * (float) i : 0.6f, ob ? 0.2f + 0.06f * (float) ((i * 5) % 12) : 0.6f, 1,
                mv ? -1.f : (float) (sbs ? s : e), 0.16f, ob ? 1.f : 0.f, 0};
              vkCmdPushConstants(cb, pl, pr.stageFlags, 0, sizeof pc2, pc2);
              for (int r = 0; r < (ob ? 1 : load); r++) vkCmdDraw(cb, 6, inst_l || isr ? 2 : 1, 0, 0);
            }
            if (query) vkCmdEndQuery(cb, qp, k * 2 + (uint32_t) e);
          }
        else if (!mv && !taa) {
          vkCmdBeginQuery(cb, qp, k * 2 + (uint32_t) e, VK_QUERY_CONTROL_PRECISE_BIT);
          vkCmdEndQuery(cb, qp, k * 2 + (uint32_t) e);
        }
        vkCmdEndRendering(cb);
        bar(cb, t.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      }
      if (sbs) {  // 第二個 query 沒有用到：做一個空的，讀結果才不會等不到
        vkCmdBeginQuery(cb, qp, k * 2 + 1, 0);
        vkCmdEndQuery(cb, qp, k * 2 + 1);
      }
      for (int e = 0; e < 2 && taa; e++) {
        bar(cb, acc[e].i, first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        VkRenderingAttachmentInfo at {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        at.imageView = acc[e].v[0], at.imageLayout = VK_IMAGE_LAYOUT_GENERAL, at.loadOp = first ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = {W, H}, ri.layerCount = 1, ri.colorAttachmentCount = 1, ri.pColorAttachments = &at;
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, blend);
        const VkViewport vp {0, 0, (float) W, (float) H, 0, 1};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set[k][e], 0, nullptr);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRendering(cb);
        bar(cb, acc[e].i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      }
      first = false;
      if (resubmit) VK(vkEndCommandBuffer(cb));
      recorded[k] = true;
    }
    {
      if (resubmit) {
        cb = cbs[k];
        VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkBeginCommandBuffer(cb, &bi));
      }
      for (uint32_t e = 0; e < (eye2 ? 2u : 1u); e++) bar(cb, sc[si + 3 * e].i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      for (uint32_t e = 0; e < 2; e++) {
        VkImageCopy c {};
        c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mv ? e : 0, 1};
        c.srcOffset.x = sbs && e ? (int32_t) W : 0;
        c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eye2 ? 0 : e, 1};
        c.extent = {W, H, 1};
        vkCmdCopyImage(cb, taa ? acc[e].i : tex[k][sbs || mv ? 0 : e].i, VK_IMAGE_LAYOUT_GENERAL, sc[si + (eye2 ? 3 * e : 0)].i, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
      }
      for (uint32_t e = 0; e < (eye2 ? 2u : 1u); e++) {
        bar(cb, sc[si + 3 * e].i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        if (ref.empty()) continue;
        VkBufferImageCopy r {};
        r.bufferOffset = (VkDeviceSize) e * W * H * 4;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, eye2 ? 1u : 2u}, r.imageExtent = {W, H, 1};
        vkCmdCopyImageToBuffer(cb, sc[si + 3 * e].i, VK_IMAGE_LAYOUT_GENERAL, rb, 1, &r);
      }
      VK(vkEndCommandBuffer(cb));
    }
    const VkCommandBufferSubmitInfo ci[2] = {{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, resubmit ? pre[k] : cb, 0}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cb, 0}};
    VkSubmitInfo2 s2 {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    s2.commandBufferInfoCount = resubmit ? 2 : 1, s2.pCommandBufferInfos = ci;
    VK(vkQueueSubmit2(queue, 1, &s2, fen[k]));
    pend[k] = resubmit ? -1 : tick;
    const double dt = ms() - t0;
    if (sf) fprintf(sf, "c %d %.3f\n", tick, dt);
    if (fr > 60) worst = std::max(worst, dt), sum += dt;
    if (!ref.empty() && std::find(ticks.begin(), ticks.end(), tick) != ticks.end()) {
      VK(vkWaitForFences(dev, 1, &fen[k], VK_TRUE, UINT64_MAX));
      for (int e = 0; e < 2; e++) {
        char p[512];
        snprintf(p, sizeof p, "%s/t%06d_%c.raw", ref.c_str(), tick, e ? 'B' : 'A');
        if (FILE *f = fopen(p, "wb")) fwrite((char *) rbp + (size_t) e * W * H * 4, 1, (size_t) W * H * 4, f), fclose(f);
      }
    }
  }
  VK(vkDeviceWaitIdle(dev));
  usleep(300000);
  // 全部收掉：關裝置的路徑（停背景執行緒、放資源）也要驗
  for (auto &f : fen) vkDestroyFence(dev, f, nullptr);
  vkDestroyQueryPool(dev, qp, nullptr);
  vkDestroyCommandPool(dev, pool, nullptr);
  for (VkPipeline p : {scene, blend}) vkDestroyPipeline(dev, p, nullptr);
  for (auto &m : sm) vkDestroyShaderModule(dev, m, nullptr);
  vkDestroyPipelineLayout(dev, pl, nullptr);
  vkDestroyDescriptorPool(dev, dp, nullptr);
  vkDestroyDescriptorSetLayout(dev, dl, nullptr);
  vkDestroySampler(dev, smp, nullptr);
  for (auto &s : sc)
    if (s.i) drop(s);
  for (auto &t : tex)
    for (auto &i : t)
      if (i.i) drop(i);
  for (auto &a : acc)
    if (a.i) drop(a);
  if (rb) vkDestroyBuffer(dev, rb, nullptr), vkFreeMemory(dev, rbm, nullptr);
  vkDestroyDevice(dev, nullptr);
  vkDestroyInstance(inst, nullptr);
  quit = true;
  if (rx.joinable()) rx.join();
  if (ls >= 0) close(ls);
  if (sf) fclose(sf);
  printf("APP done mode=%s frames=%d sent L=%u R=%u cpu avg=%.2f ms max=%.2f ms\n", mode.c_str(), frames, got[0].load(), got[1].load(), sum / std::max(1, frames - 61), worst);
  return 0;
}
