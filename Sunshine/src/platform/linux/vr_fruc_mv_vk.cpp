/**
 * @file src/platform/linux/vr_fruc_mv_vk.cpp
 * @brief §VR-FRUC-SRV Linux：自有 Vulkan compute 裝置算 VR 殘差向量。
 *
 * 不跟 NvencCuda 共用佇列。來源是擷取環的 opaque fd（跟 CUDA 各拿一份 dup）。
 * Pass 1 只讀來源並等到寫完 L2，呼叫端才能 release slot；Pass 2～5 跟編碼重疊。
 * 信心門檻、冷卻與 10 秒 log 跟 Windows vr_fruc_mv.cpp 相同。
 */
#include "src/platform/linux/vr_fruc_mv_vk.h"

#include "src/fruc_srv_auto_off.h"
#include "src/logging.h"
#include "src/vk_host_mem_pick.h"
#include "src/vr/vr_game_mv_job.h"
#include "src/vr/vr_mv_codec.h"
#include "src/vr/vr_mv_dual.h"
#include "src/vr/vr_mv_ipc_abi.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace std::literals;

static const uint32_t k_luma_spv[] =
#include "shaders/vr_mv_luma.spv.inc"
  ;
static const uint32_t k_down_spv[] =
#include "shaders/vr_mv_down.spv.inc"
  ;
static const uint32_t k_search_spv[] =
#include "shaders/vr_mv_search.spv.inc"
  ;
static const uint32_t k_refine_spv[] =
#include "shaders/vr_mv_refine.spv.inc"
  ;
static const uint32_t k_pack_spv[] =
#include "shaders/vr_mv_pack.spv.inc"
  ;
static const uint32_t k_pack_l3_spv[] =
#include "shaders/vr_mv_pack_l3.spv.inc"
  ;

namespace platf::vr_mv_vk {
  namespace {

    struct pc_t {
      uint32_t src_w, src_h, roi_h, l2_w;
      uint32_t l2_h, l3_w, l3_h, l4_w;
      uint32_t l4_h, flags, d_src_w, d_src_h;
      uint32_t d_dst_w, d_dst_h, pad0, pad1;
      float fv[4];
      float cyR, fu, tan_w, tan_h;
      float wvec[4];
    };
    static_assert(sizeof(pc_t) == 112, "vr mv push constant must be 112 bytes");
    static_assert(offsetof(pc_t, fv) == 64, "fv must sit at byte 64");
    static_assert(offsetof(pc_t, wvec) == 96, "wvec must sit at byte 96");

    // 跟 platf::dxgi::vr_mv_estimator_t 的同名函式相同，避免 Linux 去連結 Windows 那個 cpp。
    bool is_low_confidence_frame(uint32_t total_cells, uint32_t active_cells, uint32_t low_conf_cells, uint32_t sum_resid_q8, uint32_t sum_speed_q8) noexcept {
      const uint32_t min_active = std::max<uint32_t>(24u, total_cells / 675u);
      if (active_cells < min_active) {
        return false;
      }
      const double low_ratio = static_cast<double>(low_conf_cells) / static_cast<double>(active_cells);
      const double avg_resid = static_cast<double>(sum_resid_q8) / (256.0 * static_cast<double>(active_cells));
      const double avg_speed = static_cast<double>(sum_speed_q8) / (256.0 * static_cast<double>(active_cells));
      return low_ratio >= 0.35 || (avg_resid >= 0.06 && avg_speed >= 3.0);
    }

    uint32_t div16(uint32_t v) noexcept {
      return (v + 15u) / 16u;
    }

    bool uuid_set(const uint8_t uuid[16]) {
      if (uuid == nullptr) {
        return false;
      }
      for (int i = 0; i < 16; ++i) {
        if (uuid[i] != 0) {
          return true;
        }
      }
      return false;
    }

    struct img_res_t {
      VkImage image = VK_NULL_HANDLE;
      VkImageView view = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
    };

    struct buf_res_t {
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      void *map = nullptr;
      VkDeviceSize bytes = 0;
      bool cached = false;  ///< §FLAT-MV-READBACK-CACHED：映射的記憶體有 HOST_CACHED（CPU 讀得快）
    };

    struct pipe_t {
      VkShaderModule module = VK_NULL_HANDLE;
      VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
      VkPipelineLayout layout = VK_NULL_HANDLE;
      VkPipeline pipeline = VK_NULL_HANDLE;
      VkDescriptorSet set = VK_NULL_HANDLE;
    };

    struct gpu_t {
      VkInstance instance = VK_NULL_HANDLE;
      VkPhysicalDevice phys = VK_NULL_HANDLE;
      VkDevice dev = VK_NULL_HANDLE;
      VkQueue queue = VK_NULL_HANDLE;
      uint32_t qf = 0;
      float timestamp_period = 1.f;
      bool timestamps = false;
      VkPhysicalDeviceMemoryProperties mem {};
      PFN_vkGetMemoryFdPropertiesKHR get_fd_props = nullptr;
      uint8_t uuid[16] {};
    };

    void destroy_img(VkDevice dev, img_res_t &img) {
      if (dev == VK_NULL_HANDLE) {
        img = {};
        return;
      }
      if (img.view) vkDestroyImageView(dev, img.view, nullptr);
      if (img.image) vkDestroyImage(dev, img.image, nullptr);
      if (img.memory) vkFreeMemory(dev, img.memory, nullptr);
      img = {};
    }

    void destroy_buf(VkDevice dev, buf_res_t &buf) {
      if (dev == VK_NULL_HANDLE) {
        buf = {};
        return;
      }
      if (buf.map && buf.memory) vkUnmapMemory(dev, buf.memory);
      if (buf.buffer) vkDestroyBuffer(dev, buf.buffer, nullptr);
      if (buf.memory) vkFreeMemory(dev, buf.memory, nullptr);
      buf = {};
    }

    uint32_t find_mem(const gpu_t &g, uint32_t bits, VkMemoryPropertyFlags want) {
      for (uint32_t i = 0; i < g.mem.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (g.mem.memoryTypes[i].propertyFlags & want) == want) {
          return i;
        }
      }
      return UINT32_MAX;
    }

    bool format_ok(VkPhysicalDevice phys, VkFormat format, VkFormatFeatureFlags need) {
      VkFormatProperties props {};
      vkGetPhysicalDeviceFormatProperties(phys, format, &props);
      return (props.optimalTilingFeatures & need) == need;
    }

    bool device_has_ext(VkPhysicalDevice phys, const char *name) {
      uint32_t n = 0;
      vkEnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
      std::vector<VkExtensionProperties> have(n);
      if (n) {
        vkEnumerateDeviceExtensionProperties(phys, nullptr, &n, have.data());
      }
      for (const auto &e : have) {
        if (std::strcmp(e.extensionName, name) == 0) {
          return true;
        }
      }
      return false;
    }

