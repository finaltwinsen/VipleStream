/**
 * @file src/platform/linux/flat_fruc_mv_vk.cpp
 * @brief §FLAT-FRUC-SRV：Linux server 用自己的 Vulkan compute 裝置算平面向量。
 *
 * 不跟 VAAPI／NVENC／Vulkan 編碼器共用佇列，所以每條桌面編碼路徑都能算。
 * 優先把擷取 dmabuf 匯入成可採樣的影像；匯入失敗且 modifier 是 linear／invalid 時 mmap 上傳；
 * RAM／X11 路徑本來就是 CPU 像素，直接上傳。掃瞄輸出是 tiled、又沒有 CPU 像素時這一張不附向量
 * （client 2 秒收不到就停補、改收完整幀率）。游標是另一張平面，不進向量。
 */
#include "flat_fruc_mv_vk.h"

#include "flat_mv_gpu_hint.h"
#include "graphics.h"
#include "src/config.h"
#include "src/flat_fruc_gpu_policy.h"
#include "src/flat_mv_layout.h"
#include "src/flat_mv_session_policy.h"
#include "src/flat_mv_wire.h"
#include "src/fruc_srv_auto_off.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/vk_device_pick.h"
#include "src/vk_host_mem_pick.h"

#include <vulkan/vulkan.h>
#include <drm_fourcc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#if defined(__FreeBSD__)
  #include <sys/types.h>
#else
  #include <sys/sysmacros.h>  // §FLAT-MV-GPU-ALIGN：major()／minor()，只在這個檔用
#endif
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::literals;

static const uint32_t k_luma_spv[] =
#include "shaders/flat_mv_luma.spv.inc"
  ;
static const uint32_t k_down_spv[] =
#include "shaders/flat_mv_down.spv.inc"
  ;
static const uint32_t k_search_spv[] =
#include "shaders/flat_mv_search.spv.inc"
  ;
static const uint32_t k_refine_spv[] =
#include "shaders/flat_mv_refine.spv.inc"
  ;
static const uint32_t k_final_spv[] =
#include "shaders/flat_mv_final.spv.inc"
  ;
static const uint32_t k_pack_spv[] =
#include "shaders/flat_mv_pack.spv.inc"
  ;

namespace platf::flat_mv_vk {
  namespace {

    struct pc_t {
      uint32_t src_w, src_h;
      uint32_t dst_w, dst_h;
      uint32_t grid_w, grid_h;
      int32_t r3;
      int32_t level;
      float lam;
      float step;
      uint32_t linear_in;
      uint32_t flags;
      int32_t origin_x, origin_y;
      uint32_t cap_w, cap_h;
      uint32_t y_invert;
      uint32_t pad;
    };
    static_assert(sizeof(pc_t) == 72, "flat mv push constant must match the GLSL block");
    static_assert(offsetof(pc_t, origin_x) == 48, "origin must sit at byte 48");
    static_assert(offsetof(pc_t, y_invert) == 64, "yInvert must sit at byte 64");

    /// §FLAT-MV-GPU-ALIGN：一張可用的實體裝置（格式、佇列都合），順序＝Vulkan 列舉順序
    struct cand_dev_t {
      VkPhysicalDevice phys = VK_NULL_HANDLE;
      uint32_t qf = 0;
      bool timestamps = false;
      float timestamp_period = 1.f;
      vk_device_pick::cand_t id;
    };

    struct gpu_t {
      VkInstance instance = VK_NULL_HANDLE;
      VkPhysicalDevice phys = VK_NULL_HANDLE;
      VkDevice dev = VK_NULL_HANDLE;
      VkQueue queue = VK_NULL_HANDLE;
      uint32_t qf = 0;
      float timestamp_period = 1.f;
      bool timestamps = false;
      bool modifier_ok = false;
      bool integrated = false;  ///< §FRUC-SRV-HOPELESS：目前選到的實體裝置是否為 VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
      VkPhysicalDeviceMemoryProperties mem {};
      PFN_vkGetMemoryFdPropertiesKHR get_fd_props = nullptr;
      std::vector<cand_dev_t> cands;  // §FLAT-MV-GPU-ALIGN
      int cur = -1;  ///< cands 裡目前建了 device 的那一張；-1＝沒有
      // §REVIEW-1203 #24：多個平面場次各有一條編碼執行緒，共用這一個 queue；Vulkan 要求 queue 由呼叫端外部同步。
      // 只鎖 vkQueueSubmit 本身，不鎖等 fence。
      std::mutex queue_mu;
      /// §FLAT-MV-SESSION：結束時等不到 fence、Vulkan 資源留著沒拆的引擎數（§REVIEW-1215 R006）。
      /// 引擎的 shutdown() 在 state().mu 外面跑，所以用 atomic。不是 0 時這個 device 不可以 vkDestroyDevice。
      std::atomic<int> abandoned {0};
      /// 有 device 因為上面的原因沒有 destroy、只丟掉 handle：它所屬的 instance 也不可以 destroy
      bool leaked_device = false;

      ~gpu_t() {
        // 行程結束：device 上還有沒拆的物件／可能還在跑的工作時不 destroy（未定義行為），留給驅動回收
        const bool dirty = abandoned.load(std::memory_order_relaxed) > 0;
        if (dev && !dirty) {
          vkDestroyDevice(dev, nullptr);
        }
        if (instance && !dirty && !leaked_device) {
          vkDestroyInstance(instance, nullptr);
        }
      }

      gpu_t() = default;
      gpu_t(const gpu_t &) = delete;
      gpu_t &operator=(const gpu_t &) = delete;
    };

    struct img_res_t {
      VkImage image = VK_NULL_HANDLE;
      VkImageView view = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    struct buf_res_t {
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      void *map = nullptr;
      VkDeviceSize bytes = 0;
      bool cached = false;  ///< §FLAT-MV-READBACK-CACHED：映射的記憶體有 HOST_CACHED（CPU 讀得快）
    };

    static_assert(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT == vk_host_mem::k_device_local && VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT == vk_host_mem::k_host_visible &&
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT == vk_host_mem::k_host_coherent && VK_MEMORY_PROPERTY_HOST_CACHED_BIT == vk_host_mem::k_host_cached,
      "vk_host_mem flags must match VkMemoryPropertyFlagBits");

    struct imported_t {
      dev_t dev = 0;
      ino_t ino = 0;
      uint64_t modifier = 0;
      VkFormat format = VK_FORMAT_UNDEFINED;
      int width = 0;
      int height = 0;
      img_res_t img;
      bool seen = false;
    };

    int groups_of(int n) {
      return (n + 7) / 8;
    }

    /// §FLAT-MV-SESSION：哪一步失敗、Vulkan 回了什麼。原本這些函式只回 bool，出事時 log 裡沒有任何線索。
    struct vk_fail_t {
      const char *at = nullptr;
      VkResult rc = VK_SUCCESS;

      void set(const char *where, VkResult r) {
        at = where;
        rc = r;
      }
    };

    uint32_t find_mem(const gpu_t &g, uint32_t bits, VkMemoryPropertyFlags want) {
      for (uint32_t i = 0; i < g.mem.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (g.mem.memoryTypes[i].propertyFlags & want) == want) {
          return i;
        }
      }
      for (uint32_t i = 0; i < g.mem.memoryTypeCount; ++i) {
        if (bits & (1u << i)) {
          return i;
        }
      }
      return UINT32_MAX;
    }

    void destroy_img(VkDevice dev, img_res_t &img) {
      if (img.view) {
        vkDestroyImageView(dev, img.view, nullptr);
      }
      if (img.image) {
        vkDestroyImage(dev, img.image, nullptr);
      }
      if (img.memory) {
        vkFreeMemory(dev, img.memory, nullptr);
      }
      img = {};
    }

    void destroy_buf(VkDevice dev, buf_res_t &buf) {
      if (buf.map && buf.memory) {
        vkUnmapMemory(dev, buf.memory);
      }
      if (buf.buffer) {
        vkDestroyBuffer(dev, buf.buffer, nullptr);
      }
      if (buf.memory) {
        vkFreeMemory(dev, buf.memory, nullptr);
      }
      buf = {};
    }

