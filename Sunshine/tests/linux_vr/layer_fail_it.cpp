/**
 * @file tests/linux_vr/layer_fail_it.cpp
 * @brief §DUAL-BFAIL 的實機小程式：兩張實體卡、真的 layer，驗「第二張卡中途壞掉，第一張卡當場接手」。不開視窗、不用遊戲、不碰常駐的 server。
 *
 * 三個角色，由 layer_fail_it.sh 起在同一個私有的 network namespace（abstract socket 名稱不會撞到這個帳號正在跑的 server）：
 *   app  多 pass 立體的假遊戲（engine 自報 DXVK，掛 layer）：左右眼各一張貼圖，畫完複製進兩層的「XR swapchain」；像 DXVK 一樣先錄好下一幀。
 *        自己扮演 OpenXR runtime 寫 eye_state。途中一直建／銷毀物件、改寫映射記憶體。印每一幀送出花的時間
 *        變化（環境變數，由 .sh 給）：IT_BUSY=<n> 左眼多畫 n 次全螢幕（第一張卡吃滿）；IT_HITCH=<毫秒> 第 2.5～6 秒每幀停這麼久；
 *        IT_LOAD=<秒> 第 2.5 秒起這麼久是載入畫面：只建影像、當場上傳、送出，不交 XR 幀；IT_ENGINE=<名稱> 自報的 engine（預設 DXVK）
 *   recv 擷取端（不掛 layer）：收兩條 VXR1 連線，把每一對影像讀回來逐像素比對，印最長的空檔、右眼從哪張卡來、有沒有送錯的
 *   ctl  真的 ControlServer：下發設定、到時間送 StopSplit，印 layer 回報的原因
 */
#include "src/platform/linux/vr_linux_ipc.h"
#include "tools/linux_vr/runtime/viple_eye_state.h"
#include "tools/linux_vr/runtime/viple_xr_proto.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CK(x) \
  do { \
    const VkResult r_ = (x); \
    if (r_ != VK_SUCCESS) { \
      printf("FAIL %s = %d line %d\n", #x, (int) r_, __LINE__); \
      fflush(stdout); \
      _exit(2); \
    } \
  } while (0)

static constexpr uint32_t kW = 768, kH = 768, kTile = 96, kTiles = 24, kRing = 4;

static uint64_t ns() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t) t.tv_sec * 1000000000ull + (uint64_t) t.tv_nsec;
}

static int env_int(const char *n) {
  const char *e = getenv(n);
  return e ? atoi(e) : 0;
}

static std::string dir() { return std::string(getenv("XDG_RUNTIME_DIR")) + "/viple-vr"; }

// 這一幀、這一眼、第 k 塊（0＝整張底色、1～＝小塊、99＝兩張卡都畫的共用貼圖拷過來的那一塊）該是什麼顏色。
// 紅色不超過 0x7f，永遠不會是底的洋紅（＝沒有人畫）；眼別在藍色的最高位
static uint32_t color(uint64_t tick, int eye, int k) {
  const uint32_t r = (uint32_t) (tick * 7 + (uint64_t) k * 31 + 11) & 0x7f, g = (uint32_t) (tick * 13 + (uint64_t) k * 17 + 64) & 0xff;
  const uint32_t b = (uint32_t) ((k * 5) & 0x3f) | (eye == 1 ? 0x80u : 0u);
  return 0xff000000u | b << 16 | g << 8 | r;
}

static uint32_t expect_at(uint64_t tick, int eye, uint32_t x, uint32_t y) {
  if (x >= kW - 64 && y >= kH - 64) return color(tick, 0, 99);  // 共用的內容兩眼一樣
  const uint32_t i = (y / kTile) * (kW / kTile) + x / kTile;
  return color(tick, eye, i < kTiles ? (int) i + 1 : 0);
}

struct Gpu {
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties mp {};
  VkDevice dev = VK_NULL_HANDLE;
  VkQueue q = VK_NULL_HANDLE;