    bool uuid_of(VkPhysicalDevice phys, uint8_t out[16]) {
      VkPhysicalDeviceIDProperties id {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &id;
      vkGetPhysicalDeviceProperties2(phys, &p2);
      std::memcpy(out, id.deviceUUID, 16);
      return true;
    }

    int score_phys(VkPhysicalDevice phys, const uint8_t *want_uuid) {
      VkPhysicalDeviceProperties props {};
      vkGetPhysicalDeviceProperties(phys, &props);
      VkPhysicalDeviceFeatures feat {};
      vkGetPhysicalDeviceFeatures(phys, &feat);
      if (!feat.shaderStorageImageExtendedFormats) {
        return -1;
      }
      const VkFormatFeatureFlags img = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
      if (!format_ok(phys, VK_FORMAT_R16_SFLOAT, img) ||
          !format_ok(phys, VK_FORMAT_R16G16B16A16_SFLOAT, img) ||
          !format_ok(phys, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
          !format_ok(phys, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        return -1;
      }
      if (!device_has_ext(phys, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
        return -1;
      }
      uint32_t qn = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
      std::vector<VkQueueFamilyProperties> qf(qn);
      vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qf.data());
      bool any_compute = false;
      for (uint32_t i = 0; i < qn; ++i) {
        if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
          any_compute = true;
        }
      }
      if (!any_compute) {
        return -1;
      }
      int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                  props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
      if (want_uuid && uuid_set(want_uuid)) {
        uint8_t got[16] {};
        uuid_of(phys, got);
        if (std::memcmp(got, want_uuid, 16) == 0) {
          score += 10;
        }
      }
      return score;
    }

    bool pick_queue(VkPhysicalDevice phys, uint32_t &q_index, bool &timestamps) {
      uint32_t qn = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
      std::vector<VkQueueFamilyProperties> qf(qn);
      vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qf.data());
      int found = -1;
      bool graphics = false;
      bool ts = false;
      for (uint32_t i = 0; i < qn; ++i) {
        if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0) {
          continue;
        }
        const bool g = (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        const bool t = qf[i].timestampValidBits != 0;
        if (found < 0 || (g && !graphics) || (g == graphics && t && !ts)) {
          found = static_cast<int>(i);
          graphics = g;
          ts = t;
        }
      }
      if (found < 0) {
        return false;
      }
      q_index = static_cast<uint32_t>(found);
      timestamps = ts;
      return true;
    }

    bool create_device(gpu_t &g, const uint8_t *want_uuid) {
      VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
      app.pApplicationName = "sunshine-vr-mv";
      app.apiVersion = VK_API_VERSION_1_1;
      const char *iext[] = {
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
      };
      VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
      ici.pApplicationInfo = &app;
      ici.enabledExtensionCount = 2;
      ici.ppEnabledExtensionNames = iext;
      if (vkCreateInstance(&ici, nullptr, &g.instance) != VK_SUCCESS) {
        return false;
      }
      uint32_t n = 0;
      vkEnumeratePhysicalDevices(g.instance, &n, nullptr);
      if (!n) {
        return false;
      }
      std::vector<VkPhysicalDevice> devs(n);
      vkEnumeratePhysicalDevices(g.instance, &n, devs.data());
      int best = -1;
      for (auto phys : devs) {
        const int score = score_phys(phys, want_uuid);
        if (score > best) {
          best = score;
          g.phys = phys;
        }
      }
      if (!g.phys || best < 0) {
        return false;
      }
      if (want_uuid && uuid_set(want_uuid) && best < 10) {
        BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] no Vulkan device matches the capture GPU uuid";
        return false;
      }
      if (!pick_queue(g.phys, g.qf, g.timestamps)) {
        return false;
      }
      const char *ext = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
      float prio = 1.f;
      VkDeviceQueueCreateInfo qci {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      qci.queueFamilyIndex = g.qf;
      qci.queueCount = 1;
      qci.pQueuePriorities = &prio;
      VkPhysicalDeviceFeatures feat {};
      feat.shaderStorageImageExtendedFormats = VK_TRUE;
      VkDeviceCreateInfo dci {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
      dci.queueCreateInfoCount = 1;
      dci.pQueueCreateInfos = &qci;
      dci.enabledExtensionCount = 1;
      dci.ppEnabledExtensionNames = &ext;
      dci.pEnabledFeatures = &feat;
      if (vkCreateDevice(g.phys, &dci, nullptr, &g.dev) != VK_SUCCESS) {
        return false;
      }
      vkGetDeviceQueue(g.dev, g.qf, 0, &g.queue);
      vkGetPhysicalDeviceMemoryProperties(g.phys, &g.mem);
      g.get_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(g.dev, "vkGetMemoryFdPropertiesKHR"));
      VkPhysicalDeviceProperties props {};
      vkGetPhysicalDeviceProperties(g.phys, &props);
      g.timestamp_period = props.limits.timestampPeriod;
      uuid_of(g.phys, g.uuid);
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] Vulkan compute ready: " << props.deviceName
                      << " timestamps=" << (g.timestamps ? 1 : 0)
                      << " fd=" << (g.get_fd_props ? 1 : 0);
      return g.get_fd_props != nullptr;
    }

    void destroy_device(gpu_t &g) {
      if (g.dev) vkDestroyDevice(g.dev, nullptr);
      if (g.instance) vkDestroyInstance(g.instance, nullptr);
      g = {};
    }

    bool make_image(const gpu_t &g, img_res_t &out, int w, int h, VkFormat format, VkImageUsageFlags usage) {
      VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ci.imageType = VK_IMAGE_TYPE_2D;
      ci.format = format;
      ci.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
      ci.mipLevels = 1;
      ci.arrayLayers = 1;
      ci.samples = VK_SAMPLE_COUNT_1_BIT;
      ci.tiling = VK_IMAGE_TILING_OPTIMAL;
      ci.usage = usage;
      ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (vkCreateImage(g.dev, &ci, nullptr, &out.image) != VK_SUCCESS) {
        return false;
      }
      VkMemoryRequirements req {};
      vkGetImageMemoryRequirements(g.dev, out.image, &req);
      VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      ai.memoryTypeIndex = find_mem(g, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, &out.memory) != VK_SUCCESS ||
          vkBindImageMemory(g.dev, out.image, out.memory, 0) != VK_SUCCESS) {
        destroy_img(g.dev, out);
        return false;
      }
      VkImageViewCreateInfo vi {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = out.image;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = format;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      if (vkCreateImageView(g.dev, &vi, nullptr, &out.view) != VK_SUCCESS) {
        destroy_img(g.dev, out);
        return false;
      }
      return true;
    }