    bool make_image(const gpu_t &g, img_res_t &out, int w, int h, VkFormat format, VkImageUsageFlags usage, VkImageTiling tiling, VkMemoryPropertyFlags mem_flags, vk_fail_t *why = nullptr) {
      vk_fail_t unused;
      vk_fail_t &fail = why ? *why : unused;
      VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ci.imageType = VK_IMAGE_TYPE_2D;
      ci.format = format;
      ci.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
      ci.mipLevels = 1;
      ci.arrayLayers = 1;
      ci.samples = VK_SAMPLE_COUNT_1_BIT;
      ci.tiling = tiling;
      ci.usage = usage;
      ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (const VkResult r = vkCreateImage(g.dev, &ci, nullptr, &out.image); r != VK_SUCCESS) {
        fail.set("create-image", r);
        return false;
      }
      VkMemoryRequirements req {};
      vkGetImageMemoryRequirements(g.dev, out.image, &req);
      VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = req.size;
      ai.memoryTypeIndex = find_mem(g, req.memoryTypeBits, mem_flags);
      if (ai.memoryTypeIndex == UINT32_MAX) {
        fail.set("memory-type", VK_ERROR_FEATURE_NOT_PRESENT);
        destroy_img(g.dev, out);
        return false;
      }
      if (const VkResult r = vkAllocateMemory(g.dev, &ai, nullptr, &out.memory); r != VK_SUCCESS) {
        fail.set("allocate-memory", r);
        destroy_img(g.dev, out);
        return false;
      }
      if (const VkResult r = vkBindImageMemory(g.dev, out.image, out.memory, 0); r != VK_SUCCESS) {
        fail.set("bind-image-memory", r);
        destroy_img(g.dev, out);
        return false;
      }
      VkImageViewCreateInfo vi {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = out.image;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = format;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      if (const VkResult r = vkCreateImageView(g.dev, &vi, nullptr, &out.view); r != VK_SUCCESS) {
        fail.set("create-image-view", r);
        destroy_img(g.dev, out);
        return false;
      }
      out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
      return true;
    }

    /// readback＝GPU 寫、CPU 讀的緩衝：§FLAT-MV-READBACK-CACHED 優先挑可快取的系統記憶體（見 vk_host_mem_pick.h）
    bool make_buffer(const gpu_t &g, buf_res_t &out, VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags mem_flags, bool mapped, bool readback = false, vk_fail_t *why = nullptr) {
      vk_fail_t unused;
      vk_fail_t &fail = why ? *why : unused;
      VkBufferCreateInfo ci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      ci.size = bytes;
      ci.usage = usage;
      if (const VkResult r = vkCreateBuffer(g.dev, &ci, nullptr, &out.buffer); r != VK_SUCCESS) {
        fail.set("create-buffer", r);
        return false;
      }
      VkMemoryRequirements req {};
      vkGetBufferMemoryRequirements(g.dev, out.buffer, &req);
      VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.allocationSize = std::max(req.size, bytes);
      ai.memoryTypeIndex = UINT32_MAX;
      std::uint32_t type_flags[VK_MAX_MEMORY_TYPES] {};
      for (uint32_t i = 0; i < g.mem.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        type_flags[i] = g.mem.memoryTypes[i].propertyFlags;
      }
      if (readback) {
        ai.memoryTypeIndex = vk_host_mem::pick_readback(type_flags, g.mem.memoryTypeCount, req.memoryTypeBits);
      }
      if (ai.memoryTypeIndex == UINT32_MAX) {
        ai.memoryTypeIndex = find_mem(g, req.memoryTypeBits, mem_flags);
      }
      if (ai.memoryTypeIndex == UINT32_MAX) {
        fail.set("memory-type", VK_ERROR_FEATURE_NOT_PRESENT);
        destroy_buf(g.dev, out);
        return false;
      }
      if (const VkResult r = vkAllocateMemory(g.dev, &ai, nullptr, &out.memory); r != VK_SUCCESS) {
        fail.set("allocate-memory", r);
        destroy_buf(g.dev, out);
        return false;
      }
      if (const VkResult r = vkBindBufferMemory(g.dev, out.buffer, out.memory, 0); r != VK_SUCCESS) {
        fail.set("bind-buffer-memory", r);
        destroy_buf(g.dev, out);
        return false;
      }
      out.bytes = bytes;
      out.cached = vk_host_mem::is_cached(type_flags, g.mem.memoryTypeCount, ai.memoryTypeIndex);
      if (mapped) {
        if (const VkResult r = vkMapMemory(g.dev, out.memory, 0, ai.allocationSize, 0, &out.map); r != VK_SUCCESS) {
          fail.set("map-memory", r);
          out.map = nullptr;
          destroy_buf(g.dev, out);
          return false;
        }
      }
      return true;
    }

    VkFormat fourcc_format(uint32_t fourcc) {
      switch (fourcc) {
        case DRM_FORMAT_XRGB8888:
        case DRM_FORMAT_ARGB8888:
          return VK_FORMAT_B8G8R8A8_UNORM;
        case DRM_FORMAT_XBGR8888:
        case DRM_FORMAT_ABGR8888:
          return VK_FORMAT_R8G8B8A8_UNORM;
        case DRM_FORMAT_XRGB2101010:
        case DRM_FORMAT_ARGB2101010:
          return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        case DRM_FORMAT_XBGR2101010:
        case DRM_FORMAT_ABGR2101010:
          return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default:
          return VK_FORMAT_UNDEFINED;
      }
    }

    bool format_ok(VkPhysicalDevice phys, VkFormat format, VkFormatFeatureFlags need) {
      VkFormatProperties props {};
      vkGetPhysicalDeviceFormatProperties(phys, format, &props);
      return (props.optimalTilingFeatures & need) == need;
    }

    /// §FLAT-MV-GPU-ALIGN：讀 VK_EXT_physical_device_drm 的節點號碼。驅動沒有這個擴充就留空（之後對不上、照原本的挑法）。
    void read_drm_nodes(VkPhysicalDevice phys, const VkPhysicalDeviceProperties &props, vk_device_pick::cand_t &id) {
      if (props.apiVersion < VK_API_VERSION_1_1) {
        return;  // vkGetPhysicalDeviceProperties2 要裝置本身是 1.1
      }
      uint32_t en = 0;
      if (vkEnumerateDeviceExtensionProperties(phys, nullptr, &en, nullptr) != VK_SUCCESS || !en) {
        return;
      }
      std::vector<VkExtensionProperties> have(en);
      if (const VkResult r = vkEnumerateDeviceExtensionProperties(phys, nullptr, &en, have.data()); r != VK_SUCCESS && r != VK_INCOMPLETE) {
        return;
      }
      bool has_drm = false;
      for (uint32_t i = 0; i < en && i < have.size(); ++i) {
        if (std::strcmp(have[i].extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
          has_drm = true;
          break;
        }
      }
      if (!has_drm) {
        return;
      }
      VkPhysicalDeviceDrmPropertiesEXT drm {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
      VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &drm;
      vkGetPhysicalDeviceProperties2(phys, &p2);
      if (drm.hasPrimary) {
        id.primary = vk_device_pick::node_key(static_cast<std::uint64_t>(drm.primaryMajor), static_cast<std::uint64_t>(drm.primaryMinor));
      }
      if (drm.hasRender) {
        id.render = vk_device_pick::node_key(static_cast<std::uint64_t>(drm.renderMajor), static_cast<std::uint64_t>(drm.renderMinor));
      }
    }

    /// 提示記的是 st_rdev 原值；換成跟 VK_EXT_physical_device_drm 同一種鍵（major:minor）
    std::uint64_t hint_key(std::uint64_t rdev) {
      if (rdev == flat_mv_hint::k_none) {
        return vk_device_pick::k_no_node;
      }
      const auto dev = static_cast<dev_t>(rdev);
      return vk_device_pick::node_key(static_cast<std::uint64_t>(major(dev)), static_cast<std::uint64_t>(minor(dev)));
    }

    /// §FLAT-MV-HINT-SESSION：這一場的擷取與編碼裝置各在哪個 DRM 節點（vk_device_pick 的鍵）
    struct gpu_hints_t {
      std::uint64_t capture = vk_device_pick::k_no_node;
      std::uint64_t encoder = vk_device_pick::k_no_node;
    };

    /// 場次用：讀這個編碼裝置自己帶的節點。同一場重建編碼器時值不變，別的 client 的探測也改不到它
    gpu_hints_t hints_of(const encode_device_t &dev) {
      return {hint_key(dev.capture_drm_rdev), hint_key(dev.encoder_drm_rdev)};
    }

    /// 還沒有場次時用（available() 第一次被問）：最近一次擷取／編碼用的卡
    gpu_hints_t startup_hints() {
      return {hint_key(flat_mv_hint::g_capture_rdev.load(std::memory_order_relaxed)), hint_key(flat_mv_hint::g_encoder_rdev.load(std::memory_order_relaxed))};
    }

    std::string node_text(std::uint64_t key) {
      if (key == vk_device_pick::k_no_node) {
        return "-";
      }
      return std::to_string(vk_device_pick::key_major(key)) + ':' + std::to_string(vk_device_pick::key_minor(key));
    }

    /// 建 instance、列出可用的裝置。不建 device。
    bool open_instance(gpu_t &g) {
      VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
      app.pApplicationName = "sunshine-flat-mv";
      app.apiVersion = VK_API_VERSION_1_1;
      const char *inst_ext[] = {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME};
      uint32_t inst_n = 0;
      vkEnumerateInstanceExtensionProperties(nullptr, &inst_n, nullptr);
      std::vector<VkExtensionProperties> inst_have(inst_n);
      if (inst_n) {
        vkEnumerateInstanceExtensionProperties(nullptr, &inst_n, inst_have.data());
      }
      std::vector<const char *> inst_on;
      for (const char *want : inst_ext) {
        for (const auto &have : inst_have) {
          if (std::strcmp(have.extensionName, want) == 0) {
            inst_on.push_back(want);
          }
        }
      }
      VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
      ici.pApplicationInfo = &app;
      ici.enabledExtensionCount = static_cast<uint32_t>(inst_on.size());
      ici.ppEnabledExtensionNames = inst_on.data();
      if (vkCreateInstance(&ici, nullptr, &g.instance) != VK_SUCCESS) {
        g.instance = VK_NULL_HANDLE;  // §FLAT-MV-SESSION：重建 instance 時會再進來，失敗不可留下不明的值
        return false;
      }
      uint32_t n = 0;
      vkEnumeratePhysicalDevices(g.instance, &n, nullptr);
      if (!n) {
        return false;
      }
      std::vector<VkPhysicalDevice> devs(n);
      vkEnumeratePhysicalDevices(g.instance, &n, devs.data());
      for (auto phys : devs) {
        VkPhysicalDeviceProperties props {};
        vkGetPhysicalDeviceProperties(phys, &props);
        VkPhysicalDeviceFeatures feat {};
        vkGetPhysicalDeviceFeatures(phys, &feat);
        if (!feat.shaderStorageImageExtendedFormats) {
          continue;
        }
        if (!format_ok(phys, VK_FORMAT_R32_SFLOAT, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
            !format_ok(phys, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
            !format_ok(phys, VK_FORMAT_R32G32_SINT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) ||
            !format_ok(phys, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
          continue;
        }
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qf.data());
        int q_index = -1;
        bool q_graphics = false;
        bool q_ts = false;
        for (uint32_t i = 0; i < qn; ++i) {
          if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0) {
            continue;
          }
          const bool graphics = (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
          const bool ts = qf[i].timestampValidBits != 0;
          if (q_index < 0 || (graphics && !q_graphics) || (graphics == q_graphics && ts && !q_ts)) {
            q_index = static_cast<int>(i);
            q_graphics = graphics;
            q_ts = ts;
          }
        }
        if (q_index < 0) {
          continue;
        }
        cand_dev_t c;
        c.phys = phys;
        c.qf = static_cast<uint32_t>(q_index);
        c.timestamps = q_ts;
        c.timestamp_period = props.limits.timestampPeriod;
        c.id.type_score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                          props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 :
                                                                                        1;
        read_drm_nodes(phys, props, c.id);
        g.cands.push_back(c);
      }
      return !g.cands.empty();
    }

    /// §FLAT-MV-GPU-ALIGN：類型分數最高的裝置有好幾張時，對齊擷取／編碼所在的卡（規則在 vk_device_pick.h）
    vk_device_pick::pick_t choose_device(const gpu_t &g, const gpu_hints_t &hints) {
      std::vector<vk_device_pick::cand_t> ids;
      ids.reserve(g.cands.size());
      for (const auto &c : g.cands) {
        ids.push_back(c.id);
      }
      return vk_device_pick::pick(ids.data(), ids.size(), hints.capture, hints.encoder);
    }

    void close_device(gpu_t &g) {
      if (g.dev) {
        if (const int stuck = g.abandoned.load(std::memory_order_relaxed); stuck > 0) {
          // §FLAT-MV-SESSION：有引擎結束時等不到 fence（裝置遺失時也是這樣），它的資源還掛在這個 device 上、可能還有工作在跑。
          // 這時 vkDestroyDevice 是未定義行為，可能讓整個 server 當掉——比沒有向量嚴重得多。只丟掉 handle，交給驅動在行程結束時回收。
          BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] old Vulkan compute device left undestroyed: "sv << stuck
                             << " session(s) could not finish their GPU work on it (handle dropped, reclaimed at process exit)"sv;
          g.leaked_device = true;
        } else {
          vkDestroyDevice(g.dev, nullptr);
        }
      }
      g.abandoned.store(0, std::memory_order_relaxed);
      g.dev = VK_NULL_HANDLE;
      g.queue = VK_NULL_HANDLE;
      g.phys = VK_NULL_HANDLE;
      g.get_fd_props = nullptr;
      g.modifier_ok = false;
      g.integrated = false;
      g.cur = -1;
    }

    bool open_device(gpu_t &g, const vk_device_pick::pick_t &pick, const gpu_hints_t &hints) {
      if (pick.index < 0 || pick.index >= static_cast<int>(g.cands.size())) {
        return false;
      }
      const cand_dev_t &c = g.cands[static_cast<size_t>(pick.index)];
      g.phys = c.phys;
      g.qf = c.qf;
      g.timestamp_period = c.timestamp_period;
      g.timestamps = c.timestamps;
      uint32_t en = 0;
      vkEnumerateDeviceExtensionProperties(g.phys, nullptr, &en, nullptr);
      std::vector<VkExtensionProperties> have(en);
      if (en) {
        vkEnumerateDeviceExtensionProperties(g.phys, nullptr, &en, have.data());
      }
      auto has = [&](const char *name) {
        for (const auto &e : have) {
          if (std::strcmp(e.extensionName, name) == 0) {
            return true;
          }
        }
        return false;
      };
      std::vector<const char *> enable;
      if (has(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
        enable.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
      }
      if (has(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        enable.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
      }
      g.modifier_ok = has(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
      if (g.modifier_ok) {
        enable.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
      }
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
      dci.enabledExtensionCount = static_cast<uint32_t>(enable.size());
      dci.ppEnabledExtensionNames = enable.data();
      dci.pEnabledFeatures = &feat;
      if (vkCreateDevice(g.phys, &dci, nullptr, &g.dev) != VK_SUCCESS) {
        g.dev = VK_NULL_HANDLE;
        g.phys = VK_NULL_HANDLE;
        return false;
      }
      g.cur = pick.index;
      vkGetDeviceQueue(g.dev, g.qf, 0, &g.queue);
      vkGetPhysicalDeviceMemoryProperties(g.phys, &g.mem);
      g.get_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(g.dev, "vkGetMemoryFdPropertiesKHR"));
      VkPhysicalDeviceProperties props {};
      vkGetPhysicalDeviceProperties(g.phys, &props);
      g.integrated = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
      // §FLAT-MV-GPU-ALIGN：選了哪張、依據是什麼（pick）、同級有幾張（same_type）、這張與提示的 DRM 節點
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] Linux Vulkan compute ready: "sv << props.deviceName
                      << " dmabuf="sv << (g.get_fd_props ? 1 : 0) << " modifier="sv << (g.modifier_ok ? 1 : 0)
                      << " pick="sv << vk_device_pick::why_name(pick.why) << " same_type="sv << pick.same_type
                      << " drm="sv << node_text(c.id.primary) << '/' << node_text(c.id.render)
                      << " capture_hint="sv << node_text(hints.capture)
                      << " encoder_hint="sv << node_text(hints.encoder)
                      << " hint_on_lower_type="sv << (pick.hint_other_type ? 1 : 0)
                      << " hint_unmatched="sv << (pick.hint_unmatched ? 1 : 0);
      return true;
    }

    bool pick_device(gpu_t &g) {
      if (!open_instance(g)) {
        return false;
      }
      const auto hints = startup_hints();
      return open_device(g, choose_device(g, hints), hints);
    }

    /// §FLAT-MV-SESSION：連 instance 一起放掉（重建 device 沒用時的下一級）。候選清單的 VkPhysicalDevice 屬於舊 instance，一起清掉。
    void close_instance(gpu_t &g) {
      close_device(g);
      g.cands.clear();
      if (g.instance) {
        if (g.leaked_device) {
          BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] old Vulkan instance left undestroyed: an undestroyed compute device still belongs to it"sv;
        } else {
          vkDestroyInstance(g.instance, nullptr);
        }
      }
      g.instance = VK_NULL_HANDLE;
      g.leaked_device = false;  // 新的 instance 上沒有留下來的 device
    }

    /// §FLAT-MV-SESSION：修復階梯的冷卻用的單調時鐘（毫秒）
    std::int64_t mono_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    struct pipe_t {
      VkShaderModule module = VK_NULL_HANDLE;
      VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
      VkPipelineLayout layout = VK_NULL_HANDLE;
      VkPipeline pipeline = VK_NULL_HANDLE;
      VkDescriptorSet set = VK_NULL_HANDLE;
    };

    class engine_t {
    public:
      explicit engine_t(gpu_t &gpu):
          gpu(gpu) {
      }

      ~engine_t() {
        shutdown();
      }

      bool init() {
        VkCommandPoolCreateInfo pool {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.queueFamilyIndex = gpu.qf;
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        // §FLAT-MV-SESSION：init 的每一步也記下哪一步、VkResult，並算進裝置健康（engine_for 會把這次的結算交給 health）。
        // 不記的話，裝置壞到連 init 都過不了時每一場都只有一行 init failed、修復也永遠不會啟動——照樣黏到重啟 server。
        if (const VkResult r = vkCreateCommandPool(gpu.dev, &pool, nullptr, &cmd_pool); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-command-pool", r);
          return false;
        }
        VkCommandBufferAllocateInfo alloc {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = cmd_pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        if (const VkResult r = vkAllocateCommandBuffers(gpu.dev, &alloc, &cmd); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "allocate-command-buffer", r);
          return false;
        }
        VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (const VkResult r = vkCreateFence(gpu.dev, &fi, nullptr, &fence); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-fence", r);
          return false;
        }
        if (gpu.timestamps) {
          VkQueryPoolCreateInfo qi {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
          qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
          qi.queryCount = 2;
          if (vkCreateQueryPool(gpu.dev, &qi, nullptr, &query) != VK_SUCCESS) {
            gpu.timestamps = false;
          }
        }
        VkSamplerCreateInfo si {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = VK_FILTER_NEAREST;
        si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (const VkResult r = vkCreateSampler(gpu.dev, &si, nullptr, &sampler); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-sampler", r);
          return false;
        }
        std::vector<VkDescriptorPoolSize> sizes = {
          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64},
          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64},
        };
        VkDescriptorPoolCreateInfo dpi {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 16;
        dpi.poolSizeCount = static_cast<uint32_t>(sizes.size());
        dpi.pPoolSizes = sizes.data();
        if (const VkResult r = vkCreateDescriptorPool(gpu.dev, &dpi, nullptr, &desc_pool); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-descriptor-pool", r);
          return false;
        }
        if (!make_pipe(luma, k_luma_spv, sizeof(k_luma_spv), {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}) ||
            !make_pipe(down, k_down_spv, sizeof(k_down_spv), {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}) ||
            !make_pipe(search, k_search_spv, sizeof(k_search_spv), {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}) ||
            !make_pipe(refine, k_refine_spv, sizeof(k_refine_spv), {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}) ||
            !make_pipe(final_p, k_final_spv, sizeof(k_final_spv), {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}) ||
            !make_pipe(pack, k_pack_spv, sizeof(k_pack_spv), {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE})) {
          return false;
        }
        // 降採樣跟細化每層一組 descriptor，管線共用。
        if (!alloc_sets(down, down_sets, 3) || !alloc_sets(refine, refine_sets, 3)) {
          return false;
        }
        ok = true;
        stat_t0 = std::chrono::steady_clock::now();
        return true;
      }

      void observe(encode_device_t &dev, img_t &img) {
        frame_missed = false;
        if (!ok || config::video.flat_fruc_srv_test_suppress) {
          return;
        }
        // §FRUC-SRV-FPS：停用期間 client 常會改幀率（停補後要全幀），新的預算每張都先記下來，跟 Windows 一樣。
        // 只動 CPU 端的欄位，不必等 GPU；§FRUC-SRV-FULL-RATE 要不要停算也在這裡決定，停算的那幾張不算進 es.observed
        sync_config(dev);
        if (suspended || auto_off) {
          return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        ++es.observed;  // §FLAT-MV-SESSION：結束那一行的分母（這一場有幾張打算算向量）
        if (!wait_fence(200)) {
          frame_missed = true;
          return;
        }
        if (!bind_source(dev, img) || !ensure_size(frame_w, frame_h) || !record_and_submit()) {
          frame_missed = true;
          return;
        }
        // §FLAT-MV-SESSION：這個裝置上有一張算成了——之前的連續失敗不算
        ++es.submits_ok;
        es.hard_tail = 0;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        prep_ms += ms;
        ++prep_n;
        // §REVIEW-1203 #23：observe() 在編碼執行緒同步等 fence、上傳（匯入失敗時整張複製）並送出，
        // 這段也是協力補幀加在編碼路徑上的成本，下一次 take() 一起算進自動停用的成本。
        pending_prep_ms += ms;
      }

      /// early＝video.cpp 在硬體編碼進行中先取（§FLAT-MV-OVERLAP 的 take_early）；false＝編碼完成之後才取
      /// 靜止畫面不會進 observe()，取向量時預算也要跟著現在的幀率
      void sync_rate(int new_fps) {
        if (configured) {
          set_fps(new_fps);
        }
      }

      bool take(std::vector<uint8_t> &nal, bool early) {
        if (config::video.flat_fruc_srv_test_suppress || !ok || suspended || src_w == 0) {
          return false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        // §REVIEW-1203 #5：「出幀間隔」只算連續兩張都是新畫面的間隔；重複幀（畫面靜止、內容幀率低於場次幀率）
        // 與它前後的等待都不算。事件驅動擷取（portal）的節拍由內容決定，間隔量不出主機快慢，完全不用這個條件，只看成本。
        const bool fresh_now = fresh;
        const double interval_ms = (have_last_take && last_take_fresh && fresh_now && !content_paced) ?
                                     std::chrono::duration<double, std::milli>(t0 - last_take).count() :
                                     0.0;
        last_take = t0;
        last_take_fresh = fresh_now;
        have_last_take = true;
        // §FLAT-MV-SESSION：10 秒行的 pipe= 照實際的取用時機印；「取的時候 GPU 工作是不是已經送出」另外記成 gpu_pending
        if (early) {
          ++st_take_early;
        } else {
          ++st_take_late;
        }
        // §FRUC-SRV-HOPELESS：這個尺寸與幀率之前在這個行程裡被停用過＝接著那一次的等待，不重新拖一段低幀率去量
        if (!mem_checked && src_w > 0 && src_h > 0) {
          mem_checked = true;
          const auto st = fruc_srv_auto::session_memory().lookup({src_w, src_h, fps, gpu.integrated}, t0);
          if (st.known) {
            mon.restore(st.entry.retries, st.entry.severe);
            if (st.start_off) {
              auto_off = true;
              auto_reason = flat_mv_wire::k_host_off_reason_cost;
              auto_gpu_ms = st.entry.gpu_ms;
              auto_cpu_ms = st.entry.cpu_ms;
              auto_budget_ms = st.entry.budget_ms;
              auto_load_pct = st.entry.load_pct;
              auto_retry_at = st.entry.retry_at;
            }
            BOOST_LOG(info) << "[VIPLE-FRUC-SRV] earlier session on this host was over budget at "sv << src_w << 'x' << src_h << '@' << fps
                            << " (load="sv << st.entry.load_pct << "%, streak="sv << st.entry.retries << ", severe="sv << (st.entry.severe ? 1 : 0)
                            << "): "sv << (st.start_off ? "starting with vector work off, retry in "sv : "measuring again with the short probe, overdue by "sv)
                            << std::abs(std::chrono::duration_cast<std::chrono::seconds>(st.entry.retry_at - t0).count()) << " s"sv;
          }
        }

        if (auto_off) {
          if (t0 < auto_retry_at) {
            emit_host_off(nal);
            ++st_frames;
            st_bytes += nal.size();
            log_stats();
            return true;
          }
          auto_off = false;
          restart_field();
          mon.on_reenable();
          mon_cost_sum = mon_interval_sum = 0;
          mon_cost_n = mon_interval_n = 0;
          mon_costs.clear();
          mon_t0 = t0;
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server re-enabling vector work (retry #"sv << mon.retries << "): measuring again"sv;
        }
        // 放在停用判斷之後才數：開場就照記憶停用時，第一張送出的 GPU 工作一直留著 submitted，停用期間每一張都會被算成「還在算」
        if (submitted) {
          ++st_gpu_pending;
        }

        if (test_delay_ms > 0 && (test_delay_secs <= 0 || t0 < test_delay_until)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(test_delay_ms));
        }

        // 這一張算不出向量（dmabuf 匯入失敗）就不要送「靜止」。連續 2 秒這樣，client 才會停補、改收完整幀率。
        if (frame_missed && !fresh) {
          frame_missed = false;
          return false;
        }
        frame_missed = false;

        bool readback_late = false;
        double wait_ms = 0;  // 等 fence 的時間（成本只算一次 GPU，見 fruc_srv_auto::frame_cost_ms）
        if (submitted) {
          // §FLAT-MV-READBACK-CACHED：送出（convert() 開頭）到這裡的時間＝GPU 能跟擷取轉換、編碼並行的長度
          st_lead_ms += std::chrono::duration<double, std::milli>(t0 - submit_at).count();
          ++st_lead_n;
          // §FRUC-SRV-READBACK（2026-12-18）：原本在這裡最多同步等 500 ms。向量跟影像在同一個 AU 裡（client 用 AU 對幀），
          // 不能晚一張再送，所以改成「最多等預算的 40%」：GPU 在這之前做完（一般情形，編碼本身就要幾 ms，
          // NVENC 路徑的 take() 又提前到硬體編碼期間，見 video.cpp §FLAT-MV-OVERLAP）就照常讀；做不完的那張送 reset
          // （client 那一張不補、不會套錯幀），等待的時間照樣算進成本——一直做不完就是成本超標，15 秒後自動停用。
          // §REVIEW-1215 R006：沒等到 fence 時 GPU 可能還在寫 q_buf／cost_buf，不能讀，也不能清掉 submitted
          //（下一張 observe() 開頭會等它做完才重錄 command buffer）。
          const double cap_ms = std::max(2.0, fruc_srv_auto::k_cost_ratio * fruc_srv_auto::budget_ms(fps));
          if (vkGetFenceStatus(gpu.dev, fence) != VK_SUCCESS) {
            ++st_readback_waits;
            const auto tw = std::chrono::steady_clock::now();
            const VkResult r = vkWaitForFences(gpu.dev, 1, &fence, VK_TRUE, static_cast<uint64_t>(cap_ms * 1.0e6));
            wait_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw).count();
            st_readback_wait_ms += wait_ms;
            readback_late = r != VK_SUCCESS;
          }
          if (readback_late) {
            ++st_readback_late;
            if (!logged_fence_timeout) {
              logged_fence_timeout = true;
              BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] GPU vectors not ready within "sv << cap_ms
                                 << " ms after encode; this frame carries a reset marker (counted as over budget)"sv;
            }
          } else {
            logged_fence_timeout = false;
            read_timestamps();
            submitted = false;
          }
        }

        flat_mv_wire::header_t h {};
        h.version = flat_mv_wire::k_version;
        h.cell_log2 = static_cast<uint8_t>(cell_log2);
        h.step_q3 = flat_mv_halfpel::step_q3(halfpel_frame);
        h.grid_w = static_cast<uint16_t>(layout.grid_w > 0 ? layout.grid_w : gw);
        h.grid_h = static_cast<uint16_t>(layout.grid_h > 0 ? layout.grid_h : gh);
        h.src_w = static_cast<uint16_t>(layout.src_w > 0 ? layout.src_w : src_w);
        h.src_h = static_cast<uint16_t>(layout.src_h > 0 ? layout.src_h : src_h);
        bool have_field = false;
        if (!fresh) {
          h.flags = flat_mv_wire::k_flag_static;
          ++st_static;
        } else if (fresh_reset || !copy_ready || readback_late) {
          h.flags = flat_mv_wire::k_flag_reset;
        } else if (q_buf.map && cost_buf.map) {
          qx.resize(static_cast<size_t>(gw) * gh);
          qy.resize(static_cast<size_t>(gw) * gh);
          const auto *qsrc = static_cast<const int32_t *>(q_buf.map);
          size_t zeros = 0;
          double speed = 0;
          for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
              const size_t i = static_cast<size_t>(y) * gw + x;
              const int32_t vx = qsrc[2 * i];
              const int32_t vy = qsrc[2 * i + 1];
              const int16_t sx = static_cast<int16_t>(std::clamp(vx, -32768, 32767));
              const int16_t sy = static_cast<int16_t>(std::clamp(vy, -32768, 32767));
              qx[i] = sx;
              qy[i] = sy;
              zeros += (sx == 0 && sy == 0) ? 1 : 0;
              speed += std::abs(static_cast<double>(sx)) + std::abs(static_cast<double>(sy));
            }
          }
          st_zero += static_cast<double>(zeros) / static_cast<double>(std::max(1, gw * gh));
          have_field = true;
          float mean_resid = 0.f;
          float low_ratio = 0.f;
          const auto *cost = static_cast<const float *>(cost_buf.map);
          double sum = 0;
          size_t n = 0, low = 0;
          for (int y = 0; y < g8h; y += 2) {
            for (int x = 0; x < g8w; x += 2) {
              const float v = cost[static_cast<size_t>(y) * g8w + x];
              sum += v;
              if (v > 0.05f) {
                ++low;
              }
              ++n;
            }
          }
          if (n) {
            mean_resid = static_cast<float>(sum / static_cast<double>(n));
            low_ratio = static_cast<float>(low) / static_cast<float>(n);
          }
          // speed 累計的是量化值；半格時一單位是 0.5 像素，門檻（每張幾像素）要換回像素才不會變嚴
          const float mean_speed = static_cast<float>(speed / static_cast<double>(std::max(1, gw * gh * 2))) * (static_cast<float>(h.step_q3) / 8.0f);
          const float tdelta = flat_mv_wire::temporal_delta(qx.data(), qy.data(), gw, gh, prev_qx.data(), prev_qy.data(), prev_gw, prev_gh);
          if (flat_mv_wire::low_confidence(mean_resid, low_ratio, mean_speed, tdelta)) {
            h.flags |= flat_mv_wire::k_flag_low_confidence;
            ++st_low_conf;
          }
          st_resid += mean_resid;
          prev_qx = qx;
          prev_qy = qy;
          prev_gw = gw;
          prev_gh = gh;
        } else {
          h.flags = flat_mv_wire::k_flag_reset;
        }
        fresh = false;
        copy_ready = false;
        const int16_t *enc_qx = nullptr;
        const int16_t *enc_qy = nullptr;
        if (have_field) {
          if (layout.identity()) {
            enc_qx = qx.data();
            enc_qy = qy.data();
          } else {
            flat_mv_layout::apply(layout, qx.data(), qy.data(), gw, gh, out_qx, out_qy);
            enc_qx = out_qx.data();
            enc_qy = out_qy.data();
          }
        }
        flat_mv_wire::encode(h, enc_qx, enc_qy, body);
        flat_mv_wire::wrap_sei(codec, body, nal);
        ++st_frames;
        ++stat_frames;
        st_bytes += nal.size();
        const double cpu_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        st_cpu_ms += cpu_ms;
        st_pack_ms += cpu_ms - wait_ms;
        ++st_pack_n;
        const double enc_thread_ms = cpu_ms + pending_prep_ms;
        pending_prep_ms = 0;
        monitor_after_take(enc_thread_ms - wait_ms, wait_ms, interval_ms);
        log_stats();
        return true;
      }

      /**
       * §FLAT-MV-SESSION：這一場（這個引擎）結束時呼叫一次（release() 持有 state().mu）。印一行結算、回傳統計給裝置健康判斷。
       * 沒有幀進來過的引擎不印；有幀進來就一定印（就算沒有任何失敗紀錄：observed 與 submits 對不起來本身就是線索）。
       */
      flat_mv_session::end_stats_t finish(int cand) {
        const auto verdict = flat_mv_session::judge(es);
        if (es.observed > 0) {
          const std::string line = "[VIPLE-FRUC-SRV] session end: verdict="s + flat_mv_session::verdict_name(verdict) +
                                   " observed=" + std::to_string(es.observed) +
                                   " submits=" + std::to_string(es.submits_ok) +
                                   " no_source=" + std::to_string(es.no_source) +
                                   " fence_miss=" + std::to_string(st_fence_miss) +
                                   " import_ok=" + std::to_string(es.import_ok) +
                                   " import_fail=" + std::to_string(es.import_fail) +
                                   " import_skipped=" + std::to_string(import_retry.skipped) +
                                   " device_fail=" + std::to_string(es.hard_fail) +
                                   " device_fail_tail=" + std::to_string(es.hard_tail) +
                                   " lost=" + (es.lost ? "1" : "0") +
                                   " path=" + path +
                                   " cand=" + std::to_string(cand);
          if (verdict == flat_mv_session::verdict_e::ok) {
            BOOST_LOG(info) << line;
          } else {
            BOOST_LOG(warning) << line;
          }
        }
        return es;
      }

    private:
      gpu_t &gpu;
      bool ok = false;
      VkCommandPool cmd_pool = VK_NULL_HANDLE;
      VkCommandBuffer cmd = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      VkQueryPool query = VK_NULL_HANDLE;
      VkSampler sampler = VK_NULL_HANDLE;
      VkDescriptorPool desc_pool = VK_NULL_HANDLE;
      pipe_t luma, down, search, refine, final_p, pack;
      VkDescriptorSet down_sets[3] = {};
      VkDescriptorSet refine_sets[3] = {};

      img_res_t lv[4][2];
      img_res_t half_luma;  // §FLAT-MV-HALF：縮一半的亮度圖（只有這一張用得到，不留上一張）。沒縮時不建
      img_res_t vec[5];
      img_res_t cost;
      img_res_t quant;
      buf_res_t q_buf, cost_buf;
      img_res_t upload;
      buf_res_t upload_buf;
      int upload_w = 0, upload_h = 0;
      int frame_w = 0, frame_h = 0;
      int level_w[4] = {};
      int level_h[4] = {};
      std::vector<imported_t> cache;
      int import_index = -1;
      bool import_is_dmabuf = false;

      bool images_undefined = false;
      bool submitted = false;
      bool copy_ready = false;
      bool frame_missed = false;
      bool logged_fence_timeout = false;
      int codec = 1;
      int cell_log2 = 4;
      int fps = 60;
      int enc_w = 0, enc_h = 0;
      flat_mv_layout::layout_t layout {};
      int src_w = 0, src_h = 0;
      bool half = false;  // §FLAT-MV-HALF：先縮一半再估（內顯，或畫面比 2560×1440 大）
      flat_fruc_gpu::est_plan_t est {};
      // §FLAT-MV-HALFPEL：來源尺寸／每秒成本閘門，與這一張是否走半格（決定 step_q3 與 cs_final flags）
      flat_mv_halfpel::gate_t halfpel_gate {};
      bool halfpel_frame = false;
      float frame_step = 1.0f;
      int g8w = 0, g8h = 0, g16w = 0, g16h = 0, gw = 0, gh = 0;  // half 時 g8／g16 是縮過那張的 1/8、1/16
      int cur = 0;
      int have_prev = 0;
      bool fresh = false;
      bool fresh_reset = false;
      bool configured = false;
      int origin_x = 0, origin_y = 0;
      int cap_w = 0, cap_h = 0;
      int y_invert = 0;
      int linear_in = 0;
      std::string path = "none";
      bool logged_fail = false;

      // §FLAT-MV-SESSION：這一場的結算、匯入重試的間隔、每一種失敗只印一次的紀錄、pipe= 用的計數
      enum class fail_kind_e {
        device,  ///< 裝置自己的資源／送出失敗（算進裝置健康）
        import,  ///< 外來 dmabuf 匯入失敗（可能只是格式不合）
        soft,  ///< 只記錄，不算健康（等 fence 逾時等）
      };
      flat_mv_session::end_stats_t es;
      flat_mv_session::import_retry_t import_retry;
      std::vector<std::string> diag_seen;
      uint32_t st_take_early = 0, st_take_late = 0, st_gpu_pending = 0;
      uint32_t st_fence_miss = 0;  ///< 這一場 observe() 開頭等不到上一張的 fence 的次數

      /**
       * 這一張沒有可用的畫面來源（不是 Vulkan 失敗）：算一筆，同一種原因一場只印一次。
       * 原本這些出口完全沒有 log，「一張都沒算成」時分不出是裝置的問題還是根本沒有畫面可用。
       */
      void note_no_source(const char *why, const std::string &detail = {}) {
        ++es.no_source;
        std::string key = std::string("source/") + why;
        if (std::find(diag_seen.begin(), diag_seen.end(), key) != diag_seen.end() || diag_seen.size() >= 24) {
          return;
        }
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] frame has no usable source: reason="sv << why
                        << (detail.empty() ? ""sv : " "sv) << detail
                        << " submits_so_far="sv << es.submits_ok
                        << " (first time this session; totals in the session end line)"sv;
        diag_seen.push_back(std::move(key));
      }

      /**
       * 記一次失敗。where＝哪條路（import／upload／sized／submit…），at＝哪一步，rc＝Vulkan 回的值。
       * 同一個 where/at 一場只印一次（之後只累計，結束時的 session end 有總數）。
       */
      void note_fail(fail_kind_e kind, const char *where, const char *at, VkResult rc, const std::string &detail = {}) {
        if (rc == VK_ERROR_DEVICE_LOST) {
          es.lost = true;
        }
        if (kind == fail_kind_e::device) {
          ++es.hard_fail;
          ++es.hard_tail;
        } else if (kind == fail_kind_e::import) {
          ++es.import_fail;
        }
        std::string key = std::string(where ? where : "?") + '/' + (at ? at : "?");
        if (std::find(diag_seen.begin(), diag_seen.end(), key) != diag_seen.end() || diag_seen.size() >= 24) {
          return;
        }
        BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] vulkan step failed: kind="sv
                           << (kind == fail_kind_e::device ? "device"sv : kind == fail_kind_e::import ? "import"sv : "soft"sv)
                           << " step="sv << key << " vk="sv << static_cast<int>(rc)
                           << (rc == VK_ERROR_DEVICE_LOST ? " (device lost)"sv : ""sv)
                           << " cand="sv << gpu.cur << " submits_so_far="sv << es.submits_ok
                           << (detail.empty() ? ""sv : " "sv) << detail
                           << " (first time this session; totals in the session end line)"sv;
        diag_seen.push_back(std::move(key));
      }

      std::vector<int16_t> qx, qy, out_qx, out_qy, prev_qx, prev_qy;
      std::vector<uint8_t> body;
      int prev_gw = 0, prev_gh = 0;

      std::chrono::steady_clock::time_point stat_t0 {};
      bool stat_logged = false;  ///< §LOG-TRIM：這一場印過統計行了（第一行 10 秒就印）
      uint32_t st_frames = 0, st_static = 0, st_gpu_n = 0, st_low_conf = 0, prep_n = 0, stat_frames = 0;
      uint64_t st_bytes = 0;
      double st_gpu_ms = 0, st_cpu_ms = 0, st_zero = 0, st_resid = 0, prep_ms = 0;
      double latest_gpu_ms = 0;
      bool auto_off = false;
      /// §FRUC-SRV-FULL-RATE：client 正在收完整幀率，不算、不附、不記監測。跟 auto_off 各自獨立，停算優先
      bool suspended = false;
      int open_fps = 0;  ///< 開場的幀率（0＝不知道＝一直算）
      uint8_t auto_reason = 0;
      double auto_gpu_ms = 0, auto_cpu_ms = 0, auto_budget_ms = 16.6667;
      int auto_load_pct = 0;
      // §FRUC-SRV-AUTO-SPLIT：每秒窗口的判斷（成本超標／來源慢分開計數、退避 60／180／300）在 fruc_srv_auto_off.h
      fruc_srv_auto::flat_monitor_t mon;
      bool mem_checked = false;  ///< §FRUC-SRV-HOPELESS：這一場查過行程記住的結果了（知道畫面尺寸之後查一次）
      uint32_t st_readback_waits = 0, st_readback_late = 0;  ///< §FRUC-SRV-READBACK：10 秒內 take() 時 GPU 還沒做完／超過上限的張數
      double st_readback_wait_ms = 0;
      /// §FLAT-MV-READBACK-CACHED：take() 裡不是等 GPU 的部分（讀回＋打包）與送出到 take() 的間隔，10 秒行的 pack_ms／lead_ms
      double st_pack_ms = 0, st_lead_ms = 0;
      uint32_t st_pack_n = 0, st_lead_n = 0;
      std::chrono::steady_clock::time_point submit_at {};
      std::chrono::steady_clock::time_point auto_retry_at {}, mon_t0 {}, last_take {}, test_delay_until {};
      bool have_last_take = false;
      bool last_take_fresh = false;
      bool content_paced = false;
      double pending_prep_ms = 0;
      double mon_cost_sum = 0, mon_interval_sum = 0;
      uint32_t mon_cost_n = 0, mon_interval_n = 0;
      std::vector<float> mon_costs;
      int test_delay_ms = 0, test_delay_secs = 0;

      void shutdown() {
        if (gpu.dev && fence) {
          // §REVIEW-1215 R006：等不到 fence 代表 GPU 仍在使用這些資源，destroy 是 use-after-free；
          // 放棄 destroy 交給驅動／行程回收，不要硬拆還在用的 image、buffer、command pool。
          const VkResult r = vkWaitForFences(gpu.dev, 1, &fence, VK_TRUE, 500000000ull);
          if (r != VK_SUCCESS) {
            BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] GPU fence wait timed out at shutdown; leaving Vulkan resources for driver cleanup (vk="sv
                               << static_cast<int>(r) << ')';
            gpu.abandoned.fetch_add(1, std::memory_order_relaxed);  // §FLAT-MV-SESSION：之後換／重建裝置時不可 destroy 這個 device
            ok = false;
            return;
          }
        }
        auto kill_pipe = [&](pipe_t &p) {
          if (p.pipeline) vkDestroyPipeline(gpu.dev, p.pipeline, nullptr);
          if (p.layout) vkDestroyPipelineLayout(gpu.dev, p.layout, nullptr);
          if (p.set_layout) vkDestroyDescriptorSetLayout(gpu.dev, p.set_layout, nullptr);
          if (p.module) vkDestroyShaderModule(gpu.dev, p.module, nullptr);
          p = {};
        };
        if (gpu.dev) {
          kill_pipe(luma);
          kill_pipe(down);
          kill_pipe(search);
          kill_pipe(refine);
          kill_pipe(final_p);
          kill_pipe(pack);
          if (desc_pool) vkDestroyDescriptorPool(gpu.dev, desc_pool, nullptr);
          if (sampler) vkDestroySampler(gpu.dev, sampler, nullptr);
          if (query) vkDestroyQueryPool(gpu.dev, query, nullptr);
          for (auto &imp : cache) destroy_img(gpu.dev, imp.img);
          for (auto &level : lv) {
            destroy_img(gpu.dev, level[0]);
            destroy_img(gpu.dev, level[1]);
          }
          destroy_img(gpu.dev, half_luma);
          for (auto &v : vec) destroy_img(gpu.dev, v);
          destroy_img(gpu.dev, cost);
          destroy_img(gpu.dev, quant);
          destroy_img(gpu.dev, upload);
          destroy_buf(gpu.dev, q_buf);
          destroy_buf(gpu.dev, cost_buf);
          destroy_buf(gpu.dev, upload_buf);
          if (cmd_pool) vkDestroyCommandPool(gpu.dev, cmd_pool, nullptr);
          if (fence) vkDestroyFence(gpu.dev, fence, nullptr);
        }
        cache.clear();
        ok = false;
      }

      bool make_pipe(pipe_t &p, const uint32_t *spv, size_t bytes, std::initializer_list<VkDescriptorType> bindings) {
        VkShaderModuleCreateInfo mi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = spv;
        if (const VkResult r = vkCreateShaderModule(gpu.dev, &mi, nullptr, &p.module); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-shader-module", r);
          return false;
        }
        std::vector<VkDescriptorSetLayoutBinding> b;
        uint32_t i = 0;
        for (auto type : bindings) {
          VkDescriptorSetLayoutBinding one {};
          one.binding = i++;
          one.descriptorType = type;
          one.descriptorCount = 1;
          one.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
          b.push_back(one);
        }
        VkDescriptorSetLayoutCreateInfo li {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = static_cast<uint32_t>(b.size());
        li.pBindings = b.data();
        if (const VkResult r = vkCreateDescriptorSetLayout(gpu.dev, &li, nullptr, &p.set_layout); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-descriptor-set-layout", r);
          return false;
        }
        VkPushConstantRange range {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_t)};
        VkPipelineLayoutCreateInfo pl {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &p.set_layout;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        if (const VkResult r = vkCreatePipelineLayout(gpu.dev, &pl, nullptr, &p.layout); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-pipeline-layout", r);
          return false;
        }
        VkPipelineShaderStageCreateInfo stage {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = p.module;
        stage.pName = "main";
        VkComputePipelineCreateInfo ci {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = stage;
        ci.layout = p.layout;
        if (const VkResult r = vkCreateComputePipelines(gpu.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipeline); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "create-compute-pipeline", r);
          return false;
        }
        VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = desc_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &p.set_layout;
        if (const VkResult r = vkAllocateDescriptorSets(gpu.dev, &ai, &p.set); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "allocate-descriptor-set", r);
          return false;
        }
        return true;
      }

      bool alloc_sets(pipe_t &p, VkDescriptorSet *out, int n) {
        std::vector<VkDescriptorSetLayout> layouts(static_cast<size_t>(n), p.set_layout);
        VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = desc_pool;
        ai.descriptorSetCount = static_cast<uint32_t>(n);
        ai.pSetLayouts = layouts.data();
        if (const VkResult r = vkAllocateDescriptorSets(gpu.dev, &ai, out); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "init", "allocate-descriptor-sets", r);
          return false;
        }
        return true;
      }

      void write_desc(VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkImageView view, VkImageLayout layout) {
        VkDescriptorImageInfo info {type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? sampler : VK_NULL_HANDLE, view, layout};
        VkWriteDescriptorSet w {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = type;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(gpu.dev, 1, &w, 0, nullptr);
      }

      void rescue_fence() {
        // reset 之後如果沒送出工作，fence 會一直 unsignaled，下一張就卡住。送一個空的 command buffer 把它信號化。
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS || vkEndCommandBuffer(cmd) != VK_SUCCESS) {
          return;
        }
        VkSubmitInfo submit {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        std::lock_guard<std::mutex> lk(gpu.queue_mu);
        vkQueueSubmit(gpu.queue, 1, &submit, fence);
      }

      bool wait_fence(uint64_t timeout_ms) {
        if (!fence) {
          return false;
        }
        const VkResult r = vkWaitForFences(gpu.dev, 1, &fence, VK_TRUE, timeout_ms * 1000000ull);
        if (r != VK_SUCCESS) {
          // §FLAT-MV-SESSION：逾時不算裝置壞掉（GPU 忙的時候會發生），只留紀錄；回 DEVICE_LOST 時 note_fail 會記成遺失
          ++st_fence_miss;
          note_fail(fail_kind_e::soft, "observe", "wait-fence", r);
        }
        return r == VK_SUCCESS;
      }

      void update_layout() {
        const int cell = 1 << cell_log2;
        layout = flat_mv_layout::plan(src_w, src_h, gw, gh, cell, enc_w, enc_h, 0);
        if (!layout.identity()) {
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] vector layout: capture "sv << src_w << 'x' << src_h
                          << " -> encoded "sv << enc_w << 'x' << enc_h
                          << ", pad "sv << layout.pad_x << ',' << layout.pad_y
                          << " cells of "sv << cell << " px, rotation "sv << layout.rotation;
        }
      }

      void sync_config(encode_device_t &dev) {
        if (configured) {
          set_fps(dev.flat_mv_fps);  // §FRUC-SRV-FPS：串流中改幀率（video.cpp 的 set_flat_mv_fps）後預算跟著換
          if (dev.flat_mv_enc_w != enc_w || dev.flat_mv_enc_h != enc_h) {
            enc_w = dev.flat_mv_enc_w;
            enc_h = dev.flat_mv_enc_h;
            if (src_w > 0 && src_h > 0) {
              update_layout();
            }
          }
          return;
        }
        codec = dev.flat_mv_codec;
        cell_log2 = dev.flat_mv_cell_log2 >= 3 && dev.flat_mv_cell_log2 <= 5 ? dev.flat_mv_cell_log2 : 4;
        fps = dev.flat_mv_fps > 0 ? dev.flat_mv_fps : 60;
        open_fps = dev.flat_mv_open_fps;
        suspended = fruc_srv_auto::full_rate_suspend(open_fps, fps);  // 編碼器在全幀期間重建：一開始就不算
        if (suspended) {
          log_paused();
        }
        enc_w = dev.flat_mv_enc_w;
        enc_h = dev.flat_mv_enc_h;
        content_paced = dev.flat_mv_content_paced;
        test_delay_ms = std::max(0, dev.flat_mv_test_delay_ms);
        test_delay_secs = dev.flat_mv_test_delay_secs;
        test_delay_until = std::chrono::steady_clock::now() + std::chrono::seconds(test_delay_secs > 0 ? test_delay_secs : 0);
        configured = true;
      }

      bool bind_source(encode_device_t &dev, img_t &img) {
        import_index = -1;
        import_is_dmabuf = false;
        if (auto *desc = dynamic_cast<egl::img_descriptor_t *>(&img); desc && desc->sequence != 0 && desc->sd.fds[0] >= 0) {
          int rw = dev.flat_mv_region_w > 0 ? dev.flat_mv_region_w : desc->sd.width;
          int rh = dev.flat_mv_region_h > 0 ? dev.flat_mv_region_h : desc->sd.height;
          int ox = dev.flat_mv_region_w > 0 ? dev.flat_mv_origin_x : 0;
          int oy = dev.flat_mv_region_h > 0 ? dev.flat_mv_origin_y : 0;
          if (desc->sd.width <= 0 || desc->sd.height <= 0) {
            note_no_source("dmabuf-bad-size");
            return false;
          }
          ox = std::clamp(ox, 0, desc->sd.width - 1);
          oy = std::clamp(oy, 0, desc->sd.height - 1);
          rw = std::min(rw, desc->sd.width - ox);
          rh = std::min(rh, desc->sd.height - oy);
          if (rw < 64 || rh < 64) {
            note_no_source("region-too-small", std::to_string(rw) + 'x' + std::to_string(rh));
            return false;
          }
          if (!import_dmabuf(desc->sd)) {
            if (upload_linear_dmabuf(desc->sd, ox, oy, rw, rh, desc->y_invert)) {
              origin_x = origin_y = 0;
              cap_w = frame_w = rw;
              cap_h = frame_h = rh;
              y_invert = 0;
              path = "upload";
              return true;
            }
            // §REVIEW-1203 F1：portal 的 DMA-BUF 幀預設不再留 CPU 複本；要過一次之後，這張池裡的 img 之後都會附上。
            const bool asked_before = desc->want_cpu_pixels;
            desc->want_cpu_pixels = true;
            if (!img.data || !desc->cpu_pixels) {
              // 第一次要（這張 img 還沒附複本）是預期中的，不寫警告
              if (asked_before && !logged_fail) {
                logged_fail = true;
                BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] dmabuf import failed; this frame has no CPU pixels (cursor is a separate plane). fourcc=0x"sv
                                   << std::hex << desc->sd.fourcc << " modifier=0x"sv << desc->sd.modifier << std::dec
                                   << ". Tiled scanout without a linear fallback sends no vectors; the client switches to the full frame rate after 2 s."sv;
              }
              note_no_source("dmabuf-not-imported-and-no-cpu-pixels");
              return false;
            }
            // 匯入失敗但擷取端已複製 CPU 像素（portal MAP_BUFFERS）：改走上傳。
          } else {
          origin_x = ox;
          origin_y = oy;
          cap_w = desc->sd.width;
          cap_h = desc->sd.height;
          frame_w = rw;
          frame_h = rh;
          y_invert = desc->y_invert ? 1 : 0;
          linear_in = 0;
          path = "dmabuf";
          import_is_dmabuf = true;
          return true;
          }
        }
        if (!img.data || reinterpret_cast<std::uintptr_t>(img.data) == static_cast<std::uintptr_t>(-1) || img.pixel_pitch != 4 || img.width < 64 || img.height < 64) {
          note_no_source("no-cpu-pixels", "has_data="s + (img.data && reinterpret_cast<std::uintptr_t>(img.data) != static_cast<std::uintptr_t>(-1) ? "1" : "0") +
                                            " pixel_pitch=" + std::to_string(img.pixel_pitch) + " size=" + std::to_string(img.width) + 'x' + std::to_string(img.height));
          return false;
        }
        const int pitch = img.row_pitch > 0 ? img.row_pitch : img.width * 4;
        if (!upload_pixels(img.data, pitch, img.width, img.height)) {
          return false;
        }
        origin_x = origin_y = 0;
        cap_w = frame_w = img.width;
        cap_h = frame_h = img.height;
        y_invert = 0;
        linear_in = 0;
        path = "upload";
        return true;
      }

      bool import_dmabuf(const egl::surface_descriptor_t &sd) {
        if (!gpu.get_fd_props) {
          return false;
        }
        const VkFormat format = fourcc_format(sd.fourcc);
        if (format == VK_FORMAT_UNDEFINED || sd.width <= 0 || sd.height <= 0) {
          return false;
        }
        struct stat st {};
        if (fstat(sd.fds[0], &st) != 0) {
          return false;
        }
        for (int i = 0; i < static_cast<int>(cache.size()); ++i) {
          auto &slot = cache[static_cast<size_t>(i)];
          if (slot.dev == st.st_dev && slot.ino == st.st_ino && slot.modifier == sd.modifier && slot.format == format && slot.width == sd.width && slot.height == sd.height && slot.img.view) {
            import_index = i;
            return true;
          }
        }
        const bool linear_mod = sd.modifier == DRM_FORMAT_MOD_LINEAR || sd.modifier == DRM_FORMAT_MOD_INVALID;
        // §FLAT-MV-SESSION：同一種緩衝區匯入失敗後不再每一張整套重來，越隔越久才試（規則在 flat_mv_session_policy.h）。
        // 跳過的那幾張照匯入失敗處理（呼叫端照舊走上傳／CPU 像素）。只在這個引擎內有效，下一場從頭試。
        flat_mv_session::import_key_t key;
        key.fourcc = sd.fourcc;
        key.modifier = sd.modifier;
        key.width = sd.width;
        key.height = sd.height;
        if (!import_retry.should_try(key)) {
          return false;
        }
        img_res_t created;
        vk_fail_t why;
        if (!import_one(sd, format, sd.modifier != DRM_FORMAT_MOD_INVALID, created, why) && linear_mod) {
          import_one(sd, format, false, created, why);
        }
        import_retry.on_result(created.image != VK_NULL_HANDLE);
        if (!created.image) {
          char fmt[96];
          std::snprintf(fmt, sizeof(fmt), "fourcc=0x%x modifier=0x%llx %dx%d", sd.fourcc, static_cast<unsigned long long>(sd.modifier), sd.width, sd.height);
          note_fail(fail_kind_e::import, "import", why.at, why.rc, fmt);
          return false;
        }
        ++es.import_ok;
        if (cache.size() >= 4) {
          destroy_img(gpu.dev, cache.front().img);
          cache.erase(cache.begin());
        }
        imported_t slot;
        slot.dev = st.st_dev;
        slot.ino = st.st_ino;
        slot.modifier = sd.modifier;
        slot.format = format;
        slot.width = sd.width;
        slot.height = sd.height;
        slot.img = created;
        slot.seen = false;
        cache.push_back(slot);
        import_index = static_cast<int>(cache.size()) - 1;
        if (!logged_fail) {
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] dmabuf imported "sv << sd.width << 'x' << sd.height << " fourcc=0x"sv << std::hex << sd.fourcc
                          << " modifier=0x"sv << sd.modifier << std::dec;
        }
        return true;
      }

      bool import_one(const egl::surface_descriptor_t &sd, VkFormat format, bool use_modifier, img_res_t &out, vk_fail_t &why) {
        if (use_modifier && !gpu.modifier_ok) {
          why.set("no-modifier-extension", VK_ERROR_EXTENSION_NOT_PRESENT);
          return false;
        }
        int fd = ::fcntl(sd.fds[0], F_DUPFD_CLOEXEC, 0);
        if (fd < 0) {
          why.set("dup-fd", VK_ERROR_INITIALIZATION_FAILED);
          return false;
        }
        VkMemoryFdPropertiesKHR fd_props {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (const VkResult r = gpu.get_fd_props(gpu.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fd_props); r != VK_SUCCESS) {
          why.set("fd-properties", r);
          ::close(fd);
          return false;
        }
        VkExternalMemoryImageCreateInfo ext {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        std::array<VkSubresourceLayout, 4> layouts {};
        VkImageDrmFormatModifierExplicitCreateInfoEXT drm {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
        VkImageTiling tiling = VK_IMAGE_TILING_LINEAR;
        if (use_modifier) {
          int planes = 0;
          for (int i = 0; i < 4 && sd.fds[i] >= 0; ++i) {
            layouts[static_cast<size_t>(i)].offset = sd.offsets[i];
            layouts[static_cast<size_t>(i)].rowPitch = sd.pitches[i];
            ++planes;
          }
          if (planes < 1) {
            planes = 1;
            layouts[0].offset = sd.offsets[0];
            layouts[0].rowPitch = sd.pitches[0];
          }
          drm.drmFormatModifier = sd.modifier;
          drm.drmFormatModifierPlaneCount = static_cast<uint32_t>(planes);
          drm.pPlaneLayouts = layouts.data();
          ext.pNext = &drm;
          tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        }
        VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.pNext = &ext;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {static_cast<uint32_t>(sd.width), static_cast<uint32_t>(sd.height), 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = tiling;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        if (const VkResult r = vkCreateImage(gpu.dev, &ci, nullptr, &out.image); r != VK_SUCCESS) {
          why.set(use_modifier ? "create-image-modifier" : "create-image-linear", r);
          ::close(fd);
          out = {};
          return false;
        }
        VkMemoryRequirements req {};
        vkGetImageMemoryRequirements(gpu.dev, out.image, &req);
        VkImportMemoryFdInfoKHR imp {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        imp.fd = fd;
        VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &imp;
        ai.allocationSize = req.size;
        const uint32_t bits = fd_props.memoryTypeBits ? fd_props.memoryTypeBits : req.memoryTypeBits;
        ai.memoryTypeIndex = find_mem(gpu, bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) {
          why.set("memory-type", VK_ERROR_FEATURE_NOT_PRESENT);
          ::close(fd);
          destroy_img(gpu.dev, out);
          return false;
        }
        if (const VkResult r = vkAllocateMemory(gpu.dev, &ai, nullptr, &out.memory); r != VK_SUCCESS) {
          why.set("allocate-memory", r);
          ::close(fd);
          destroy_img(gpu.dev, out);
          return false;
        }
        if (const VkResult r = vkBindImageMemory(gpu.dev, out.image, out.memory, 0); r != VK_SUCCESS) {
          why.set("bind-image-memory", r);
          destroy_img(gpu.dev, out);
          return false;
        }
        VkImageViewCreateInfo vi {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = out.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (const VkResult r = vkCreateImageView(gpu.dev, &vi, nullptr, &out.view); r != VK_SUCCESS) {
          why.set("create-image-view", r);
          destroy_img(gpu.dev, out);
          return false;
        }
        out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        return true;
      }

      bool upload_linear_dmabuf(const egl::surface_descriptor_t &sd, int ox, int oy, int rw, int rh, bool invert) {
        // 上傳緩衝固定當 BGRA。ABGR／10-bit 只走匯入，避免色序錯了還送向量。
        if (fourcc_format(sd.fourcc) != VK_FORMAT_B8G8R8A8_UNORM) {
          return false;
        }
        if (sd.modifier != DRM_FORMAT_MOD_LINEAR && sd.modifier != DRM_FORMAT_MOD_INVALID) {
          return false;
        }
        if (sd.pitches[0] < static_cast<uint32_t>((ox + rw) * 4)) {
          return false;
        }
        const size_t map_bytes = static_cast<size_t>(sd.pitches[0]) * static_cast<size_t>(sd.height);
        void *mapped = ::mmap(nullptr, map_bytes, PROT_READ, MAP_SHARED, sd.fds[0], sd.offsets[0]);
        if (mapped == MAP_FAILED) {
          return false;
        }
        std::vector<uint8_t> packed(static_cast<size_t>(rw) * rh * 4);
        const auto *base = static_cast<const uint8_t *>(mapped);
        for (int y = 0; y < rh; ++y) {
          const int sy = invert ? (sd.height - 1 - (oy + y)) : (oy + y);
          if (sy < 0 || sy >= sd.height) {
            continue;
          }
          std::memcpy(packed.data() + static_cast<size_t>(y) * rw * 4, base + static_cast<size_t>(sy) * sd.pitches[0] + static_cast<size_t>(ox) * 4, static_cast<size_t>(rw) * 4);
        }
        ::munmap(mapped, map_bytes);
        return upload_pixels(packed.data(), rw * 4, rw, rh);
      }

      bool upload_pixels(const uint8_t *data, int pitch, int w, int h) {
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
        if (upload_w != w || upload_h != h || !upload.image || upload_buf.bytes < bytes) {
          destroy_img(gpu.dev, upload);
          destroy_buf(gpu.dev, upload_buf);
          // §FLAT-MV-SESSION：上傳用的影像與緩衝是裝置自己的資源，建不起來＝裝置有問題（記下 VkResult、算進裝置健康）
          vk_fail_t why;
          if (!make_image(gpu, upload, w, h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_TILING_OPTIMAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &why)) {
            note_fail(fail_kind_e::device, "upload-image", why.at, why.rc);
            return false;
          }
          if (!make_buffer(gpu, upload_buf, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true, false, &why)) {
            note_fail(fail_kind_e::device, "upload-buffer", why.at, why.rc);
            return false;
          }
          upload_w = w;
          upload_h = h;
        }
        auto *dst = static_cast<uint8_t *>(upload_buf.map);
        for (int y = 0; y < h; ++y) {
          std::memcpy(dst + static_cast<size_t>(y) * w * 4, data + static_cast<size_t>(y) * pitch, static_cast<size_t>(w) * 4);
        }
        return true;
      }

      void release_sized() {
        for (auto &level : lv) {
          destroy_img(gpu.dev, level[0]);
          destroy_img(gpu.dev, level[1]);
        }
        destroy_img(gpu.dev, half_luma);
        for (auto &v : vec) destroy_img(gpu.dev, v);
        destroy_img(gpu.dev, cost);
        destroy_img(gpu.dev, quant);
        destroy_buf(gpu.dev, q_buf);
        destroy_buf(gpu.dev, cost_buf);
        src_w = src_h = 0;
        have_prev = 0;
        images_undefined = false;
        layout = {};
        halfpel_frame = false;
      }

      bool ensure_size(int w, int h) {
        if (w == src_w && h == src_h && lv[0][0].image) {
          return true;
        }
        // src_w 已被 bind_source 寫成內容尺寸；這裡用呼叫端傳入的值重建。先清掉舊的。
        const int want_w = w;
        const int want_h = h;
        release_sized();
        if (want_w < 64 || want_h < 64) {
          return false;
        }
        vk_fail_t why;  // §FLAT-MV-SESSION：下面每一個建不起來都記下哪一步、VkResult
        // §FLAT-MV-HALF：各層與網格都從估計器吃的那張算起；輸出格數、標頭與向量單位照原始畫面，不變
        half = flat_fruc_gpu::half_input(gpu.integrated, want_w, want_h);
        cell_log2 = flat_fruc_gpu::cell_for_input(half, cell_log2);
        est = flat_fruc_gpu::plan_estimate(half, want_w, want_h, cell_log2);
        // §FLAT-MV-HALFPEL：小尺寸（縮圖級）不跑半格；其餘依每秒成本閘門，預設開
        halfpel_gate.resize(flat_mv_halfpel::geometry_ok(half, want_w, want_h));
        halfpel_frame = false;
        frame_step = flat_mv_halfpel::quant_step(half, false);
        if (half && !make_image(gpu, half_luma, est.w, est.h, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_TILING_OPTIMAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &why)) {
          note_fail(fail_kind_e::device, "half-image", why.at, why.rc);
          release_sized();
          return false;
        }
        int lw = est.w / 2;
        int lh = est.h / 2;
        int level_i = 0;
        for (auto &level : lv) {
          const int ww = std::max(1, lw);
          const int hh = std::max(1, lh);
          level_w[level_i] = ww;
          level_h[level_i] = hh;
          ++level_i;
          for (int i = 0; i < 2; ++i) {
            if (!make_image(gpu, level[i], ww, hh, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_TILING_OPTIMAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &why)) {
              note_fail(fail_kind_e::device, "pyramid-image", why.at, why.rc);
              release_sized();
              return false;
            }
          }
          lw = (lw + 1) / 2;
          lh = (lh + 1) / 2;
        }
        g8w = est.g8w;
        g8h = est.g8h;
        g16w = est.g16w;
        g16h = est.g16h;
        gw = est.gw;
        gh = est.gh;
        for (int i = 0; i < 5; ++i) {
          const int vw = i == 0 ? g16w : g8w;
          const int vh = i == 0 ? g16h : g8h;
          if (!make_image(gpu, vec[i], vw, vh, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_TILING_OPTIMAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &why)) {
            note_fail(fail_kind_e::device, "vector-image", why.at, why.rc);
            release_sized();
            return false;
          }
        }
        if (!make_image(gpu, cost, g8w, g8h, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_TILING_OPTIMAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &why) ||
            !make_image(gpu, quant, gw, gh, VK_FORMAT_R32G32_SINT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_TILING_OPTIMAL, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &why)) {
          note_fail(fail_kind_e::device, "result-image", why.at, why.rc);
          release_sized();
          return false;
        }
        if (!make_buffer(gpu, q_buf, static_cast<VkDeviceSize>(gw) * gh * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true, true, &why) ||
            !make_buffer(gpu, cost_buf, static_cast<VkDeviceSize>(g8w) * g8h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true, true, &why)) {
          note_fail(fail_kind_e::device, "readback-buffer", why.at, why.rc);
          release_sized();
          return false;
        }
        src_w = want_w;
        src_h = want_h;
        have_prev = 0;
        images_undefined = true;
        update_layout();
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server motion field "sv << src_w << 'x' << src_h << " -> grid "sv << gw << 'x' << gh
                        << " (cell "sv << (1 << cell_log2) << " px, search 1/16 grid "sv << g16w << 'x' << g16h
                        << (half ? ", from a half-size picture"sv : ""sv) << ", path="sv << path
                        << ", readback="sv << (q_buf.cached && cost_buf.cached ? "cached"sv : "uncached"sv) << ')';
        return true;
      }

      void barrier_images(const std::vector<VkImage> &images, VkAccessFlags src_a, VkAccessFlags dst_a, VkImageLayout old_l, VkImageLayout new_l, VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s) {
        std::vector<VkImageMemoryBarrier> bars;
        for (VkImage image : images) {
          if (!image) continue;
          VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
          b.srcAccessMask = src_a;
          b.dstAccessMask = dst_a;
          b.oldLayout = old_l;
          b.newLayout = new_l;
          b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          b.image = image;
          b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          bars.push_back(b);
        }
        if (!bars.empty()) {
          vkCmdPipelineBarrier(cmd, src_s, dst_s, 0, 0, nullptr, 0, nullptr, static_cast<uint32_t>(bars.size()), bars.data());
        }
      }

      void push(pipe_t &p, int dw, int dh, int gridw, int gridh, int level, uint32_t flags) {
        pc_t pc {};
        pc.src_w = static_cast<uint32_t>(src_w);
        pc.src_h = static_cast<uint32_t>(src_h);
        pc.dst_w = static_cast<uint32_t>(dw);
        pc.dst_h = static_cast<uint32_t>(dh);
        pc.grid_w = static_cast<uint32_t>(gridw);
        pc.grid_h = static_cast<uint32_t>(gridh);
        pc.r3 = 8;
        pc.level = level;
        pc.lam = 0.0015f;
        pc.step = frame_step;
        pc.linear_in = static_cast<uint32_t>(linear_in);
        pc.flags = flags;
        pc.origin_x = origin_x;
        pc.origin_y = origin_y;
        pc.cap_w = static_cast<uint32_t>(std::max(1, cap_w));
        pc.cap_h = static_cast<uint32_t>(std::max(1, cap_h));
        pc.y_invert = static_cast<uint32_t>(y_invert);
        vkCmdPushConstants(cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      }

      void bind_dispatch(pipe_t &p, VkDescriptorSet set, int gx, int gy) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, static_cast<uint32_t>(std::max(1, gx)), static_cast<uint32_t>(std::max(1, gy)), 1);
      }

      bool record_and_submit() {
        const int c = cur;
        const int p = 1 - c;
        // §FLAT-MV-HALFPEL：每秒成本窗口更新後決定這一張是否跑半格候選；量化步距跟著換
        halfpel_frame = halfpel_gate.enabled();
        frame_step = flat_mv_halfpel::quant_step(half, halfpel_frame);
        vkResetFences(gpu.dev, 1, &fence);
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (const VkResult r = vkBeginCommandBuffer(cmd, &begin); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "submit", "begin-command-buffer", r);
          rescue_fence();
          return false;
        }
        if (images_undefined) {
          std::vector<VkImage> all;
          for (auto &level : lv) {
            all.push_back(level[0].image);
            all.push_back(level[1].image);
          }
          if (half) {
            all.push_back(half_luma.image);
          }
          for (auto &v : vec) all.push_back(v.image);
          all.push_back(cost.image);
          all.push_back(quant.image);
          barrier_images(all, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
          images_undefined = false;
        }
        VkImage cap_image = VK_NULL_HANDLE;
        VkImageView cap_view = VK_NULL_HANDLE;
        if (import_is_dmabuf && import_index >= 0) {
          auto &slot = cache[static_cast<size_t>(import_index)];
          cap_image = slot.img.image;
          cap_view = slot.img.view;
          VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
          b.srcAccessMask = 0;
          b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
          b.oldLayout = slot.seen ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
          b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
          b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
          b.dstQueueFamilyIndex = gpu.qf;
          b.image = cap_image;
          b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
          slot.seen = true;
          slot.img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        } else {
          cap_image = upload.image;
          cap_view = upload.view;
          const bool first_upload = upload.layout == VK_IMAGE_LAYOUT_UNDEFINED;
          VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
          b.srcAccessMask = first_upload ? 0 : VK_ACCESS_SHADER_READ_BIT;
          b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          b.oldLayout = first_upload ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
          b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          b.image = upload.image;
          b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
          VkBufferImageCopy region {};
          region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          region.imageExtent = {static_cast<uint32_t>(upload_w), static_cast<uint32_t>(upload_h), 1};
          vkCmdCopyBufferToImage(cmd, upload_buf.buffer, upload.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
          b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
          b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
          upload.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        if (query) {
          vkCmdResetQueryPool(cmd, query, 0, 2);
          vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query, 0);
        }

        // luma 本身就把擷取畫面縮一半；half 時那張當成估計器的原圖，再縮一次才是 L1
        const img_res_t &luma_out = half ? half_luma : lv[0][c];
        const int luma_w = half ? est.w : level_w[0];
        const int luma_h = half ? est.h : level_h[0];
        write_desc(luma.set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, cap_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_desc(luma.set, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, luma_out.view, VK_IMAGE_LAYOUT_GENERAL);
        push(luma, luma_w, luma_h, 0, 0, 0, 0);
        bind_dispatch(luma, luma.set, groups_of(luma_w), groups_of(luma_h));
        barrier_images({luma_out.image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        if (half) {
          // down.set 是建管線時附的那一組，其他層用 down_sets
          write_desc(down.set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, half_luma.view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(down.set, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, lv[0][c].view, VK_IMAGE_LAYOUT_GENERAL);
          push(down, level_w[0], level_h[0], 0, 0, 0, 0);
          bind_dispatch(down, down.set, groups_of(level_w[0]), groups_of(level_h[0]));
          barrier_images({lv[0][c].image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }

        for (int level = 1; level < 4; ++level) {
          const int dw = level_w[level];
          const int dh = level_h[level];
          write_desc(down_sets[level - 1], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[level - 1][c].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(down_sets[level - 1], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, lv[level][c].view, VK_IMAGE_LAYOUT_GENERAL);
          push(down, dw, dh, 0, 0, 0, 0);
          bind_dispatch(down, down_sets[level - 1], groups_of(dw), groups_of(dh));
          barrier_images({lv[level][c].image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }

        const bool had_prev = have_prev != 0;
        if (had_prev) {
          write_desc(search.set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[3][c].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(search.set, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[3][p].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(search.set, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, vec[0].view, VK_IMAGE_LAYOUT_GENERAL);
          push(search, 0, 0, g16w, g16h, 4, flat_fruc_gpu::search_columns(gpu.integrated));
          bind_dispatch(search, search.set, groups_of(g16w), groups_of(g16h));
          barrier_images({vec[0].image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

          auto refine_pass = [&](int which, int level, uint32_t flags, int src_level, int vec_in, int vec_out) {
            write_desc(refine_sets[which], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[src_level][c].view, VK_IMAGE_LAYOUT_GENERAL);
            write_desc(refine_sets[which], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[src_level][p].view, VK_IMAGE_LAYOUT_GENERAL);
            write_desc(refine_sets[which], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, vec[vec_in].view, VK_IMAGE_LAYOUT_GENERAL);
            write_desc(refine_sets[which], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, vec[vec_out].view, VK_IMAGE_LAYOUT_GENERAL);
            write_desc(refine_sets[which], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, cost.view, VK_IMAGE_LAYOUT_GENERAL);
            push(refine, 0, 0, g8w, g8h, level, flags);
            bind_dispatch(refine, refine_sets[which], groups_of(g8w), groups_of(g8h));
            barrier_images({vec[vec_out].image, cost.image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
          };
          refine_pass(0, 3, 3u, 2, 0, 1);
          refine_pass(1, 2, 1u, 1, 1, 2);
          refine_pass(2, 1, 0u, 0, 2, 3);

          write_desc(final_p.set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[0][c].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(final_p.set, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[0][p].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(final_p.set, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, vec[3].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(final_p.set, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, vec[4].view, VK_IMAGE_LAYOUT_GENERAL);
          push(final_p, 0, 0, g8w, g8h, 1, halfpel_frame ? flat_mv_halfpel::k_flag_halfpel : 0u);
          bind_dispatch(final_p, final_p.set, groups_of(g8w), groups_of(g8h));
          barrier_images({vec[4].image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

          write_desc(pack.set, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[0][c].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(pack.set, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lv[0][p].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(pack.set, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, vec[4].view, VK_IMAGE_LAYOUT_GENERAL);
          write_desc(pack.set, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, quant.view, VK_IMAGE_LAYOUT_GENERAL);
          push(pack, g8w, g8h, gw, gh, est.pack_k, 0);
          bind_dispatch(pack, pack.set, groups_of(gw), groups_of(gh));

          barrier_images({quant.image, cost.image}, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
          VkBufferImageCopy copies[2] {};
          copies[0].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          copies[0].imageExtent = {static_cast<uint32_t>(gw), static_cast<uint32_t>(gh), 1};
          copies[1] = copies[0];
          copies[1].imageExtent = {static_cast<uint32_t>(g8w), static_cast<uint32_t>(g8h), 1};
          vkCmdCopyImageToBuffer(cmd, quant.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, q_buf.buffer, 1, &copies[0]);
          vkCmdCopyImageToBuffer(cmd, cost.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cost_buf.buffer, 1, &copies[1]);
          VkBufferMemoryBarrier bb[2] {};
          bb[0] = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
          bb[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          bb[0].dstAccessMask = VK_ACCESS_HOST_READ_BIT;
          bb[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          bb[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          bb[0].buffer = q_buf.buffer;
          bb[0].size = VK_WHOLE_SIZE;
          bb[1] = bb[0];
          bb[1].buffer = cost_buf.buffer;
          vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 2, bb, 0, nullptr);
          barrier_images({quant.image, cost.image}, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
          copy_ready = true;
        } else {
          copy_ready = false;
        }

        if (query) {
          vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query, 1);
        }
        if (const VkResult r = vkEndCommandBuffer(cmd); r != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "submit", "end-command-buffer", r);
          rescue_fence();
          return false;
        }
        VkSubmitInfo submit {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        VkResult submit_rc;
        {
          std::lock_guard<std::mutex> lk(gpu.queue_mu);
          submit_rc = vkQueueSubmit(gpu.queue, 1, &submit, fence);
        }
        if (submit_rc != VK_SUCCESS) {
          note_fail(fail_kind_e::device, "submit", "queue-submit", submit_rc);
          rescue_fence();
          return false;
        }
        submitted = true;
        submit_at = std::chrono::steady_clock::now();
        fresh = true;
        fresh_reset = !had_prev;
        have_prev = 1;
        cur = p;
        return true;
      }

      void read_timestamps() {
        if (!query) {
          return;
        }
        uint64_t ts[2] = {};
        if (vkGetQueryPoolResults(gpu.dev, query, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
          return;
        }
        if (ts[1] >= ts[0] && gpu.timestamp_period > 0.f) {
          latest_gpu_ms = static_cast<double>(ts[1] - ts[0]) * static_cast<double>(gpu.timestamp_period) / 1.0e6;
          st_gpu_ms += latest_gpu_ms;
          ++st_gpu_n;
        }
      }

      void emit_host_off(std::vector<uint8_t> &nal) {
        flat_mv_wire::header_t h {};
        h.version = flat_mv_wire::k_version;
        h.flags = flat_mv_wire::k_flag_static | flat_mv_wire::k_flag_host_off;
        h.cell_log2 = static_cast<uint8_t>(cell_log2);
        h.step_q3 = 8;
        h.grid_w = static_cast<uint16_t>(std::max(1, layout.grid_w > 0 ? layout.grid_w : gw));
        h.grid_h = static_cast<uint16_t>(std::max(1, layout.grid_h > 0 ? layout.grid_h : gh));
        h.src_w = static_cast<uint16_t>(std::max(1, layout.src_w > 0 ? layout.src_w : src_w));
        h.src_h = static_cast<uint16_t>(std::max(1, layout.src_h > 0 ? layout.src_h : src_h));
        body.clear();
        flat_mv_wire::encode(h, nullptr, nullptr, body);
        flat_mv_wire::status_t st {};
        st.gpu_ms_x100 = static_cast<uint16_t>(std::clamp(auto_gpu_ms * 100.0, 0.0, 65535.0));
        st.cpu_ms_x100 = static_cast<uint16_t>(std::clamp(auto_cpu_ms * 100.0, 0.0, 65535.0));
        st.budget_ms_x100 = static_cast<uint16_t>(std::clamp(auto_budget_ms * 100.0, 0.0, 65535.0));
        st.load_pct = static_cast<uint8_t>(std::clamp(auto_load_pct, 0, 255));
        st.reason = auto_reason;
        flat_mv_wire::append_status(body, st);
        flat_mv_wire::wrap_sei(codec, body, nal);
        ++st_static;
      }

      void set_auto_off(uint8_t reason, double gpu_ms, double cpu_ms, double budget_ms, int load_pct) {
        auto_off = true;
        auto_reason = reason;
        auto_gpu_ms = gpu_ms;
        auto_cpu_ms = cpu_ms;
        auto_budget_ms = budget_ms;
        auto_load_pct = load_pct;
        // §FRUC-SRV-AUTO-SPLIT：退避照規格 60／180／300 秒（原本 60·2^n＝60／120／240），穩定 60 秒才歸零
        const int delay_s = static_cast<int>(mon.on_disable());
        auto_retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(delay_s);
        // §FRUC-SRV-HOPELESS：記在行程裡，同一個尺寸與幀率的下一場直接從停用開始，不再每場重測一次
        if (src_w > 0 && src_h > 0) {
          fruc_srv_auto::memory_entry_t e;
          e.retries = mon.retries;
          e.severe = mon.last_severe;
          e.retry_at = auto_retry_at;
          e.gpu_ms = gpu_ms;
          e.cpu_ms = cpu_ms;
          e.budget_ms = budget_ms;
          e.load_pct = load_pct;
          fruc_srv_auto::session_memory().remember({src_w, src_h, fps, gpu.integrated}, e);
        }
        BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] server auto-disabled: vector work "sv << static_cast<int>(cpu_ms + gpu_ms)
                           << " ms/frame (gpu="sv << gpu_ms << " cpu="sv << cpu_ms << ", budget="sv << budget_ms
                           << ", load="sv << load_pct << "%, gpuType="sv << (gpu.integrated ? "integrated" : "discrete")
                           << ", reason="sv << (reason == flat_mv_wire::k_host_off_reason_fps ? "fps" : "cost")
                           << ", streak="sv << mon.retries << ", severe="sv << (mon.last_severe ? 1 : 0)
                           << "); the client switches to the full frame rate, retry in "sv << delay_s << " s"sv;
      }

      /// 從靜止重新開始：上一張的亮度與向量都不再可信（停用或停算一段時間之後）
      void restart_field() {
        // 停下來之前送出的 GPU 工作若已做完，清掉 submitted，免得把停下來的那段算進 lead_ms；還沒做完的由 observe() 開頭等
        if (submitted && vkGetFenceStatus(gpu.dev, fence) == VK_SUCCESS) {
          submitted = false;
        }
        have_prev = 0;
        fresh = false;
        prev_gw = prev_gh = 0;
        prev_qx.clear();
        prev_qy.clear();
        pending_prep_ms = 0;
        // §FLAT-MV-HALFPEL：停用後重來先不跑半格，等新量到的低負載窗口再開
        halfpel_gate.force_time_off();
        halfpel_frame = false;
      }

      void set_fps(int new_fps) {
        if (new_fps <= 0 || new_fps == fps) {
          return;
        }
        const int old_fps = fps;
        fps = new_fps;
        // 舊幀率量到的這一秒（與出幀間隔）不能拿新預算判斷：窗口清掉、重新暖機。退避級數不動
        mon_cost_sum = mon_interval_sum = 0;
        mon_cost_n = mon_interval_n = 0;
        mon_costs.clear();
        mon_t0 = std::chrono::steady_clock::now();
        mon.on_rate_change();
        have_last_take = false;
        // §FRUC-SRV-FULL-RATE：停算期間 auto_off 與重試時間原封不動——回來時還沒等滿就照樣回 host_off，等滿了才重量
        const bool was_suspended = suspended;
        suspended = fruc_srv_auto::full_rate_suspend(open_fps, fps);
        if (suspended) {
          if (!was_suspended) {
            log_paused();
          }
          return;
        }
        if (was_suspended) {
          restart_field();  // 上一張是停算之前的畫面，不能拿來比
          copy_ready = false;
          frame_missed = false;
          reset_stats();
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] client back to "sv << fps << " fps: motion estimation resumed"sv;
          return;
        }
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server frame rate changed "sv << old_fps << " -> "sv << new_fps
                        << " fps: vector budget "sv << fruc_srv_auto::budget_ms(old_fps) << " -> "sv << fruc_srv_auto::budget_ms(new_fps)
                        << " ms, measuring again"sv;
      }

      void log_paused() const {
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] client takes the full frame rate ("sv << fps << " fps, opened at "sv << open_fps
                        << "): motion estimation paused"sv;
      }

      void monitor_after_take(double pack_ms, double wait_ms, double interval_ms) {
        const auto now = std::chrono::steady_clock::now();
        if (mon_t0.time_since_epoch().count() == 0) {
          mon_t0 = now;
        }
        const double budget = fruc_srv_auto::budget_ms(fps);
        const double cost_now = fruc_srv_auto::frame_cost_ms(pack_ms, wait_ms, latest_gpu_ms);
        mon_cost_sum += cost_now;
        mon_costs.push_back(static_cast<float>(cost_now));
        ++mon_cost_n;
        if (interval_ms > 0.0 && interval_ms < 10000.0) {
          mon_interval_sum += interval_ms;
          ++mon_interval_n;
        }
        if (std::chrono::duration<double>(now - mon_t0).count() < 1.0 || mon_cost_n == 0) {
          return;
        }
        fruc_srv_auto::window_t w;
        w.avg_cost_ms = mon_cost_sum / static_cast<double>(mon_cost_n);
        w.have_interval = mon_interval_n > 0;
        w.avg_interval_ms = w.have_interval ? mon_interval_sum / static_cast<double>(mon_interval_n) : budget;
        w.budget_ms = budget;
        const double avg_cost = w.avg_cost_ms;
        const double avg_int = w.avg_interval_ms;
        // §FLAT-MV-HALFPEL：成本靠近自動停用門檻前先跳過半格（門檻較 auto-off 的 40% 低）
        halfpel_gate.observe_window(avg_cost, budget);
        std::vector<float> costs = mon_costs;
        std::nth_element(costs.begin(), costs.begin() + static_cast<size_t>(costs.size() * 0.95), costs.end());
        const size_t p95_i = static_cast<size_t>(costs.size() * 0.95) < costs.size() ? static_cast<size_t>(costs.size() * 0.95) : costs.size() - 1;
        const double p95_cost = costs[p95_i];
        const int load_pct = static_cast<int>(std::lround(avg_cost * 100.0 / budget));
        // §FRUC-SRV-AUTO-SPLIT：成本超標與來源慢分開計數、分開 log；停用只看成本（fruc_srv_auto_off.h）。Linux 沒有內顯加粗格子
        const auto step = mon.on_window(w, false);
        if (step.log_source) {
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] capture source slower than target for "sv << mon.source_slow_secs
                          << " s: frame_interval="sv << avg_int << " ms budget="sv << budget << " ms (cost avg="sv << avg_cost
                          << " ms load="sv << load_pct << "%); not the vector work, "sv
                          << (fruc_srv_auto::k_source_slow_disables ? "counted toward auto-disable"sv : "not counted toward auto-disable"sv);
        }
        if (step.log_cost) {
          BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] server vector work over budget for "sv << mon.cost_bad_secs
                             << " s: cost avg="sv << avg_cost << " ms p95="sv << p95_cost << " budget="sv << budget
                             << " ms load="sv << load_pct << "% frame_interval="sv << avg_int << " ms"sv;
        }
        if (step.action == fruc_srv_auto::action_e::disable) {
          set_auto_off(step.verdict.cost_over ? flat_mv_wire::k_host_off_reason_cost : flat_mv_wire::k_host_off_reason_fps,
            latest_gpu_ms, avg_cost - latest_gpu_ms, budget, load_pct);
        }
        if (step.stable_reset) {
          fruc_srv_auto::session_memory().forget({src_w, src_h, fps, gpu.integrated});
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server vector work stable again for 60 s (cost avg="sv << avg_cost
                          << " ms budget="sv << budget << " ms load="sv << load_pct << "%)"sv;
        }
        mon_t0 = now;
        mon_cost_sum = mon_interval_sum = 0;
        mon_cost_n = mon_interval_n = 0;
        mon_costs.clear();
      }

      void log_stats() {
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - stat_t0).count();
        if (secs < 10.0 || st_frames == 0 ||
            !fruc_srv_auto::stats_line_due(secs, !stat_logged, auto_off, st_cpu_ms / st_frames, fruc_srv_auto::budget_ms(fps))) {
          return;
        }
        stat_logged = true;
        const uint32_t moving = st_frames - st_static;
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] server "sv << std::lround(secs) << "s: frames="sv << st_frames << " static="sv << st_static
                        << " kbps="sv << static_cast<int>(st_bytes * 8.0 / 1000.0 / secs)
                        << " bytes/frame="sv << static_cast<int>(st_bytes / st_frames)
                        << " gpu_ms="sv << (st_gpu_n ? st_gpu_ms / st_gpu_n : 0.0)
                        << " cpu_ms="sv << st_cpu_ms / st_frames
                        << " prep_ms="sv << (prep_n ? prep_ms / prep_n : 0.0)
                        << " zero_cells="sv << (moving ? static_cast<int>(100.0 * st_zero / moving) : 0) << '%'
                        << " low_conf="sv << (moving ? static_cast<int>(100.0 * st_low_conf / moving) : 0) << '%'
                        << " resid="sv << (moving ? st_resid / moving : 0.0)
                        << " budget_ms="sv << (1000.0 / static_cast<double>(std::max(1, fps)))
                        << " auto_off="sv << (auto_off ? 1 : 0)
                        << " grid="sv << gw << 'x' << gh
                        // §FLAT-MV-SESSION：pipe＝這 10 秒向量實際在哪裡取（overlap＝硬體編碼進行中先取、after-encode＝編碼完才取、
                        // mixed＝都有、none＝沒有取），跟同一場 [VIPLE-FRUC-SRV-TX] 的 overlapped／after_encode 一致。
                        // gpu_pending＝取的時候 GPU 工作已經送出的張數（原本 pipe=overlap 印的其實是這個，而且只看最後一張）
                        << " pipe="sv << flat_mv_session::pipe_name(st_take_early, st_take_late)
                        << " gpu_pending="sv << st_gpu_pending
                        << " path="sv << path
                        // §FRUC-SRV-READBACK：take() 時 GPU 還沒做完而等了幾張、平均等多久、超過上限改送 reset 幾張
                        << " rb_wait="sv << st_readback_waits << " rb_wait_ms="sv << (st_readback_waits ? st_readback_wait_ms / st_readback_waits : 0.0)
                        << " rb_late="sv << st_readback_late
                        // §FLAT-MV-READBACK-CACHED：pack_ms＝take() 扣掉等 GPU 的時間（讀回＋MED／Exp-Golomb 打包），
                        // lead_ms＝送出到 take() 的間隔（GPU 跟轉換、編碼並行的時間），readback＝讀回緩衝是不是可快取的記憶體
                        << " pack_ms="sv << (st_pack_n ? st_pack_ms / st_pack_n : 0.0)
                        << " lead_ms="sv << (st_lead_n ? st_lead_ms / st_lead_n : 0.0)
                        << " readback="sv << (q_buf.cached && cost_buf.cached ? "cached"sv : "uncached"sv)
                        << " halfpel="sv << (!halfpel_gate.geometry ? "skip"sv : (halfpel_gate.enabled() ? "on"sv : "off"sv));
        reset_stats();
      }

      void reset_stats() {
        stat_t0 = std::chrono::steady_clock::now();
        st_frames = st_static = st_gpu_n = st_low_conf = prep_n = 0;
        st_bytes = 0;
        st_gpu_ms = st_cpu_ms = st_zero = st_resid = prep_ms = 0;
        st_readback_waits = st_readback_late = 0;
        st_readback_wait_ms = 0;
        st_pack_ms = st_lead_ms = 0;
        st_pack_n = st_lead_n = 0;
        st_take_early = st_take_late = st_gpu_pending = 0;
      }
    };

    struct state_t {
      gpu_t gpu;
      std::mutex mu;
      std::unordered_map<encode_device_t *, std::unique_ptr<engine_t>> engines;
      std::unordered_map<encode_device_t *, bool> failed;
      std::once_flag once;
      std::atomic<bool> avail {false};  ///< 啟動時有沒有找到能用的裝置（能力宣告用）；之後不再改
      // §FLAT-MV-SESSION（以下都受 mu 保護）
      flat_mv_session::health_t health;  ///< 上一場量到的裝置狀況，決定下一場開始時要不要重建
      int closing = 0;  ///< 已從 engines 拿掉、還在 mu 外面釋放 Vulkan 資源的引擎數（這期間裝置不可動）
      bool instance_tried = false;  ///< 做過「沒有 instance／裝置清單時重開」
      std::int64_t instance_try_ms = 0;  ///< 上一次重開 instance 的時間
      // 上一次印過的判斷。編碼器每秒重建的場次每秒都會來問，判斷沒變就不重複印
      int logged_act = -1;
      int logged_cur = -2;
      int logged_want = -2;
      int logged_repair = -1;
      std::uint64_t logged_capture = ~0ull;
      std::uint64_t logged_encoder = ~0ull;
    };

    state_t &state() {
      static state_t s;
      return s;
    }

    void ensure_init() {
      std::call_once(state().once, [] {
        state().avail = pick_device(state().gpu);
        if (!state().avail) {
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] Linux Vulkan compute unavailable; flat server assist will not be advertised"sv;
        }
      });
    }

    /**
     * §FLAT-MV-SESSION：每建立一個引擎（＝每一場、每次編碼器重建）之前做一次，呼叫端持有 state().mu。
     *
     * 原本（§FLAT-MV-GPU-ALIGN）行程內只在第一場對齊一次，虛擬螢幕場次之後換成 KMS 擷取時，畫面在螢幕那張卡、
     * 裝置卻留在編碼器那張卡，匯入一律失敗。現在每一場都照這一場的擷取與編碼裝置重選（§FLAT-MV-HINT-SESSION：
     * 節點記在編碼裝置上，不讀行程共用的值——那個值會被另一個 client 的編碼器探測改寫，讓進行中的場次重建編碼器時搬錯卡）；
     * 上一場量到裝置自己的資源建不起來（或裝置遺失）時，在這裡重建（規則與遲滯在 flat_mv_session_policy.h）。
     * 還有別的引擎在用同一個裝置時不動。
     *
     * @param hints 這一場的擷取與編碼裝置所在的 DRM 節點
     * @return 這一場有沒有可用的裝置
     */
    bool prepare_device(state_t &s, const gpu_hints_t &hints) {
      gpu_t &g = s.gpu;
      const std::int64_t now = mono_ms();
      auto want = choose_device(g, hints);
      const std::uint64_t cap = hints.capture;
      const std::uint64_t enc = hints.encoder;
      flat_mv_session::plan_in_t in;
      in.live_engines = static_cast<int>(s.engines.size()) + s.closing;
      in.have_device = g.dev != VK_NULL_HANDLE;
      in.cur_index = g.cur;
      in.want_index = want.index;
      in.repair = s.health.next_repair(now);
      const auto act = flat_mv_session::plan(in);
      const bool changed = static_cast<int>(act) != s.logged_act || g.cur != s.logged_cur || want.index != s.logged_want ||
                           static_cast<int>(in.repair) != s.logged_repair || cap != s.logged_capture || enc != s.logged_encoder;
      s.logged_act = static_cast<int>(act);
      s.logged_cur = g.cur;
      s.logged_want = want.index;
      s.logged_repair = static_cast<int>(in.repair);
      s.logged_capture = cap;
      s.logged_encoder = enc;
      const int old = g.cur;
      const char *reason = s.health.lost ? "device-lost" : "device-failing";
      switch (act) {
        case flat_mv_session::act_e::keep:
        case flat_mv_session::act_e::busy:
          // 單卡主機、判斷沒變時不印；多張同級卡、被別的場次擋住、或有待修的狀況才印
          if (changed && (want.same_type > 1 || act == flat_mv_session::act_e::busy || in.repair != flat_mv_session::repair_e::none)) {
            BOOST_LOG(info) << "[VIPLE-FRUC-SRV] session device check: act="sv << flat_mv_session::act_name(act)
                            << " cand="sv << g.cur << " want="sv << want.index
                            << " pick="sv << vk_device_pick::why_name(want.why) << " same_type="sv << want.same_type
                            << " capture_hint="sv << node_text(cap) << " encoder_hint="sv << node_text(enc)
                            << " hint_on_lower_type="sv << (want.hint_other_type ? 1 : 0)
                            << " hint_unmatched="sv << (want.hint_unmatched ? 1 : 0)
                            << " engines_in_use="sv << in.live_engines
                            << " repair="sv << flat_mv_session::repair_name(in.repair)
                            << " device_fail_streak="sv << s.health.hard_streak;
          }
          break;
        case flat_mv_session::act_e::open:
          if (changed) {
            BOOST_LOG(info) << "[VIPLE-FRUC-SRV] session device check: act=open want="sv << want.index
                            << " pick="sv << vk_device_pick::why_name(want.why)
                            << " capture_hint="sv << node_text(cap) << " encoder_hint="sv << node_text(enc)
                            << " instance="sv << (g.instance ? 1 : 0) << " candidates="sv << g.cands.size()
                            << " (no compute device was open)"sv;
          }
          if (!g.instance || g.cands.empty()) {
            // 之前重建 instance 失敗、沒有裝置清單：隔一段時間重開一次，不可卡到重啟 server
            if (!flat_mv_session::instance_retry_due(s.instance_tried, now, s.instance_try_ms)) {
              break;
            }
            s.instance_tried = true;
            s.instance_try_ms = now;
            close_instance(g);
            if (!open_instance(g)) {
              BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] Vulkan instance could not be reopened; trying again in "sv
                                 << flat_mv_session::k_instance_retry_ms / 1000 << " s at the earliest"sv;
              break;
            }
            want = choose_device(g, hints);
          }
          open_device(g, want, hints);
          break;
        case flat_mv_session::act_e::move:
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] Vulkan compute device moves to the "sv << vk_device_pick::why_name(want.why)
                          << " GPU for this session (candidate "sv << old << " -> "sv << want.index
                          << ") capture_hint="sv << node_text(cap) << " encoder_hint="sv << node_text(enc);
          close_device(g);
          if (!open_device(g, want, hints)) {
            BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] Vulkan compute device on the aligned GPU failed to open; going back to the previous one"sv;
            close_device(g);
            auto back = want;
            back.index = old;
            back.why = vk_device_pick::why_e::previous;
            open_device(g, back, hints);
          }
          break;
        case flat_mv_session::act_e::repair_device:
          BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] rebuilding the Vulkan compute device before this session: level=device reason="sv << reason
                             << " device_fail_streak="sv << s.health.hard_streak
                             << " candidate "sv << old << " -> "sv << want.index;
          close_device(g);
          open_device(g, want, hints);
          s.health.on_repair(flat_mv_session::repair_e::device, now);
          break;
        case flat_mv_session::act_e::repair_instance:
          BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] rebuilding the Vulkan compute device before this session: level=instance reason="sv << reason
                             << " device_fail_streak="sv << s.health.hard_streak
                             << " (rebuilding the device alone did not help)"sv;
          close_instance(g);
          s.instance_tried = true;
          s.instance_try_ms = now;
          if (open_instance(g)) {
            want = choose_device(g, hints);
            open_device(g, want, hints);
          } else {
            BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] Vulkan instance could not be reopened; later sessions try again"sv;
          }
          s.health.on_repair(flat_mv_session::repair_e::instance, now);
          break;
      }
      return g.dev != VK_NULL_HANDLE;
    }

    engine_t *engine_for(encode_device_t &dev) {
      ensure_init();
      if (!state().avail) {
        return nullptr;
      }
      std::lock_guard lock(state().mu);
      if (state().failed.count(&dev)) {
        return nullptr;
      }
      if (const auto it = state().engines.find(&dev); it != state().engines.end()) {
        return it->second.get();
      }
      // 這個編碼裝置的第一張：先決定這一場用哪個裝置（每一場都重新判斷，上一場的結果不黏到這一場）
      if (!prepare_device(state(), hints_of(dev))) {
        state().failed[&dev] = true;
        BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] no Vulkan compute device for this session; it sends no vectors (the next session tries again)"sv;
        return nullptr;
      }
      auto &slot = state().engines[&dev];
      if (!slot) {
        slot = std::make_unique<engine_t>(state().gpu);
        if (!slot->init()) {
          // §FLAT-MV-SESSION：init 失敗也是「裝置自己的資源建不起來」，結算交給裝置健康（哪一步、VkResult 已由 note_fail 印出）。
          // 沒有這一步的話，init 每場都失敗時不會累積到修復門檻，等於黏到重啟 server。
          state().health.on_end(slot->finish(state().gpu.cur));
          slot.reset();
          state().engines.erase(&dev);
          state().failed[&dev] = true;
          BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] Linux motion estimator init failed; this session sends no vectors (step and VkResult are in the 'vulkan step failed' line; device_fail_streak="sv
                             << state().health.hard_streak << ')';
          return nullptr;
        }
      }
      return slot.get();
    }

  }  // namespace

  bool available() {
    ensure_init();
    return state().avail;
  }

  void observe(encode_device_t &dev, img_t &img) {
    if (dev.flat_mv_codec < 0) {
      return;
    }
    if (auto *eng = engine_for(dev)) {
      eng->observe(dev, img);
    }
  }

  bool take(encode_device_t &dev, std::vector<uint8_t> &nal, bool early) {
    if (dev.flat_mv_codec < 0) {
      return false;
    }
    auto *eng = engine_for(dev);
    if (!eng) {
      return false;
    }
    eng->sync_rate(dev.flat_mv_fps);
    return eng->take(nal, early);
  }

  void release(encode_device_t &dev) {
    std::unique_ptr<engine_t> dead;
    {
      std::lock_guard lock(state().mu);
      auto it = state().engines.find(&dev);
      if (it != state().engines.end()) {
        dead = std::move(it->second);
        state().engines.erase(it);
        // §FLAT-MV-SESSION：這一場的結算交給裝置健康判斷（下一場開始時決定要不要重建裝置）。
        // 資源在鎖外面放（等 fence 最多 500 ms）；closing 讓這段期間別的場次不會把裝置搬走或重建。
        state().health.on_end(dead->finish(state().gpu.cur));
        ++state().closing;
      }
      state().failed.erase(&dev);
    }
    if (dead) {
      dead.reset();
      std::lock_guard lock(state().mu);
      --state().closing;
    }
  }

}  // namespace platf::flat_mv_vk