  uint32_t type(uint32_t bits, VkMemoryPropertyFlags f) const {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & f) == f) return i;
    return 0;
  }

  void open_instance(const char *engine) {
    VkApplicationInfo ai {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "viple-layer-fail-it";
    ai.pEngineName = engine;
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ic {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &ai;
    CK(vkCreateInstance(&ic, nullptr, &inst));
  }

  // uuid＝nullptr：第一張獨立顯示卡。擴充：layer 要在同一組擴充上建第二張卡、匯出擷取環（DXVK 也會開）
  bool open_device(const uint8_t *uuid) {
    uint32_t n = 8;
    VkPhysicalDevice pd[8];
    vkEnumeratePhysicalDevices(inst, &n, pd);
    for (uint32_t i = 0; i < n && !phys; i++) {
      VkPhysicalDeviceIDProperties id {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
      vkGetPhysicalDeviceProperties2(pd[i], &p);
      if (uuid ? memcmp(id.deviceUUID, uuid, 16) == 0 : p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) phys = pd[i];
    }
    if (!phys) return false;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    VkPhysicalDeviceVulkan13Features f3 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f3.dynamicRendering = f3.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f3};
    f2.timelineSemaphore = f2.hostQueryReset = VK_TRUE;
    const float pr = 1;
    VkDeviceQueueCreateInfo qc {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qc.queueCount = 1;
    qc.pQueuePriorities = &pr;
    const char *ext[] = {"VK_KHR_external_memory_fd"};
    VkDeviceCreateInfo dc {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
    dc.queueCreateInfoCount = 1;
    dc.pQueueCreateInfos = &qc;
    dc.enabledExtensionCount = 1;
    dc.ppEnabledExtensionNames = ext;
    CK(vkCreateDevice(phys, &dc, nullptr, &dev));
    vkGetDeviceQueue(dev, 0, 0, &q);
    return true;
  }
};

struct Image {
  VkImage i = VK_NULL_HANDLE;
  VkDeviceMemory m = VK_NULL_HANDLE;
  VkImageView v = VK_NULL_HANDLE;
};

// fd ≥ 0：匯入 layer 匯出的擷取環（擁有權交給驅動）
static Image make_image(Gpu &g, uint32_t w, uint32_t h, uint32_t layers, VkImageUsageFlags u, int fd = -1, VkDeviceSize size = 0) {
  Image o;
  VkExternalMemoryImageCreateInfo ex {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  ex.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  VkImageCreateInfo c {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, fd >= 0 ? &ex : nullptr};
  c.imageType = VK_IMAGE_TYPE_2D;
  c.format = VK_FORMAT_R8G8B8A8_UNORM;
  c.extent = {w, h, 1};
  c.mipLevels = 1;
  c.arrayLayers = layers;
  c.samples = VK_SAMPLE_COUNT_1_BIT;
  c.usage = u;
  CK(vkCreateImage(g.dev, &c, nullptr, &o.i));
  VkMemoryRequirements r;
  vkGetImageMemoryRequirements(g.dev, o.i, &r);
  VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.image = o.i;
  VkImportMemoryFdInfoKHR im {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &ded};
  im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  im.fd = fd;
  VkMemoryAllocateInfo a {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, fd >= 0 ? (const void *) &im : (const void *) &ded};
  a.allocationSize = fd >= 0 ? size : r.size;
  a.memoryTypeIndex = g.type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  CK(vkAllocateMemory(g.dev, &a, nullptr, &o.m));
  CK(vkBindImageMemory(g.dev, o.i, o.m, 0));
  if (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {
    VkImageViewCreateInfo v {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = o.i;
    v.viewType = VK_IMAGE_VIEW_TYPE_2D;
    v.format = c.format;
    v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    CK(vkCreateImageView(g.dev, &v, nullptr, &o.v));
  }
  return o;
}

static void drop_image(Gpu &g, Image &x) {
  if (x.v) vkDestroyImageView(g.dev, x.v, nullptr);
  if (x.i) vkDestroyImage(g.dev, x.i, nullptr);
  if (x.m) vkFreeMemory(g.dev, x.m, nullptr);
  x = {};
}

struct Buffer {
  VkBuffer b = VK_NULL_HANDLE;
  VkDeviceMemory m = VK_NULL_HANDLE;
  void *p = nullptr;
};

static Buffer make_buffer(Gpu &g, VkDeviceSize size, VkBufferUsageFlags u, VkMemoryPropertyFlags extra = 0) {
  Buffer o;
  VkBufferCreateInfo c {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  c.size = size;
  c.usage = u;
  CK(vkCreateBuffer(g.dev, &c, nullptr, &o.b));
  VkMemoryRequirements r;
  vkGetBufferMemoryRequirements(g.dev, o.b, &r);
  VkMemoryAllocateInfo a {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  a.allocationSize = r.size;
  a.memoryTypeIndex = g.type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | extra);
  CK(vkAllocateMemory(g.dev, &a, nullptr, &o.m));
  CK(vkBindBufferMemory(g.dev, o.b, o.m, 0));
  CK(vkMapMemory(g.dev, o.m, 0, VK_WHOLE_SIZE, 0, &o.p));
  return o;
}

static void drop_buffer(Gpu &g, Buffer &b) {
  if (b.b) vkDestroyBuffer(g.dev, b.b, nullptr);
  if (b.m) vkFreeMemory(g.dev, b.m, nullptr);
  b = {};
}

static void barrier(VkCommandBuffer c, VkImage i, VkImageLayout o, VkImageLayout n, uint32_t layers = 1) {
  VkImageMemoryBarrier2 b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
  b.oldLayout = o;
  b.newLayout = n;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = i;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
  VkDependencyInfo d {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  d.imageMemoryBarrierCount = 1;
  d.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(c, &d);
}

// ── 假遊戲 ────────────────────────────────────────────────────────────

static std::vector<uint32_t> read_spv(const std::string &p) {
  std::ifstream f(p, std::ios::binary);
  const std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
  std::vector<uint32_t> o(b.size() / 4);
  memcpy(o.data(), b.data(), o.size() * 4);
  return o;
}

static VkPipeline make_pipe(Gpu &g, VkPipelineLayout pl, const std::string &spv) {
  VkShaderModule m[2];
  const char *f[2] = {"/fail_it.vert.spv", "/fail_it.frag.spv"};
  VkPipelineShaderStageCreateInfo st[2] {};
  for (int i = 0; i < 2; i++) {
    const auto code = read_spv(spv + f[i]);
    VkShaderModuleCreateInfo mc {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mc.codeSize = code.size() * 4;
    mc.pCode = code.data();
    CK(vkCreateShaderModule(g.dev, &mc, nullptr, &m[i]));
    st[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, m[i], "main", nullptr};
  }
  VkPipelineVertexInputStateCreateInfo vi {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipelineViewportStateCreateInfo vs {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  const VkDynamicState dy[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
  VkPipelineDynamicStateCreateInfo ds {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dy;
  VkPipelineRasterizationStateCreateInfo rs {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.lineWidth = 1;
  VkPipelineMultisampleStateCreateInfo ms {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineColorBlendAttachmentState ca {};
  ca.colorWriteMask = 15;
  VkPipelineColorBlendStateCreateInfo cb {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &ca;
  const VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo ri {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  ri.colorAttachmentCount = 1;
  ri.pColorAttachmentFormats = &cf;
  VkGraphicsPipelineCreateInfo gc {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
  gc.stageCount = 2;
  gc.pStages = st;
  gc.pVertexInputState = &vi;
  gc.pInputAssemblyState = &ia;
  gc.pViewportState = &vs;
  gc.pRasterizationState = &rs;
  gc.pMultisampleState = &ms;
  gc.pColorBlendState = &cb;
  gc.pDynamicState = &ds;
  gc.layout = pl;
  VkPipeline p;
  CK(vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &gc, nullptr, &p));
  for (auto x : m) vkDestroyShaderModule(g.dev, x, nullptr);
  return p;
}

static int app(int secs, const std::string &spv) {
  // 自己扮演 runtime：eye_state 要在 layer 第一次看之前就在
  const std::string path = dir() + "/eye_state";
  const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0 || ftruncate(fd, sizeof(VipleEyeState)) != 0) return printf("FAIL eye_state\n"), 2;
  auto *eye = (VipleEyeState *) mmap(nullptr, sizeof(VipleEyeState), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  eye->magic = kVipleEyeMagic;
  eye->active_eye = -1;
  eye->pid = (uint32_t) getpid();

  const int busy = env_int("IT_BUSY"), hitch = env_int("IT_HITCH"), load = env_int("IT_LOAD");
  Gpu g;
  g.open_instance(getenv("IT_ENGINE") ? getenv("IT_ENGINE") : "DXVK");
  if (!g.open_device(nullptr)) return printf("FAIL no GPU\n"), 2;
  const VkImageUsageFlags rt = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  Image sc[3], tex[2], shared = make_image(g, 64, 64, 1, rt);
  for (auto &s : sc) s = make_image(g, kW, kH, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  for (auto &t : tex) t = make_image(g, kW, kH, 1, rt);
  for (int i = 0; i < 3; i++) eye->sc_image[i] = eye->proj_image[i] = (uint64_t) sc[i].i;
  eye->sc_count = eye->proj_count = 3;
  eye->sc_width = kW, eye->sc_height = kH, eye->sc_layers = 2, eye->sc_format = VK_FORMAT_R8G8B8A8_UNORM;
  __atomic_store_n(&eye->flags, kVipleEyeFlagImages | kVipleEyeFlagLayerCapture | kVipleEyeFlagProj, __ATOMIC_RELEASE);

  Buffer ub = make_buffer(g, 65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);  // 底色從這裡來：驗 CPU 寫的資料兩張卡都看得到、壞掉之後第一張卡照樣更新
  VkDescriptorSetLayoutBinding lb {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo lc {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lc.bindingCount = 1;
  lc.pBindings = &lb;
  VkDescriptorSetLayout dl;
  CK(vkCreateDescriptorSetLayout(g.dev, &lc, nullptr, &dl));
  VkDescriptorPoolSize ps {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4};
  VkDescriptorPoolCreateInfo pc {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pc.maxSets = 4;
  pc.poolSizeCount = 1;
  pc.pPoolSizes = &ps;
  VkDescriptorPool dp[kRing];
  for (auto &p : dp) CK(vkCreateDescriptorPool(g.dev, &pc, nullptr, &p));
  VkPushConstantRange pr {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
  VkPipelineLayoutCreateInfo plc {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plc.setLayoutCount = 1;
  plc.pSetLayouts = &dl;
  plc.pushConstantRangeCount = 1;
  plc.pPushConstantRanges = &pr;
  VkPipelineLayout pl;
  CK(vkCreatePipelineLayout(g.dev, &plc, nullptr, &pl));
  VkPipeline pipe = make_pipe(g, pl, spv);

  VkCommandPool pool[kRing];
  VkCommandBuffer cb[kRing];
  VkFence fen[kRing];
  for (uint32_t i = 0; i < kRing; i++) {
    VkCommandPoolCreateInfo c {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    CK(vkCreateCommandPool(g.dev, &c, nullptr, &pool[i]));
    VkCommandBufferAllocateInfo a {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    a.commandPool = pool[i];
    a.commandBufferCount = 1;
    CK(vkAllocateCommandBuffers(g.dev, &a, &cb[i]));
    VkFenceCreateInfo f {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CK(vkCreateFence(g.dev, &f, nullptr, &fen[i]));
  }

  uint32_t bad_reads = 0;
  auto record = [&](uint64_t t) {
    const uint32_t s = (uint32_t) (t % kRing);
    CK(vkResetCommandPool(g.dev, pool[s], 0));
    CK(vkResetDescriptorPool(g.dev, dp[s], 0));
    VkDescriptorSetAllocateInfo da {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    da.descriptorPool = dp[s];
    da.descriptorSetCount = 1;
    da.pSetLayouts = &dl;
    VkDescriptorSet set;
    CK(vkAllocateDescriptorSets(g.dev, &da, &set));
    VkDescriptorBufferInfo bi {ub.b, 0, 16};
    VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
    VkCommandBuffer c = cb[s];
    VkCommandBufferBeginInfo b {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CK(vkBeginCommandBuffer(c, &b));
    if (t == 1) {
      for (auto &x : sc) barrier(c, x.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 2);
      for (auto &x : tex) barrier(c, x.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      barrier(c, shared.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    }
    auto pass = [&](const Image &img, uint32_t iw, uint32_t ih, int e) {
      VkRenderingAttachmentInfo at {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      at.imageView = img.v;
      at.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      at.clearValue.color.float32[0] = at.clearValue.color.float32[2] = at.clearValue.color.float32[3] = 1;  // 洋紅＝沒有人畫
      VkRenderingInfo ri {VK_STRUCTURE_TYPE_RENDERING_INFO};
      ri.renderArea = {{0, 0}, {iw, ih}};
      ri.layerCount = 1;
      ri.colorAttachmentCount = 1;
      ri.pColorAttachments = &at;
      vkCmdBeginRendering(c, &ri);
      vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      VkViewport vp {0, 0, (float) iw, (float) ih, 0, 1};
      vkCmdSetViewportWithCount(c, 1, &vp);
      auto draw = [&](VkRect2D r, uint32_t push) {
        vkCmdSetScissorWithCount(c, 1, &r);
        vkCmdPushConstants(c, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &push);
        vkCmdDraw(c, 3, 1, 0, 0);
      };
      const uint32_t off = (s * 4 + (uint32_t) (e < 0 ? 2 : e)) * 256;
      vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 1, &off);
      for (int k = 0; e == 0 && k < busy; k++) draw({{0, 0}, {iw, ih}}, 0);
      draw({{0, 0}, {iw, ih}}, 0);  // push 是 0＝用 uniform buffer 的顏色
      for (uint32_t k = 0; e >= 0 && k < kTiles; k++) draw({{(int32_t) (k % (iw / kTile) * kTile), (int32_t) (k / (iw / kTile) * kTile)}, {kTile, kTile}}, color(t, e, (int) k + 1));
      vkCmdEndRendering(c);
      barrier(c, img.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    };
    pass(shared, 64, 64, -1);  // 兩張卡都畫的（像陰影圖）
    for (int e = 0; e < 2; e++) {
      pass(tex[e], kW, kH, e);
      VkImageCopy r {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {(int32_t) kW - 64, (int32_t) kH - 64, 0}, {64, 64, 1}};
      vkCmdCopyImage(c, shared.i, VK_IMAGE_LAYOUT_GENERAL, tex[e].i, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
      barrier(c, tex[e].i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    }
    for (int e = 0; e < 2; e++) {
      VkImageCopy r {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t) e, 1}, {0, 0, 0}, {kW, kH, 1}};
      vkCmdCopyImage(c, tex[e].i, VK_IMAGE_LAYOUT_GENERAL, sc[t % 3].i, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    }
    barrier(c, sc[t % 3].i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 2);
    CK(vkEndCommandBuffer(c));
  };

  // 載入畫面：一直配新的貼圖、同一筆就上傳，不畫也不複製進 XR swapchain。第二張卡配置失敗之後，這些上傳一送給它就是 MMU fault
  auto loading = [&](uint64_t dur) {
    VkCommandPoolCreateInfo c {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool lp;
    CK(vkCreateCommandPool(g.dev, &c, nullptr, &lp));
    VkCommandBufferAllocateInfo a {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    a.commandPool = lp;
    a.commandBufferCount = 1;
    VkCommandBuffer lc;
    CK(vkAllocateCommandBuffers(g.dev, &a, &lc));
    VkFenceCreateInfo fc {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    CK(vkCreateFence(g.dev, &fc, nullptr, &f));
    Buffer up = make_buffer(g, 256 * 256 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT), back = make_buffer(g, 256 * 256 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    std::vector<Image> im;
    const uint64_t a0 = ns();
    uint32_t n = 0, wrong = 0;
    for (; ns() - a0 < dur; n++) {
      im.push_back(make_image(g, 256, 256, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));  // 不是繪圖目標：layer 當場在兩張卡配置
      for (uint32_t k = 0; k < 256 * 256; k++) ((uint32_t *) up.p)[k] = n * 7919 + k;
      CK(vkResetCommandPool(g.dev, lp, 0));
      VkCommandBufferBeginInfo b {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      CK(vkBeginCommandBuffer(lc, &b));
      VkBufferImageCopy rg {};
      rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      rg.imageExtent = {256, 256, 1};
      barrier(lc, im.back().i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdCopyBufferToImage(lc, up.b, im.back().i, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
      barrier(lc, im.back().i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdCopyImageToBuffer(lc, im.back().i, VK_IMAGE_LAYOUT_GENERAL, back.b, 1, &rg);
      CK(vkEndCommandBuffer(lc));
      VkCommandBufferSubmitInfo cs {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
      cs.commandBuffer = lc;
      VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
      si.commandBufferInfoCount = 1;
      si.pCommandBufferInfos = &cs;
      CK(vkQueueSubmit2(g.q, 1, &si, f));
      CK(vkWaitForFences(g.dev, 1, &f, VK_TRUE, 20000000000ull));
      CK(vkResetFences(g.dev, 1, &f));
      wrong += memcmp(up.p, back.p, 256 * 256 * 4) != 0;
      if (im.size() > 8) drop_image(g, im.front()), im.erase(im.begin());
      usleep(8000);
    }
    const uint64_t a1 = ns();
    printf("app: loading from %.3f to %.3f uploads=%u wrong_readbacks=%u\n", (double) a0 / 1e9, (double) a1 / 1e9, n, wrong);
    vkDeviceWaitIdle(g.dev);
    for (auto &x : im) drop_image(g, x);
    drop_buffer(g, up);
    drop_buffer(g, back);
    vkDestroyFence(g.dev, f, nullptr);
    vkDestroyCommandPool(g.dev, lp, nullptr);
    bad_reads += wrong;
  };

  const uint64_t t0 = ns(), period = 1000000000ull / 90;
  uint64_t shift = 0;  // 載入與停頓花掉的時間：之後的節拍往後移，不追趕
  bool loaded = false;
  uint64_t worst = 0, worst_t = 0, last = t0;
  Image extra[2];
  Buffer eb[2];
  record(1);
  uint64_t t = 1;
  for (; ns() - t0 < (uint64_t) secs * 1000000000ull; t++) {
    // 先錄好下一幀再送這一幀（DXVK 的錄製執行緒也是這樣領先）
    if (t + 1 > kRing) {
      const uint32_t o = (uint32_t) ((t + 1) % kRing);
      CK(vkWaitForFences(g.dev, 1, &fen[o], VK_TRUE, 20000000000ull));
      CK(vkResetFences(g.dev, 1, &fen[o]));
    }
    record(t + 1);
    const uint32_t s = (uint32_t) (t % kRing);
    for (int e = 0; e < 3; e++) {
      const uint32_t c = color(t, e == 2 ? 0 : e, e == 2 ? 99 : 0);
      float f[4];
      for (int k = 0; k < 4; k++) f[k] = (float) (c >> (8 * k) & 255) / 255.f;
      memcpy((char *) ub.p + (s * 4 + (uint32_t) e) * 256, f, 16);
    }
    __atomic_store_n(&eye->frame_tick, t, __ATOMIC_RELEASE);
    VkCommandBufferSubmitInfo cs {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cs.commandBuffer = cb[s];
    VkSubmitInfo2 si {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cs;
    CK(vkQueueSubmit2(g.q, 1, &si, fen[s]));
    if (t % 10 == 0) {  // 途中一直有東西建好又銷毀（串流貼圖、換 pipeline）
      const int k = (int) (t / 10 % 2);
      vkQueueWaitIdle(g.q);
      drop_image(g, extra[k]);
      drop_buffer(g, eb[k]);
      extra[k] = make_image(g, 512, 512, 1, rt);
      eb[k] = make_buffer(g, 1 << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
      memset(eb[k].p, (int) t, 1 << 20);
      if (t % 100 == 0) {
        vkDeviceWaitIdle(g.dev);
        vkDestroyPipeline(g.dev, make_pipe(g, pl, spv), nullptr);
      }
    }
    uint64_t now = ns();
    if (t > 60 && now - last > worst) worst = now - last, worst_t = t;
    if (hitch && now - t0 > 2500000000ull && now - t0 < 6000000000ull) usleep((useconds_t) hitch * 1000), shift += (uint64_t) hitch * 1000000ull;
    if (load && !loaded && now - t0 > 2500000000ull) {  // 下一幀這時已經錄好了：載入完第一個送出的就是停分眼之前錄的
      loaded = true;
      loading((uint64_t) load * 1000000000ull);
      shift += ns() - now;
    }
    now = ns();
    const uint64_t due = t0 + shift + t * period;
    if (due > now) usleep((useconds_t) ((due - now) / 1000));
    last = ns();
  }
  const uint64_t e0 = ns();
  vkDeviceWaitIdle(g.dev);
  printf("app: frames=%llu longest_frame=%.0f ms (tick %llu) end_wait=%.0f ms\n", (unsigned long long) (t - 1), (double) worst / 1e6, (unsigned long long) worst_t, (double) (ns() - e0) / 1e6);
  for (auto &x : extra) drop_image(g, x);
  for (auto &x : eb) drop_buffer(g, x);
  for (auto &x : sc) drop_image(g, x);
  for (auto &x : tex) drop_image(g, x);
  drop_image(g, shared);
  drop_buffer(g, ub);
  for (uint32_t i = 0; i < kRing; i++) {
    vkDestroyCommandPool(g.dev, pool[i], nullptr);
    vkDestroyFence(g.dev, fen[i], nullptr);
    vkDestroyDescriptorPool(g.dev, dp[i], nullptr);
  }
  vkDestroyPipeline(g.dev, pipe, nullptr);
  vkDestroyPipelineLayout(g.dev, pl, nullptr);
  vkDestroyDescriptorSetLayout(g.dev, dl, nullptr);
  const uint64_t d0 = ns();
  vkDestroyDevice(g.dev, nullptr);
  vkDestroyInstance(g.inst, nullptr);
  printf("app: clean exit, destroy=%.0f ms\n", (double) (ns() - d0) / 1e6);
  return bad_reads ? 1 : 0;
}

// ── 擷取端 ───────────────────────────────────────────────────────────

struct Conn {
  int fd = -1;
  bool init = false;
  viple_xr::InitMsg m {};
  int eye = 0, gpu = 0;
  Image img[3];
};

struct Reader {  // 一張卡一份：把擷取環的一格讀回來
  Gpu g;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  VkFence f = VK_NULL_HANDLE;
  Buffer out;

  explicit Reader(const uint8_t *uuid) {
    g.open_instance("viple-recv");
    if (!g.open_device(uuid)) printf("FAIL no device for that uuid\n"), _exit(2);
    VkCommandPoolCreateInfo c {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    c.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    CK(vkCreateCommandPool(g.dev, &c, nullptr, &pool));
    VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    CK(vkAllocateCommandBuffers(g.dev, &ai, &cb));
    VkFenceCreateInfo fc {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CK(vkCreateFence(g.dev, &fc, nullptr, &f));
    out = make_buffer(g, (VkDeviceSize) kW * kH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  }

  const uint32_t *read(VkImage img) {
    VkCommandBufferBeginInfo b {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CK(vkBeginCommandBuffer(cb, &b));
    VkBufferImageCopy rg {};
    rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rg.imageExtent = {kW, kH, 1};
    barrier(cb, img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.b, 1, &rg);
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    CK(vkQueueSubmit(g.q, 1, &si, f));
    CK(vkWaitForFences(g.dev, 1, &f, VK_TRUE, 5000000000ull));
    CK(vkResetFences(g.dev, 1, &f));
    return (const uint32_t *) out.p;
  }
};

static int recv_role(int secs) {
  const int l = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  sockaddr_un a {};
  a.sun_family = AF_UNIX;
  snprintf(a.sun_path, sizeof a.sun_path, "%s/capture.sock", dir().c_str());
  unlink(a.sun_path);
  if (bind(l, (sockaddr *) &a, sizeof a) != 0 || listen(l, 8) != 0) return printf("FAIL bind %s\n", strerror(errno)), 2;
  std::map<std::string, Reader *> readers;
  auto reader = [&](const uint8_t *uuid) {
    Reader *&r = readers[std::string((const char *) uuid, 16)];
    if (!r) r = new Reader(uuid);
    return r;
  };
  std::vector<Conn> cs;
  std::map<uint64_t, int> seen;  // tick → 收到哪幾眼
  std::string first_uuid;
  uint64_t pairs = 0, bad = 0, magenta = 0, after = 0, last = 0, gap = 0, gap_tick = 0, t_close = 0, t_reinit = 0, t_pair = 0;
  int right_gpu = -1, inits = 0;
  uint64_t own = 0;  // 這支程式自己放舊環、匯入新環時停在驅動裡最久的一次：和 layer 的空檔分開看
  auto timed = [&](auto &&f) {
    const uint64_t a0 = ns();
    f();
    own = std::max(own, ns() - a0);
  };
  const uint64_t t0 = ns();
  while (ns() - t0 < (uint64_t) secs * 1000000000ull && access((dir() + "/done").c_str(), F_OK) != 0) {
    std::vector<pollfd> p {{l, POLLIN, 0}};
    for (auto &c : cs) p.push_back({c.fd, POLLIN, 0});
    poll(p.data(), p.size(), 50);
    for (size_t i = cs.size(); i-- > 0;) {
      if (!p[i + 1].revents) continue;
      Conn &c = cs[i];
      alignas(8) char buf[256];
      alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * 8)];
      iovec iov {buf, sizeof buf};
      msghdr mh {};
      mh.msg_iov = &iov;
      mh.msg_iovlen = 1;
      mh.msg_control = ctrl;
      mh.msg_controllen = sizeof ctrl;
      const ssize_t n = recvmsg(c.fd, &mh, 0);
      if (n <= 0) {
        if (c.init && !t_close) t_close = ns();
        if (c.init)
          timed([&] {
            for (auto &x : c.img) drop_image(reader(c.m.device_uuid)->g, x);
          });
        close(c.fd);
        cs.erase(cs.begin() + (long) i);
        continue;
      }
      if (!c.init) {
        cmsghdr *h = CMSG_FIRSTHDR(&mh);
        memcpy(&c.m, buf, sizeof c.m);
        if (n != (ssize_t) sizeof c.m || c.m.magic != viple_xr::kProtoMagic || !h) return printf("FAIL bad init (%zd)\n", n), 2;
        int fds[3];
        memcpy(fds, CMSG_DATA(h), sizeof fds);
        c.eye = (int) (c.m.reserved >> 16 & 1);
        Reader *r = reader(c.m.device_uuid);
        timed([&] {
          for (int s = 0; s < 3; s++)
            c.img[s] = make_image(r->g, c.m.width, c.m.height, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, fds[s], c.m.alloc_size[s]);
        });
        const std::string u((const char *) c.m.device_uuid, 16);
        if (c.eye == 0) first_uuid = u;
        c.gpu = u == first_uuid ? 0 : 1;
        c.init = true;
        inits++;
        if (c.eye == 1) right_gpu = c.gpu;
        if (t_close && c.eye == 1 && !t_reinit) t_reinit = ns();
        printf("recv: %.3f s eye%d epoch=%u %ux%u from GPU %c\n", (double) (ns() - t0) / 1e9, c.eye, c.m.epoch, c.m.width, c.m.height, c.gpu ? 'B' : 'A');
        continue;
      }
      viple_xr::FrameMsg f;
      memcpy(&f, buf, sizeof f);
      const uint32_t *px = reader(c.m.device_uuid)->read(c.img[f.slot].i);
      const viple_xr::AckMsg ack {f.epoch, f.slot};
      (void) !send(c.fd, &ack, sizeof ack, MSG_NOSIGNAL);
      uint64_t wrong = 0, mag = 0;
      uint32_t fx = 0, fy = 0;
      for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) {
          const uint32_t v = px[y * kW + x];
          if (v == expect_at(f.tick, c.eye, x, y)) continue;
          if (!wrong++) fx = x, fy = y;
          if (v == 0xffff00ffu) mag++;
        }
      if (wrong) {
        bad++;
        magenta += mag != 0;
        if (bad <= 6)
          printf("recv: WRONG tick=%llu eye%d GPU %c %llu px (undrawn %llu) first (%u,%u) got %08x want %08x\n", (unsigned long long) f.tick, c.eye, c.gpu ? 'B' : 'A',
            (unsigned long long) wrong, (unsigned long long) mag, fx, fy, px[fy * kW + fx], expect_at(f.tick, c.eye, fx, fy));
      }
      int &e = seen[f.tick];
      e |= 1 << c.eye;
      if (e == 3) {
        const uint64_t now = ns();
        pairs++;
        if (t_close) {
          after++;
          if (!t_pair) t_pair = now;
        }
        if (last && pairs > 30 && now - last > gap) gap = now - last, gap_tick = f.tick;
        last = now;
        seen.erase(seen.begin(), seen.upper_bound(f.tick));
      }
    }
    if (p[0].revents) {
      Conn c;
      c.fd = accept(l, nullptr, nullptr);
      cs.push_back(c);
    }
  }
  auto ms = [&](uint64_t t) { return t && t_close && t >= t_close ? (double) (t - t_close) / 1e6 : -1.0; };
  printf("recv: pairs=%llu wrong_images=%llu (with undrawn pixels %llu) inits=%d longest_gap=%.0f ms (before tick %llu)\n", (unsigned long long) pairs, (unsigned long long) bad,
    (unsigned long long) magenta, inits, (double) gap / 1e6, (unsigned long long) gap_tick);
  printf("recv: after the first close: right eye from GPU %c, pairs=%llu, close->init %.0f ms, close->first pair %.0f ms (longest own import/free %.0f ms)\n", right_gpu < 0 ? '?' : right_gpu ? 'B' : 'A', (unsigned long long) after,
    ms(t_reinit), ms(t_pair), (double) own / 1e6);
  return bad || !pairs ? 1 : 0;
}

// ── server ──────────────────────────────────────────────────────────

static int ctl(int secs, const std::string &profile_file, int stop_after) {
  using namespace platf::linux_vr;
  std::ifstream f(profile_file);
  ipc_session_t s;
  s.eye_width = kW;
  s.eye_height = kH;
  s.hz_milli = 90000;
  s.layer_mode = viple_vr_ipc::LayerMode::Dual;
  s.layer_capture = true;
  s.layer_profile.assign((std::istreambuf_iterator<char>(f)), {});
  ipc_arm(s);
  if (!ipc_armed()) return printf("FAIL control socket\n"), 2;
  const uint64_t t0 = ns();
  uint64_t seen = 0;
  bool sent = false;
  while (ns() - t0 < (uint64_t) secs * 1000000000ull && access((dir() + "/done").c_str(), F_OK) != 0) {
    usleep(20000);
    layer_degraded_t d;
    if (const uint64_t n = ipc_layer_degraded(&d); n > seen) {
      seen = n;
      printf("ctl: degraded at %.3f reason=%u (%s) detail=%s\n", (double) ns() / 1e9, d.reason, viple_vr_ipc::degrade_reason_name(d.reason), d.detail.c_str());
    }
    if (stop_after > 0 && !sent && ns() - t0 > (uint64_t) stop_after * 1000000000ull) {
      sent = true;
      ipc_send_layer_command(viple_vr_ipc::LayerCmd::VerifyNow);
      ipc_send_layer_command((viple_vr_ipc::LayerCmd) 99);  // 比較新的 server 的命令：layer 只記一行
      printf("ctl: sent StopSplit seq=%u\n", ipc_send_layer_command(viple_vr_ipc::LayerCmd::StopSplit, viple_vr_ipc::DegradeReason::DevInjected, "dev fault"));
    }
  }
  ipc_disarm();
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  const std::string role = argc > 1 ? argv[1] : "";
  const int secs = argc > 2 ? atoi(argv[2]) : 8;
  if (role == "app") return app(secs, argc > 3 ? argv[3] : ".");
  if (role == "recv") return recv_role(secs);
  if (role == "ctl") return ctl(secs, argc > 3 ? argv[3] : "", argc > 4 ? atoi(argv[4]) : 0);
  printf("run layer_fail_it.sh\n");
  return 2;
}