    bool make_buf(const gpu_t &g, buf_res_t &out, VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags mem, bool readback = false) {
      VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      ci.size = bytes;
      ci.usage = usage;
      ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      if (vkCreateBuffer(g.dev, &ci, nullptr, &out.buffer) != VK_SUCCESS) {
        return false;
      }
      VkMemoryRequirements req {};
      vkGetBufferMemoryRequirements(g.dev, out.buffer, &req);
      VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      // §FLAT-MV-READBACK-CACHED（VR 這份同樣要）：CPU 要逐格讀的緩衝優先挑可快取的系統記憶體，挑不到才照 mem 找
      std::uint32_t type_flags[VK_MAX_MEMORY_TYPES] {};
      for (uint32_t i = 0; i < g.mem.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        type_flags[i] = g.mem.memoryTypes[i].propertyFlags;
      }
      ai.memoryTypeIndex = readback ? vk_host_mem::pick_readback(type_flags, g.mem.memoryTypeCount, req.memoryTypeBits) : UINT32_MAX;
      if (ai.memoryTypeIndex == UINT32_MAX) {
        ai.memoryTypeIndex = find_mem(g, req.memoryTypeBits, mem);
      }
      if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, &out.memory) != VK_SUCCESS ||
          vkBindBufferMemory(g.dev, out.buffer, out.memory, 0) != VK_SUCCESS) {
        destroy_buf(g.dev, out);
        return false;
      }
      out.bytes = bytes;
      out.cached = vk_host_mem::is_cached(type_flags, g.mem.memoryTypeCount, ai.memoryTypeIndex);
      if (mem & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        if (vkMapMemory(g.dev, out.memory, 0, req.size, 0, &out.map) != VK_SUCCESS) {
          destroy_buf(g.dev, out);
          return false;
        }
      }
      return true;
    }

    void img_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_l, VkImageLayout new_l, VkAccessFlags src_a, VkAccessFlags dst_a, VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s, uint32_t src_q, uint32_t dst_q) {
      VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.oldLayout = old_l;
      b.newLayout = new_l;
      b.srcAccessMask = src_a;
      b.dstAccessMask = dst_a;
      b.srcQueueFamilyIndex = src_q;
      b.dstQueueFamilyIndex = dst_q;
      b.image = image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdPipelineBarrier(cmd, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    void buf_barrier(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize size, VkAccessFlags src_a, VkAccessFlags dst_a, VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s) {
      VkBufferMemoryBarrier b {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
      b.srcAccessMask = src_a;
      b.dstAccessMask = dst_a;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.buffer = buffer;
      b.size = size;
      vkCmdPipelineBarrier(cmd, src_s, dst_s, 0, 0, nullptr, 1, &b, 0, nullptr);
    }

    struct engine_t {
      gpu_t gpu;
      bool gpu_ok = false;
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer cmd_pass1 = VK_NULL_HANDLE;
      VkCommandBuffer cmd_rest = VK_NULL_HANDLE;
      VkFence fence_pass1 = VK_NULL_HANDLE;
      VkFence fence_rest = VK_NULL_HANDLE;
      uint32_t transition_fail_n = 0;  // §REVIEW-1213 U050#1：layout 轉換失敗次數（log 節流用）
      VkQueryPool queries = VK_NULL_HANDLE;
      VkSampler samp = VK_NULL_HANDLE;
      VkDescriptorPool desc_pool = VK_NULL_HANDLE;
      pipe_t luma, down, search, refine, pack, pack_l3;
      VkDescriptorSet down_l4 = VK_NULL_HANDLE;
      bool pipes = false;

      img_res_t slot_img[3];
      bool slot_ok[3] {};
      uint32_t src_w = 0, src_h = 0;
      VkFormat src_fmt = VK_FORMAT_R8G8B8A8_UNORM;
      bool bgr = false;
      bool sbs = true;

      img_res_t l2, l3[2], l4[2], flow_l4, flow_l3;
      buf_res_t mv_dev, mv_host, stat_dev, stat_host;
      uint32_t l2_w = 0, l2_h = 0, l3_w = 0, l3_h = 0, l4_w = 0, l4_h = 0;
      uint32_t out_w = 0, out_h = 0;
      int cur_src_w = 0, cur_src_h = 0, cur_roi_h = 0;
      bool use_l3 = false;
      int cur_pair = 0;
      bool targets = false;

      cfg_t cfg {};
      bool have_prev = false;
      uint32_t prev_frame_id = 0;
      float prev_rot[4] {0, 0, 0, 1};
      std::chrono::steady_clock::time_point prev_tp {};
      bool auto_off = false;
      bool host_off_notice = false;
      // §FRUC-SRV-STREAK（2026-12-18）：連續停用的級數。原本是 int fail_streak，開場 15 秒後任何一張不慢的幀就歸零
      //（重試後第一張通常不慢），每次停用都只等 60 秒。改成 Windows（§REVIEW-1203 #44）的規則：從最近一次重試或最後一張
      // 慢幀起連續 15 秒不慢才歸零，第二次停用等 180 秒
      fruc_srv_auto::streak_t streak;
      std::chrono::steady_clock::time_point auto_off_until {};
      std::chrono::steady_clock::time_point slow_since {};
      ::vr::mv_dual::late_window_t late_win;  // §VR-MV-AFTER-SEND：向量趕不上影像送出的比例
      std::chrono::steady_clock::time_point first_run {};
      std::chrono::steady_clock::time_point last_log {};

      bool pass1_ready = false;
      bool rest_inflight = false;
      bool dispatched_pair_ok = false;
      video::vr_frame_meta_t dispatched_meta {};
      int dispatched_enc_div = 1;
      std::chrono::steady_clock::time_point dispatched_now {};
      pc_t pending_pc {};

      int video_kbps = 0;  ///< §VR-MV-BUDGET
      ::vr::mv_budget::controller_t budget;
      uint32_t stat_level_switches = 0;  ///< 上一次印 10 秒統計時的累計換級次數
      std::vector<int16_t> vx, vy;
      std::vector<uint8_t> lz4_scratch;
      std::vector<uint8_t> pending;
      uint16_t pending_w = 0, pending_h = 0;
      bool has_pending = false;

      uint64_t stat_frames = 0, stat_low = 0, stat_bytes = 0, stat_rot_skip = 0, stat_game_skip = 0, stat_gpu_n = 0;
      double stat_wait_sum = 0, stat_pack_sum = 0;
      double stat_cpu_sum = 0, stat_cpu_max = 0, stat_gpu_sum = 0, stat_gpu_max = 0;
      uint64_t stat_half_idle = 0;  ///< §VR-MV-HALF：這 10 秒內沒估、沒送的張數
      bool logged_import = false;
      bool logged_tiles = false;
      bool logged_layout = false;
      bool pass1_timed = false;
      bool rest_timed = false;

      ~engine_t() {
        shutdown();
      }

      void shutdown() {
        if (gpu.dev) {
          vkDeviceWaitIdle(gpu.dev);
        }
        destroy_targets();
        for (int i = 0; i < 3; ++i) {
          destroy_img(gpu.dev, slot_img[i]);
          slot_ok[i] = false;
        }
        destroy_pipe(luma);
        destroy_pipe(down);
        destroy_pipe(search);
        destroy_pipe(refine);
        destroy_pipe(pack);
        destroy_pipe(pack_l3);
        pipes = false;
        if (gpu.dev && samp) vkDestroySampler(gpu.dev, samp, nullptr);
        if (gpu.dev && desc_pool) vkDestroyDescriptorPool(gpu.dev, desc_pool, nullptr);
        if (gpu.dev && queries) vkDestroyQueryPool(gpu.dev, queries, nullptr);
        if (gpu.dev && fence_pass1) vkDestroyFence(gpu.dev, fence_pass1, nullptr);
        if (gpu.dev && fence_rest) vkDestroyFence(gpu.dev, fence_rest, nullptr);
        if (gpu.dev && pool) vkDestroyCommandPool(gpu.dev, pool, nullptr);
        samp = VK_NULL_HANDLE;
        desc_pool = VK_NULL_HANDLE;
        queries = VK_NULL_HANDLE;
        fence_pass1 = fence_rest = VK_NULL_HANDLE;
        pool = VK_NULL_HANDLE;
        cmd_pass1 = cmd_rest = VK_NULL_HANDLE;
        destroy_device(gpu);
        gpu_ok = false;
        pass1_ready = false;
        rest_inflight = false;
        targets = false;
        // §REVIEW-1215 R009：重建裝置／關閉後不可再送出上一環算好的向量
        host_off_notice = false;
        late_win.reset();  // 跟 Windows 的 shutdown() 一致：重建後從頭量
        slow_since = {};
        has_pending = false;
        pending.clear();
        pending_w = pending_h = 0;
        have_prev = false;
      }

      void destroy_pipe(pipe_t &p) {
        if (!gpu.dev) {
          p = {};
          return;
        }
        if (p.pipeline) vkDestroyPipeline(gpu.dev, p.pipeline, nullptr);
        if (p.layout) vkDestroyPipelineLayout(gpu.dev, p.layout, nullptr);
        if (p.set_layout) vkDestroyDescriptorSetLayout(gpu.dev, p.set_layout, nullptr);
        if (p.module) vkDestroyShaderModule(gpu.dev, p.module, nullptr);
        p = {};
      }

      void destroy_targets() {
        destroy_img(gpu.dev, l2);
        destroy_img(gpu.dev, l3[0]);
        destroy_img(gpu.dev, l3[1]);
        destroy_img(gpu.dev, l4[0]);
        destroy_img(gpu.dev, l4[1]);
        destroy_img(gpu.dev, flow_l4);
        destroy_img(gpu.dev, flow_l3);
        destroy_buf(gpu.dev, mv_dev);
        destroy_buf(gpu.dev, mv_host);
        destroy_buf(gpu.dev, stat_dev);
        destroy_buf(gpu.dev, stat_host);
        targets = false;
        cur_src_w = cur_src_h = cur_roi_h = 0;
      }

      bool ensure_gpu() {
        if (gpu_ok) {
          return true;
        }
        gpu_ok = create_device(gpu, nullptr);
        if (!gpu_ok) {
          destroy_device(gpu);
          return false;
        }
        if (!init_pipes()) {
          shutdown();
          return false;
        }
        return true;
      }

      bool ensure_gpu_uuid(const uint8_t uuid[16]) {
        if (gpu_ok && uuid_set(uuid) && std::memcmp(gpu.uuid, uuid, 16) != 0) {
          BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] recreating Vulkan device for the capture GPU";
          shutdown();
        }
        if (gpu_ok) {
          return true;
        }
        gpu_ok = create_device(gpu, uuid);
        if (!gpu_ok) {
          destroy_device(gpu);
          return false;
        }
        if (!init_pipes()) {
          shutdown();
          return false;
        }
        return true;
      }

      bool make_pipe(pipe_t &p, const uint32_t *spv, size_t bytes, const VkDescriptorType *types, uint32_t nbind) {
        VkShaderModuleCreateInfo mi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = spv;
        if (vkCreateShaderModule(gpu.dev, &mi, nullptr, &p.module) != VK_SUCCESS) {
          return false;
        }
        std::vector<VkDescriptorSetLayoutBinding> binds(nbind);
        for (uint32_t i = 0; i < nbind; ++i) {
          binds[i].binding = i;
          binds[i].descriptorType = types[i];
          binds[i].descriptorCount = 1;
          binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo sl {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = nbind;
        sl.pBindings = binds.data();
        if (vkCreateDescriptorSetLayout(gpu.dev, &sl, nullptr, &p.set_layout) != VK_SUCCESS) {
          return false;
        }
        VkPushConstantRange range {};
        range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        range.offset = 0;
        range.size = sizeof(pc_t);
        VkPipelineLayoutCreateInfo pl {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &p.set_layout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(gpu.dev, &pl, nullptr, &p.layout) != VK_SUCCESS) {
          return false;
        }
        VkPipelineShaderStageCreateInfo stage {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = p.module;
        stage.pName = "main";
        VkComputePipelineCreateInfo ci {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = stage;
        ci.layout = p.layout;
        if (vkCreateComputePipelines(gpu.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipeline) != VK_SUCCESS) {
          return false;
        }
        VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = desc_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &p.set_layout;
        return vkAllocateDescriptorSets(gpu.dev, &ai, &p.set) == VK_SUCCESS;
      }

      bool init_pipes() {
        VkCommandPoolCreateInfo pool_ci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_ci.queueFamilyIndex = gpu.qf;
        pool_ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (vkCreateCommandPool(gpu.dev, &pool_ci, nullptr, &pool) != VK_SUCCESS) {
          return false;
        }
        VkCommandBufferAllocateInfo alloc {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 2;
        VkCommandBuffer cbs[2] {};
        if (vkAllocateCommandBuffers(gpu.dev, &alloc, cbs) != VK_SUCCESS) {
          return false;
        }
        cmd_pass1 = cbs[0];
        cmd_rest = cbs[1];
        VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(gpu.dev, &fi, nullptr, &fence_pass1) != VK_SUCCESS || vkCreateFence(gpu.dev, &fi, nullptr, &fence_rest) != VK_SUCCESS) {
          return false;
        }
        if (gpu.timestamps) {
          VkQueryPoolCreateInfo qi {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
          qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
          qi.queryCount = 4;
          if (vkCreateQueryPool(gpu.dev, &qi, nullptr, &queries) != VK_SUCCESS) {
            queries = VK_NULL_HANDLE;
            gpu.timestamps = false;
          }
        }
        VkSamplerCreateInfo si {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = VK_FILTER_LINEAR;
        si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(gpu.dev, &si, nullptr, &samp) != VK_SUCCESS) {
          return false;
        }
        VkDescriptorPoolSize sizes[3] {};
        sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[0].descriptorCount = 16;
        sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        sizes[1].descriptorCount = 8;
        sizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        sizes[2].descriptorCount = 8;
        VkDescriptorPoolCreateInfo pi {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 8;
        pi.poolSizeCount = 3;
        pi.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(gpu.dev, &pi, nullptr, &desc_pool) != VK_SUCCESS) {
          return false;
        }
        const VkDescriptorType t_luma[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
        const VkDescriptorType t_down[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
        const VkDescriptorType t_search[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
        const VkDescriptorType t_refine[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
        const VkDescriptorType t_pack[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        const VkDescriptorType t_pack3[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        pipes = make_pipe(luma, k_luma_spv, sizeof(k_luma_spv), t_luma, 2) &&
                make_pipe(down, k_down_spv, sizeof(k_down_spv), t_down, 2) &&
                make_pipe(search, k_search_spv, sizeof(k_search_spv), t_search, 3) &&
                make_pipe(refine, k_refine_spv, sizeof(k_refine_spv), t_refine, 4) &&
                make_pipe(pack, k_pack_spv, sizeof(k_pack_spv), t_pack, 4) &&
                make_pipe(pack_l3, k_pack_l3_spv, sizeof(k_pack_l3_spv), t_pack3, 3);
        if (pipes) {
          VkDescriptorSetAllocateInfo extra {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
          extra.descriptorPool = desc_pool;
          extra.descriptorSetCount = 1;
          extra.pSetLayouts = &down.set_layout;
          pipes = vkAllocateDescriptorSets(gpu.dev, &extra, &down_l4) == VK_SUCCESS;
        }
        if (!pipes) {
          BOOST_LOG(error) << "[VIPLE-VR-FRUC-SRV] compute pipeline creation failed";
        }
        return pipes;
      }

      void write_samp(VkDescriptorSet set, uint32_t binding, VkImageView view) {
        VkDescriptorImageInfo info {samp, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(gpu.dev, 1, &w, 0, nullptr);
      }

      void write_store(VkDescriptorSet set, uint32_t binding, VkImageView view) {
        VkDescriptorImageInfo info {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(gpu.dev, 1, &w, 0, nullptr);
      }

      void write_buf(VkDescriptorSet set, uint32_t binding, VkBuffer buffer, VkDeviceSize bytes) {
        VkDescriptorBufferInfo info {buffer, 0, bytes};
        VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &info;
        vkUpdateDescriptorSets(gpu.dev, 1, &w, 0, nullptr);
      }

      void dispatch_pipe(VkCommandBuffer cmd, pipe_t &p, const pc_t &pc, uint32_t gx, uint32_t gy) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &p.set, 0, nullptr);
        vkCmdPushConstants(cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, std::max(1u, gx), std::max(1u, gy), 1);
      }

      bool import_one(int fd, uint64_t size, img_res_t &out) {
        if (fd < 0 || !gpu.get_fd_props) {
          if (fd >= 0) ::close(fd);
          return false;
        }
        VkMemoryFdPropertiesKHR fd_props {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        const VkResult props_ok = gpu.get_fd_props(gpu.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, fd, &fd_props);
        VkExternalMemoryImageCreateInfo ext {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.pNext = &ext;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = src_fmt;
        ci.extent = {src_w, src_h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(gpu.dev, &ci, nullptr, &out.image) != VK_SUCCESS) {
          ::close(fd);
          return false;
        }
        VkMemoryRequirements req {};
        vkGetImageMemoryRequirements(gpu.dev, out.image, &req);
        VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = out.image;
        VkImportMemoryFdInfoKHR imp {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        imp.pNext = &ded;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        imp.fd = fd;
        VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &imp;
        ai.allocationSize = size > 0 ? size : req.size;
        const uint32_t bits = (props_ok == VK_SUCCESS && fd_props.memoryTypeBits) ? fd_props.memoryTypeBits : req.memoryTypeBits;
        ai.memoryTypeIndex = find_mem(gpu, bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) {
          ai.memoryTypeIndex = find_mem(gpu, bits, 0);
        }
        // §REVIEW-1215 SV-R009：fd 只有在 vkAllocateMemory 成功時才由驅動接手（VK_KHR_external_memory_fd）；
        // 還沒呼叫或呼叫失敗都要自己關。成功之後的失敗分支不可再關。
        if (ai.memoryTypeIndex == UINT32_MAX) {
          ::close(fd);
          destroy_img(gpu.dev, out);
          return false;
        }
        if (vkAllocateMemory(gpu.dev, &ai, nullptr, &out.memory) != VK_SUCCESS) {
          ::close(fd);
          destroy_img(gpu.dev, out);
          return false;
        }
        if (vkBindImageMemory(gpu.dev, out.image, out.memory, 0) != VK_SUCCESS) {
          destroy_img(gpu.dev, out);
          return false;
        }
        VkImageViewCreateInfo vi {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = out.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = src_fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(gpu.dev, &vi, nullptr, &out.view) != VK_SUCCESS) {
          destroy_img(gpu.dev, out);
          return false;
        }
        return true;
      }

      bool ensure_targets(int roi_h) {
        if (targets && cur_src_w == static_cast<int>(src_w) && cur_src_h == static_cast<int>(src_h) && cur_roi_h == roi_h) {
          return true;
        }
        if (src_w < 64 || src_h < 32 || roi_h < 32) {
          return false;
        }
        const uint32_t nw_l4 = std::max<uint32_t>(8u, (src_w / 16u) & ~1u);
        const uint32_t nh_l4 = std::max<uint32_t>(4u, static_cast<uint32_t>(roi_h) / 16u);
        const uint32_t nw_l3 = nw_l4 * 2u;
        const uint32_t nh_l3 = nh_l4 * 2u;
        const uint32_t nw_l2 = nw_l3 * 2u;
        const uint32_t nh_l2 = nh_l3 * 2u;
        bool want_l3 = false;
        uint32_t ow = 0, oh = 0;
        if (nw_l3 <= VRMV_MAX_GRID_W && nh_l3 <= VRMV_MAX_GRID_H) {
          want_l3 = true;
          ow = nw_l3;
          oh = nh_l3;
        } else if (nw_l4 <= VRMV_MAX_GRID_W && nh_l4 <= VRMV_MAX_GRID_H) {
          want_l3 = false;
          ow = nw_l4;
          oh = nh_l4;
        } else {
          BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] grid " << nw_l4 << "x" << nh_l4 << " exceeds codec limit";
          return false;
        }
        if (gpu.dev) vkDeviceWaitIdle(gpu.dev);
        destroy_targets();
        const VkImageUsageFlags luma_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        const VkImageUsageFlags flow_usage = luma_usage;
        const VkDeviceSize mv_bytes = static_cast<VkDeviceSize>(ow) * oh * sizeof(uint32_t);
        if (!make_image(gpu, l2, static_cast<int>(nw_l2), static_cast<int>(nh_l2), VK_FORMAT_R16_SFLOAT, luma_usage) ||
            !make_image(gpu, l3[0], static_cast<int>(nw_l3), static_cast<int>(nh_l3), VK_FORMAT_R16_SFLOAT, luma_usage) ||
            !make_image(gpu, l3[1], static_cast<int>(nw_l3), static_cast<int>(nh_l3), VK_FORMAT_R16_SFLOAT, luma_usage) ||
            !make_image(gpu, l4[0], static_cast<int>(nw_l4), static_cast<int>(nh_l4), VK_FORMAT_R16_SFLOAT, luma_usage) ||
            !make_image(gpu, l4[1], static_cast<int>(nw_l4), static_cast<int>(nh_l4), VK_FORMAT_R16_SFLOAT, luma_usage) ||
            !make_image(gpu, flow_l4, static_cast<int>(nw_l4), static_cast<int>(nh_l4), VK_FORMAT_R16G16B16A16_SFLOAT, flow_usage) ||
            !make_image(gpu, flow_l3, static_cast<int>(nw_l3), static_cast<int>(nh_l3), VK_FORMAT_R16G16B16A16_SFLOAT, flow_usage) ||
            !make_buf(gpu, mv_dev, mv_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
            !make_buf(gpu, mv_host, mv_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true) ||
            !make_buf(gpu, stat_dev, 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
            !make_buf(gpu, stat_host, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true)) {
          destroy_targets();
          return false;
        }
        l2_w = nw_l2;
        l2_h = nh_l2;
        l3_w = nw_l3;
        l3_h = nh_l3;
        l4_w = nw_l4;
        l4_h = nh_l4;
        out_w = ow;
        out_h = oh;
        use_l3 = want_l3;
        cur_src_w = static_cast<int>(src_w);
        cur_src_h = static_cast<int>(src_h);
        cur_roi_h = roi_h;
        have_prev = false;
        targets = true;
        // §REVIEW-1213 U050#1：layout 轉換失敗不可當成功。以前照樣回 true，影像停在 UNDEFINED，
        // 同一幀 dispatch_rest 又去 reset 可能還在佇列上的 cmd_rest（Vulkan 未定義行為，常見是 device lost）。
        if (!transition_targets()) {
          ++transition_fail_n;
          if ((transition_fail_n & (transition_fail_n - 1)) == 0) {  // 1、2、4、8… 次才記，避免每幀洗版
            BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] target layout transition failed (n=" << transition_fail_n << "); no vectors this frame";
          }
          destroy_targets();
          targets = false;
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] grid configured: " << out_w << "x" << out_h << (use_l3 ? " (1/8)" : " (1/16 fallback)")
                        << ", readback=" << (mv_host.cached && stat_host.cached ? "cached" : "uncached");
        return true;
      }

      // §REVIEW-1213 U050#1：回傳是否真的完成。submit 成功但 1 秒內等不到時，先 vkDeviceWaitIdle
      // 確定這份工作結束（與 finish_rest 的逾時處理相同），之後才允許任何人 reset cmd_rest。
      bool transition_targets() {
        if (vkResetCommandBuffer(cmd_rest, 0) != VK_SUCCESS) {
          return false;
        }
        VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd_rest, &bi) != VK_SUCCESS) {
          return false;
        }
        img_res_t *imgs[] = {&l2, &l3[0], &l3[1], &l4[0], &l4[1], &flow_l4, &flow_l3};
        for (auto *img : imgs) {
          img_barrier(cmd_rest, img->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
        }
        if (vkEndCommandBuffer(cmd_rest) != VK_SUCCESS) {
          return false;
        }
        VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_rest;
        if (vkResetFences(gpu.dev, 1, &fence_rest) != VK_SUCCESS) {
          return false;
        }
        if (vkQueueSubmit(gpu.queue, 1, &si, fence_rest) != VK_SUCCESS) {
          return false;
        }
        const VkResult waited = vkWaitForFences(gpu.dev, 1, &fence_rest, VK_TRUE, 1'000'000'000ull);
        if (waited == VK_SUCCESS) {
          return true;
        }
        // 逾時（或裝置遺失）：等到佇列真的空了才返回，cmd_rest 不再 pending；即使這樣也回失敗。
        vkDeviceWaitIdle(gpu.dev);
        return false;
      }

      void log_stats(std::chrono::steady_clock::time_point now) {
        if (last_log == std::chrono::steady_clock::time_point {}) {
          last_log = now;
          return;
        }
        const double secs = std::chrono::duration<double>(now - last_log).count();
        if (secs < 10.0) {
          return;
        }
        const double avg_wait = stat_frames > 0 ? (stat_wait_sum / static_cast<double>(stat_frames)) : 0.0;
        const double avg_pack = stat_frames > 0 ? (stat_pack_sum / static_cast<double>(stat_frames)) : 0.0;
        const double avg_cpu = stat_frames > 0 ? (stat_cpu_sum / static_cast<double>(stat_frames)) : 0.0;
        const double avg_gpu = stat_gpu_n > 0 ? (stat_gpu_sum / static_cast<double>(stat_gpu_n)) : 0.0;
        const double avg_kbps = secs > 0.0 ? (static_cast<double>(stat_bytes) * 8.0 / 1000.0 / secs) : 0.0;
        BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] server 10s: frames=" << stat_frames
                        << " grid=" << out_w << "x" << out_h
                        << " auto_off=" << (auto_off ? 1 : 0)
                        << " low_conf=" << stat_low
                        << " rot_skip=" << stat_rot_skip
                        << " gamemv_skip=" << stat_game_skip
                        << " gpu_q_avg=" << avg_gpu << "ms gpu_q_max=" << stat_gpu_max << "ms"
                        << " wait_avg=" << avg_wait << "ms pack_avg=" << avg_pack << "ms"
                        << " cpu_avg=" << avg_cpu << "ms cpu_max=" << stat_cpu_max << "ms"
                        << " mv_kbps=" << avg_kbps
                        << " level=" << budget.level()
                        << " budget_kbps=" << budget.budget()
                        << " video_kbps=" << budget.video_kbps()
                        << " level_switches=" << (budget.switches() - stat_level_switches)
                        // §VR-MV-HALF：這 10 秒有幾張是全速（沒估、沒送）；沒有就不印，其他場次這一行不變
                        << (stat_half_idle > 0 ? " half_idle=" + std::to_string(stat_half_idle) : std::string());
        stat_half_idle = 0;
        stat_level_switches = budget.switches();
        last_log = now;
        stat_frames = stat_low = stat_bytes = stat_rot_skip = stat_game_skip = stat_gpu_n = 0;
        stat_wait_sum = stat_pack_sum = stat_cpu_sum = stat_cpu_max = stat_gpu_sum = stat_gpu_max = 0;
      }

      void harvest_gpu() {
        if (!gpu.timestamps || !queries || !pass1_timed || !rest_timed) {
          pass1_timed = rest_timed = false;
          return;
        }
        uint64_t ts[4] {};
        if (vkGetQueryPoolResults(gpu.dev, queries, 0, 4, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
          pass1_timed = rest_timed = false;
          return;
        }
        double ms = 0;
        if (ts[1] >= ts[0]) {
          ms += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(gpu.timestamp_period) / 1.0e6;
        }
        if (ts[3] >= ts[2]) {
          ms += static_cast<double>(ts[3] - ts[2]) * static_cast<double>(gpu.timestamp_period) / 1.0e6;
        }
        stat_gpu_sum += ms;
        stat_gpu_max = std::max(stat_gpu_max, ms);
        ++stat_gpu_n;
        pass1_timed = rest_timed = false;
      }

      void finish_rest() {
        if (!rest_inflight) {
          return;
        }
        rest_inflight = false;
        const auto t_wait0 = std::chrono::steady_clock::now();
        const VkResult waited = vkWaitForFences(gpu.dev, 1, &fence_rest, VK_TRUE, 1'000'000'000ull);
        const auto t_wait1 = std::chrono::steady_clock::now();
        const double wait_ms = std::chrono::duration<double, std::milli>(t_wait1 - t_wait0).count();
        if (waited != VK_SUCCESS) {
          BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] rest pass wait failed";
          vkDeviceWaitIdle(gpu.dev);
          pass1_ready = false;
          return;
        }
        const bool pair_ok = dispatched_pair_ok;
        const video::vr_frame_meta_t meta = dispatched_meta;
        const int enc_div = dispatched_enc_div;
        const auto now = dispatched_now;
        const auto t_cpu0 = std::chrono::steady_clock::now();
        const uint32_t n_cells = out_w * out_h;
        vx.resize(n_cells);
        vy.resize(n_cells);
        uint32_t stats[4] {0, 0, 0, 0};
        bool mapped_mv = false;
        if (stat_host.map) {
          std::memcpy(stats, stat_host.map, sizeof(stats));
        }
        if (mv_host.map) {
          const auto *src = static_cast<const uint32_t *>(mv_host.map);
          for (uint32_t i = 0; i < n_cells; ++i) {
            const uint32_t p = src[i];
            vx[i] = static_cast<int16_t>(static_cast<uint16_t>(p & 0xFFFFu));
            vy[i] = static_cast<int16_t>(static_cast<uint16_t>((p >> 16) & 0xFFFFu));
          }
          mapped_mv = true;
        }
        if (cfg.test_delay_ms > 0) {
          const double elapsed_s = std::chrono::duration<double>(now - first_run).count();
          if (cfg.test_delay_secs <= 0 || elapsed_s < static_cast<double>(cfg.test_delay_secs)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(cfg.test_delay_ms));
          }
        }
        const bool low_conf = pair_ok && is_low_confidence_frame(n_cells, stats[0], stats[1], stats[2], stats[3]);
        if (low_conf || !pair_ok) {
          std::fill(vx.begin(), vx.end(), static_cast<int16_t>(0));
          std::fill(vy.begin(), vy.end(), static_cast<int16_t>(0));
          if (low_conf) {
            ++stat_low;
          }
        }
        uint8_t codec_flags = ::vr::mv_codec::k_flag_server_assist | ::vr::mv_codec::k_flag_head_rot_subtracted;
        if (!pair_ok || low_conf) {
          codec_flags |= ::vr::mv_codec::k_flag_reset;
        }
        double reduce_ms = 0.0;  // §VR-MV-BUDGET：省流量多花的 CPU，不算進下面的自動停用（那是在看 GPU 跟不跟得上）
        if (mapped_mv) {
          std::vector<uint8_t> comp;
          uint16_t gw = 0, gh = 0;
          const auto t_enc0 = std::chrono::steady_clock::now();
          const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
          budget.set_rate(video_kbps, cfg.fps / std::max(1, enc_div), now_us);
          const bool encoded = ::vr::mv_codec::encode_budgeted(budget, now_us, static_cast<uint16_t>(out_w), static_cast<uint16_t>(out_h), codec_flags, vx.data(), vy.data(), comp, gw, gh, &lz4_scratch);
          if (budget.level() > 0) {
            reduce_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_enc0).count();
          }
          if (encoded) {
            pending = std::move(comp);
            pending_w = gw;
            pending_h = gh;
            has_pending = true;
            stat_bytes += pending.size();
          }
        }
        harvest_gpu();
        const double pack_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_cpu0).count();
        const double cpu_ms = wait_ms + pack_ms;
        const double dt_ms = (prev_tp != std::chrono::steady_clock::time_point {}) ? std::chrono::duration<double, std::milli>(now - prev_tp).count() : 0.0;
        ++stat_frames;
        stat_wait_sum += wait_ms;
        stat_pack_sum += pack_ms;
        stat_cpu_sum += cpu_ms;
        stat_cpu_max = std::max(stat_cpu_max, cpu_ms);
        const int eff_fps = std::max(15, cfg.fps / std::max(1, enc_div));
        const double interval_ms = 1000.0 / static_cast<double>(eff_fps);
        // §VR-MV-AFTER-SEND：這段收尾現在排在影像送出之後，cpu_ms 就是「影像送出到向量好」。送出端最多等 2 ms
        // （stream.cpp 的 wait_ready），比 k_late_ms 晚的向量算完也沒人送；門檻（一張間隔的四成）比這個寬，
        // 中間那一段每張都白算、頭盔卻一直等不到。一秒內超過四分之一來不及就算超標，照下面 15 秒的規則停用，讓頭盔自己估
        const bool too_late = late_win.on_picture(std::chrono::duration<double>(now.time_since_epoch()).count(), cpu_ms);
        if (late_win.restarted) {
          slow_since = {};  // 中斷過（遊戲自己的向量接手了一段、重建裝置）：中斷前累積的「已經慢了幾秒」不算連續
        }
        const bool over_budget = too_late || (cpu_ms - reduce_ms > 0.40 * interval_ms) || (dt_ms > 1.25 * interval_ms && dt_ms < 250.0);
        if (over_budget) {
          streak.on_slow(now);
          if (slow_since == std::chrono::steady_clock::time_point {}) {
            slow_since = now;
          } else if (std::chrono::duration<double>(now - slow_since).count() >= 15.0) {
            auto_off = true;
            const double cool = streak.on_disable();  // §FRUC-SRV-AUTO-SPLIT：60／180／300 秒（fruc_srv_auto_off.h）
            auto_off_until = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(cool));
            host_off_notice = true;
            BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] auto_off triggered (cpu=" << cpu_ms
                               << "ms, dt=" << dt_ms << "ms, budget=" << (0.40 * interval_ms)
                               << "ms, late=" << (too_late ? 1 : 0)
                               << ", streak=" << streak.streak << ", cooldown=" << cool << "s)";
          }
        } else {
          slow_since = {};
          if (streak.on_good(now)) {
            BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] stable for 15 s since the last retry or slow frame; cooldown back to 60 s";
          }
        }
        cur_pair ^= 1;
        have_prev = meta.valid;
        prev_frame_id = static_cast<uint32_t>(meta.frame_id);
        std::memcpy(prev_rot, meta.rot, sizeof(prev_rot));
        prev_tp = now;
        pass1_ready = false;
        log_stats(now);
      }
    };

    void close_fds(int fds[3]) {
      if (fds == nullptr) {
        return;
      }
      for (int i = 0; i < 3; ++i) {
        if (fds[i] >= 0) {
          ::close(fds[i]);
          fds[i] = -1;
        }
      }
    }

  }  // namespace

  struct estimator_t::impl_t: engine_t {};

  estimator_t::estimator_t():
      impl_(new impl_t) {
  }

  estimator_t::~estimator_t() {
    delete impl_;
    impl_ = nullptr;
  }

  void estimator_t::configure(const cfg_t &cfg) {
    if (impl_) {
      impl_->cfg = cfg;
    }
  }

  void estimator_t::set_video_kbps(int kbps) {
    if (impl_) {
      impl_->video_kbps = kbps;
    }
  }

  void estimator_t::shutdown() {
    if (impl_) {
      impl_->shutdown();
    }
  }

  bool estimator_t::import_ring(int fds[3], const uint64_t sizes[3], uint32_t width, uint32_t height, uint32_t vk_format, int layout, const uint8_t uuid[16]) {
    if (!impl_) {
      close_fds(fds);
      return false;
    }
    engine_t &e = *impl_;
    if (!e.ensure_gpu_uuid(uuid)) {
      close_fds(fds);
      return false;
    }
    if (e.rest_inflight) {
      e.finish_rest();
    }
    // §REVIEW-1215 R009：換來源環前丟掉上一張還沒被 take() 取走的向量與網格尺寸，避免舊環結果送給新環
    e.has_pending = false;
    e.pending.clear();
    e.pending_w = e.pending_h = 0;
    if (e.gpu.dev) {
      vkDeviceWaitIdle(e.gpu.dev);
    }
    for (int i = 0; i < 3; ++i) {
      destroy_img(e.gpu.dev, e.slot_img[i]);
      e.slot_ok[i] = false;
    }
    e.src_w = width;
    e.src_h = height;
    e.sbs = layout == 0;
    e.bgr = vk_format == 44;
    e.src_fmt = e.bgr ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    if (vk_format != 0 && vk_format != 37 && vk_format != 44) {
      BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] vk_format=" << vk_format << " treated as RGBA";
      e.src_fmt = VK_FORMAT_R8G8B8A8_UNORM;
      e.bgr = false;
    }
    bool ok = width >= 64 && height >= 32;
    for (int i = 0; i < 3 && ok; ++i) {
      ok = e.import_one(fds ? fds[i] : -1, sizes ? sizes[i] : 0, e.slot_img[i]);
      if (fds) {
        fds[i] = -1;
      }
      e.slot_ok[i] = ok;
    }
    if (!ok) {
      close_fds(fds);
      for (int i = 0; i < 3; ++i) {
        destroy_img(e.gpu.dev, e.slot_img[i]);
        e.slot_ok[i] = false;
      }
      BOOST_LOG(error) << "[VIPLE-VR-FRUC-SRV] opaque fd import failed";
      return false;
    }
    if (!e.logged_import) {
      e.logged_import = true;
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] imported capture ring " << width << "x" << height
                      << " bgr=" << (e.bgr ? 1 : 0) << " sbs=" << (e.sbs ? 1 : 0);
    }
    e.have_prev = false;
    e.targets = false;
    return true;
  }

  bool estimator_t::prepare_source(uint32_t slot, const video::vr_frame_meta_t &meta, int enc_div, bool has_game_mv, int enc_w, int enc_h) {
    if (!impl_ || !impl_->gpu_ok || !impl_->pipes) {
      return false;
    }
    engine_t &e = *impl_;
    if (e.rest_inflight) {
      e.finish_rest();
      e.has_pending = false;
      e.pending.clear();
    }
    e.pass1_ready = false;
    const auto now = std::chrono::steady_clock::now();
    if (e.first_run == std::chrono::steady_clock::time_point {}) {
      e.first_run = now;
      e.last_log = now;
    }
    if (e.cfg.mode <= 0) {
      return false;
    }
    if (enc_div <= 0) {
      // §VR-MV-HALF：只要「半速時的向量」的場次在全速期間（vr/vr_mv_half.h 的 stage_div＝0）。不碰 GPU、不送；
      // 上一張參考與計時基準作廢，還沒取走的結果丟掉——切到半速後的第一張沒有參考，只送歸零標記
      e.have_prev = false;
      e.prev_tp = {};
      e.slow_since = {};
      e.late_win.reset();
      e.has_pending = false;
      ++e.stat_half_idle;
      e.log_stats(now);
      return false;
    }
    if (has_game_mv && e.cfg.mode != 2) {
      ++e.stat_game_skip;
      e.have_prev = false;
      e.log_stats(now);
      return false;
    }
    if (e.auto_off) {
      if (now < e.auto_off_until) {
        e.log_stats(now);
        return false;
      }
      e.auto_off = false;
      e.host_off_notice = false;  // 又開始算向量了，還沒送出的停用通知作廢
      e.slow_since = {};
      e.late_win.reset();
      e.have_prev = false;
      e.streak.on_retry(now);
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] retrying after cooldown (streak=" << e.streak.streak << ")";
    }
    if (!e.sbs) {
      if (!e.logged_layout) {
        e.logged_layout = true;
        BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] separate-eye capture is not an SBS image; vectors stay off";
      }
      return false;
    }
    if (slot > 2 || !e.slot_ok[slot]) {
      return false;
    }
    int tw = e.cfg.tile_w;
    int th = e.cfg.tile_h;
    if (tw > 0 && th > 0 && enc_w > 0 && enc_h > 0) {
      const double ra = static_cast<double>(e.src_w) / static_cast<double>(std::max(1u, e.src_h));
      const double ea = static_cast<double>(enc_w) / static_cast<double>(enc_h);
      if (std::abs(ra - ea) / std::max(ea, 1e-6) > 0.05) {
        if (!e.logged_tiles) {
          e.logged_tiles = true;
          BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] ring aspect differs from encode; ignoring tiles";
        }
        tw = th = 0;
      } else {
        tw = std::max(1, tw * static_cast<int>(e.src_w) / enc_w);
        th = std::max(1, th * static_cast<int>(e.src_h) / enc_h);
      }
    }
    const bool is_tiles = tw > 0 && th > 0 && static_cast<int>(e.src_h) >= th * 2;
    const int roi_h = is_tiles ? th : static_cast<int>(e.src_h);
    if (!e.logged_tiles && (e.cfg.tile_w > 0 || e.cfg.tile_h > 0)) {
      e.logged_tiles = true;
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] tiles " << (is_tiles ? "on" : "off")
                      << " roi_h=" << roi_h << " src=" << e.src_w << "x" << e.src_h;
    }
    if (!e.ensure_targets(roi_h)) {
      return false;
    }

    bool pair_ok = false;
    float wvec[4] {0, 0, 0, 0};
    if (e.have_prev && meta.valid) {
      const bool frame_contiguous = meta.frame_id == 0 || e.prev_frame_id == 0 || (meta.frame_id >= e.prev_frame_id && meta.frame_id - e.prev_frame_id <= 3);
      if (frame_contiguous) {
        const float *a = e.prev_rot;
        const float *b = meta.rot;
        const float ax = -a[0], ay = -a[1], az = -a[2], aw = a[3];
        float d0 = aw * b[0] + ax * b[3] + ay * b[2] - az * b[1];
        float d1 = aw * b[1] - ax * b[2] + ay * b[3] + az * b[0];
        float d2 = aw * b[2] + ax * b[1] - ay * b[0] + az * b[3];
        float d3 = aw * b[3] - ax * b[0] - ay * b[1] - az * b[2];
        if (d3 < 0.0f) {
          d0 = -d0;
          d1 = -d1;
          d2 = -d2;
          d3 = -d3;
        }
        if (d3 > 0.9962f) {
          wvec[0] = 2.0f * d0;
          wvec[1] = 2.0f * d1;
          wvec[2] = 2.0f * d2;
          pair_ok = true;
        } else {
          ++e.stat_rot_skip;
        }
      }
    }
    const bool foveated = !is_tiles && meta.foveated && e.cfg.fovea_pct > 100 && e.cfg.fovea_pct <= 250;
    const float fov_a = foveated ? (100.0f / static_cast<float>(e.cfg.fovea_pct)) : 1.0f;
    const float fov_u0 = (foveated && e.cfg.fovea_inset_u0 >= 1000 && e.cfg.fovea_inset_u0 <= 9000) ? (static_cast<float>(e.cfg.fovea_inset_u0) / 10000.0f) : 0.0f;
    const float cx_l = (meta.fovea_centre[0][0] > 0.05f && meta.fovea_centre[0][0] < 0.95f) ? meta.fovea_centre[0][0] : e.cfg.cx_l;
    const float cx_r = (meta.fovea_centre[1][0] > 0.05f && meta.fovea_centre[1][0] < 0.95f) ? meta.fovea_centre[1][0] : e.cfg.cx_r;
    const float cy_l = (meta.fovea_centre[0][1] > 0.05f && meta.fovea_centre[0][1] < 0.95f) ? meta.fovea_centre[0][1] : e.cfg.cy_l;
    const float cy_r = (meta.fovea_centre[1][1] > 0.05f && meta.fovea_centre[1][1] < 0.95f) ? meta.fovea_centre[1][1] : e.cfg.cy_r;
    pc_t pc {};
    pc.src_w = e.src_w;
    pc.src_h = e.src_h;
    pc.roi_h = static_cast<uint32_t>(roi_h);
    pc.l2_w = e.l2_w;
    pc.l2_h = e.l2_h;
    pc.l3_w = e.l3_w;
    pc.l3_h = e.l3_h;
    pc.l4_w = e.l4_w;
    pc.l4_h = e.l4_h;
    pc.flags = (pair_ok ? 2u : 0u) | (foveated ? 4u : 0u) | (e.bgr ? 8u : 0u);
    pc.fv[0] = fov_a;
    pc.fv[1] = cx_l;
    pc.fv[2] = cx_r;
    pc.fv[3] = cy_l;
    pc.cyR = cy_r;
    pc.fu = fov_u0;
    pc.tan_w = std::max(0.5f, e.cfg.tan_w);
    pc.tan_h = std::max(0.5f, e.cfg.tan_h);
    std::memcpy(pc.wvec, wvec, sizeof(wvec));
    e.pending_pc = pc;
    e.dispatched_pair_ok = pair_ok;
    e.dispatched_meta = meta;
    e.dispatched_enc_div = enc_div;
    e.dispatched_now = now;

    e.write_samp(e.luma.set, 0, e.slot_img[slot].view);
    e.write_store(e.luma.set, 1, e.l2.view);
    vkResetCommandBuffer(e.cmd_pass1, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(e.cmd_pass1, &bi) != VK_SUCCESS) {
      return false;
    }
    e.pass1_timed = false;
    if (e.gpu.timestamps && e.queries) {
      vkCmdResetQueryPool(e.cmd_pass1, e.queries, 0, 2);
      vkCmdWriteTimestamp(e.cmd_pass1, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, e.queries, 0);
      e.pass1_timed = true;
    }
    img_barrier(e.cmd_pass1, e.slot_img[slot].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_EXTERNAL, e.gpu.qf);
    e.dispatch_pipe(e.cmd_pass1, e.luma, pc, div16(e.l2_w), div16(e.l2_h));
    if (e.pass1_timed) {
      vkCmdWriteTimestamp(e.cmd_pass1, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, e.queries, 1);
    }
    if (vkEndCommandBuffer(e.cmd_pass1) != VK_SUCCESS) {
      return false;
    }
    vkResetFences(e.gpu.dev, 1, &e.fence_pass1);
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &e.cmd_pass1;
    if (vkQueueSubmit(e.gpu.queue, 1, &si, e.fence_pass1) != VK_SUCCESS) {
      return false;
    }
    if (vkWaitForFences(e.gpu.dev, 1, &e.fence_pass1, VK_TRUE, 1'000'000'000ull) != VK_SUCCESS) {
      BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] pass1 wait failed";
      vkDeviceWaitIdle(e.gpu.dev);
      return false;
    }
    e.pass1_ready = true;
    return true;
  }

  void estimator_t::dispatch_rest() {
    if (!impl_ || !impl_->pass1_ready) {
      return;
    }
    engine_t &e = *impl_;
    e.pass1_ready = false;
    const int cur = e.cur_pair;
    const int prev = cur ^ 1;
    const bool pair_ok = e.dispatched_pair_ok;
    pc_t pc = e.pending_pc;
    e.write_samp(e.down.set, 0, e.l2.view);
    e.write_store(e.down.set, 1, e.l3[cur].view);
    e.write_samp(e.down_l4, 0, e.l3[cur].view);
    e.write_store(e.down_l4, 1, e.l4[cur].view);
    e.write_samp(e.search.set, 0, e.l4[cur].view);
    e.write_samp(e.search.set, 1, e.l4[pair_ok ? prev : cur].view);
    e.write_store(e.search.set, 2, e.flow_l4.view);
    e.write_samp(e.refine.set, 0, e.l3[cur].view);
    e.write_samp(e.refine.set, 1, e.l3[pair_ok ? prev : cur].view);
    e.write_samp(e.refine.set, 2, e.flow_l4.view);
    e.write_store(e.refine.set, 3, e.flow_l3.view);
    if (e.use_l3) {
      e.write_samp(e.pack_l3.set, 0, e.flow_l3.view);
      e.write_buf(e.pack_l3.set, 1, e.mv_dev.buffer, e.mv_dev.bytes);
      e.write_buf(e.pack_l3.set, 2, e.stat_dev.buffer, 16);
    } else {
      e.write_samp(e.pack.set, 0, e.flow_l3.view);
      e.write_samp(e.pack.set, 1, e.flow_l4.view);
      e.write_buf(e.pack.set, 2, e.mv_dev.buffer, e.mv_dev.bytes);
      e.write_buf(e.pack.set, 3, e.stat_dev.buffer, 16);
    }
    vkResetCommandBuffer(e.cmd_rest, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(e.cmd_rest, &bi) != VK_SUCCESS) {
      return;
    }
    e.rest_timed = false;
    if (e.gpu.timestamps && e.queries) {
      vkCmdResetQueryPool(e.cmd_rest, e.queries, 2, 2);
      vkCmdWriteTimestamp(e.cmd_rest, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, e.queries, 2);
      e.rest_timed = true;
    }
    img_barrier(e.cmd_rest, e.l2.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    pc.d_src_w = e.l2_w;
    pc.d_src_h = e.l2_h;
    pc.d_dst_w = e.l3_w;
    pc.d_dst_h = e.l3_h;
    e.dispatch_pipe(e.cmd_rest, e.down, pc, div16(e.l3_w), div16(e.l3_h));
    img_barrier(e.cmd_rest, e.l3[cur].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    pc.d_src_w = e.l3_w;
    pc.d_src_h = e.l3_h;
    pc.d_dst_w = e.l4_w;
    pc.d_dst_h = e.l4_h;
    vkCmdBindPipeline(e.cmd_rest, VK_PIPELINE_BIND_POINT_COMPUTE, e.down.pipeline);
    vkCmdBindDescriptorSets(e.cmd_rest, VK_PIPELINE_BIND_POINT_COMPUTE, e.down.layout, 0, 1, &e.down_l4, 0, nullptr);
    vkCmdPushConstants(e.cmd_rest, e.down.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(e.cmd_rest, std::max(1u, div16(e.l4_w)), std::max(1u, div16(e.l4_h)), 1);
    img_barrier(e.cmd_rest, e.l4[cur].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    e.dispatch_pipe(e.cmd_rest, e.search, e.pending_pc, div16(e.l4_w), div16(e.l4_h));
    img_barrier(e.cmd_rest, e.flow_l4.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    e.dispatch_pipe(e.cmd_rest, e.refine, e.pending_pc, div16(e.l3_w), div16(e.l3_h));
    img_barrier(e.cmd_rest, e.flow_l3.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    vkCmdFillBuffer(e.cmd_rest, e.stat_dev.buffer, 0, 16, 0);
    buf_barrier(e.cmd_rest, e.stat_dev.buffer, 16, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (e.use_l3) {
      e.dispatch_pipe(e.cmd_rest, e.pack_l3, e.pending_pc, div16(e.out_w), div16(e.out_h));
    } else {
      e.dispatch_pipe(e.cmd_rest, e.pack, e.pending_pc, div16(e.out_w), div16(e.out_h));
    }
    buf_barrier(e.cmd_rest, e.mv_dev.buffer, e.mv_dev.bytes, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    buf_barrier(e.cmd_rest, e.stat_dev.buffer, 16, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferCopy copy {};
    copy.size = e.mv_dev.bytes;
    vkCmdCopyBuffer(e.cmd_rest, e.mv_dev.buffer, e.mv_host.buffer, 1, &copy);
    copy.size = 16;
    vkCmdCopyBuffer(e.cmd_rest, e.stat_dev.buffer, e.stat_host.buffer, 1, &copy);
    buf_barrier(e.cmd_rest, e.mv_host.buffer, e.mv_host.bytes, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    buf_barrier(e.cmd_rest, e.stat_host.buffer, 16, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    if (e.rest_timed) {
      vkCmdWriteTimestamp(e.cmd_rest, VK_PIPELINE_STAGE_TRANSFER_BIT, e.queries, 3);
    }
    if (vkEndCommandBuffer(e.cmd_rest) != VK_SUCCESS) {
      return;
    }
    vkResetFences(e.gpu.dev, 1, &e.fence_rest);
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &e.cmd_rest;
    if (vkQueueSubmit(e.gpu.queue, 1, &si, e.fence_rest) != VK_SUCCESS) {
      return;
    }
    e.rest_inflight = true;
  }

  std::shared_ptr<video::vr_game_mv_job_t> estimator_t::begin_job() {
    if (!impl_ || !impl_->gpu_ok || !impl_->pipes) {
      return nullptr;
    }
    engine_t &e = *impl_;
    if (e.pass1_ready || e.rest_inflight) {
      return std::make_shared<video::vr_game_mv_job_t>();
    }
    if (e.host_off_notice) {
      e.host_off_notice = false;
      e.has_pending = false;  // 停用前算好的最後一筆不要再送：client 看到向量會以為又恢復了
      e.pending.clear();
      auto job = std::make_shared<video::vr_game_mv_job_t>();
      const auto marker = ::vr::mv_codec::make_host_off_marker();
      job->compressed.assign(marker.begin(), marker.end());
      job->state.store(video::vr_game_mv_job_t::ready, std::memory_order_release);
      return job;
    }
    if (e.has_pending) {
      return std::make_shared<video::vr_game_mv_job_t>();
    }
    return nullptr;
  }

  void estimator_t::finish_job(const std::shared_ptr<video::vr_game_mv_job_t> &job) {
    // 若 begin_job() 已標成 ready（停用通知），不可再寫入 job->compressed 或 state（廣播執行緒可能正在讀）
    const bool need_complete = job && job->state.load(std::memory_order_acquire) == video::vr_game_mv_job_t::pending;
    if (!impl_ || !impl_->gpu_ok || !impl_->pipes) {
      if (need_complete) {
        job->state.store(video::vr_game_mv_job_t::failed, std::memory_order_release);
      }
      return;
    }
    engine_t &e = *impl_;
    if (e.pass1_ready && !e.rest_inflight) {
      if (need_complete) {
        dispatch_rest();
      } else {
        e.pass1_ready = false;
        e.have_prev = false;
        e.prev_tp = {};
      }
    }
    if (e.rest_inflight) {
      // 即使 job 為 nullptr 也要收尾：統計、參考影像更新與自動停用判斷都在 finish_rest() 裡
      e.finish_rest();
    }
    if (!need_complete) {
      e.has_pending = false;
      e.pending.clear();
      return;
    }
    // 剛才的收尾如果觸發了停用，通知不在這裡送：這一張多半已經超過送出端等待的 2 ms，塞進來幾乎一定沒人讀，
    // 之後又不再估、也就不會再有機會送。留給下一張的 begin_job()，它在影像送出前就是 ready，一定送得到。
    // 這一張照送剛算好的向量
    if (e.has_pending && !e.pending.empty()) {
      job->compressed = std::move(e.pending);
      e.has_pending = false;
      job->state.store(video::vr_game_mv_job_t::ready, std::memory_order_release);
      return;
    }
    e.has_pending = false;
    job->state.store(video::vr_game_mv_job_t::failed, std::memory_order_release);
  }

  bool available() {
    // nvhttp（協商 srv_fruc）與 stream（同意 F_GAME_MV）兩條執行緒都會問：只探測一次，靜態初始化是執行緒安全的。
    static const bool ok = [] {
      gpu_t g;
      const bool r = create_device(g, nullptr);
      destroy_device(g);
      if (!r) {
        BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] Vulkan compute unavailable; srv_fruc stays off";
      }
      return r;
    }();
    return ok;
  }

}  // namespace platf::vr_mv_vk
