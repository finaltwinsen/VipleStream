// §LINUX-VR runtime 的擷取端：xrEndFrame 時把左右眼複製到可匯出的擷取環，交給接收端（見 viple_xr_proto.h）。
// 接收端不在時什麼都不做（每 2 秒試著連一次），遊戲照跑。
#pragma once

#include <vulkan/vulkan.h>
#include <openxr/openxr.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../common/viple_vr_ipc.h"
#include "viple_xr_log.h"
#include "viple_xr_proto.h"

namespace viple_xr {

  struct EyeSource {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    XrRect2Di rect {};
    uint32_t array_index = 0;
  };

  // 要疊到眼圖上的平面層（OpenXR quad layer）
  struct QuadDraw {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    float mvp[2][16] {};   // 每眼一份，row-major
    float uv[4] {0, 0, 1, 1};
    int blend = 0;         // 0 不透明、1 預乘 alpha、2 一般 alpha
    bool eye[2] {true, true};
  };

  inline const uint32_t kQuadVertSpv[] =
#include "quad_vert.inc"
    ;
  inline const uint32_t kQuadFragSpv[] =
#include "quad_frag.inc"
    ;

  class Capture {
  public:
    void init(VkInstance, VkPhysicalDevice phys, VkDevice dev, uint32_t queue_family, VkQueue queue) {
      phys_ = phys;
      dev_ = dev;
      queue_ = queue;
      get_mem_fd_ = (PFN_vkGetMemoryFdKHR) vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
      VkCommandPoolCreateInfo pci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pci.queueFamilyIndex = queue_family;
      if (!get_mem_fd_ || vkCreateCommandPool(dev, &pci, nullptr, &pool_) != VK_SUCCESS) {
        note("[VIPLE-XR-CAP] 停用：裝置沒有 VK_KHR_external_memory_fd 或建不出 command pool");
        return;
      }
      VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      ai.commandPool = pool_;
      ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      ai.commandBufferCount = kSlots;
      VkFenceCreateInfo fci {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      bool ok = vkAllocateCommandBuffers(dev, &ai, cmd_) == VK_SUCCESS;
      for (int i = 0; ok && i < kSlots; i++) ok = vkCreateFence(dev, &fci, nullptr, &fence_[i]) == VK_SUCCESS;
      if (!ok) {
        note("[VIPLE-XR-CAP] 停用：command buffer／fence 配置失敗");
        return;
      }
      VkPhysicalDeviceIDProperties idp {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &idp;
      vkGetPhysicalDeviceProperties2(phys, &p2);
      memcpy(uuid_, idp.deviceUUID, 16);
      init_quad_objects();
      enabled_ = true;
      worker_ = std::thread([this] { worker(); });
    }

    void shutdown() {
      if (worker_.joinable()) {
        {
          std::lock_guard lk(m_);
          stop_ = true;
        }
        cv_.notify_all();
        worker_.join();
      }
      if (!dev_) return;
      vkDeviceWaitIdle(dev_);
      destroy_ring();
      for (auto &kv : views_) {
        vkDestroyImageView(dev_, kv.second.view, nullptr);
      }
      views_.clear();
      if (desc_pool_) vkDestroyDescriptorPool(dev_, desc_pool_, nullptr);
      if (pipe_layout_) vkDestroyPipelineLayout(dev_, pipe_layout_, nullptr);
      if (dsl_) vkDestroyDescriptorSetLayout(dev_, dsl_, nullptr);
      if (sampler_) vkDestroySampler(dev_, sampler_, nullptr);
      if (vs_) vkDestroyShaderModule(dev_, vs_, nullptr);
      if (fs_) vkDestroyShaderModule(dev_, fs_, nullptr);
      for (int i = 0; i < kSlots; i++) {
        if (fence_[i]) vkDestroyFence(dev_, fence_[i], nullptr);
      }
      if (pool_) vkDestroyCommandPool(dev_, pool_, nullptr);
      if (sock_ >= 0) close(sock_);
      sock_ = -1;
      enabled_ = false;
    }

    void on_begin_frame() {}

    /// §VR-IPC：server 的 abstract 擷取名稱（空＝只用路徑式）。任何時候都可以設，下一次連線生效。
    void set_abstract_name(const std::string &name) {
      std::lock_guard lk(name_m_);
      abstract_name_ = name;
    }

    // swapchain 影像要被銷毀之前呼叫（丟掉為它建的 view）
    void forget_image(VkImage image) {
      auto it = views_.find(image);
      if (it == views_.end()) return;
      vkDeviceWaitIdle(dev_);
      vkFreeDescriptorSets(dev_, desc_pool_, 1, &it->second.set);
      vkDestroyImageView(dev_, it->second.view, nullptr);
      views_.erase(it);
    }

    // on_end_frame 開頭會把 tick 加一。呼叫前先蓋章，server 才不會在戳記寫完前看到這一幀。
    uint64_t next_tick() const { return tick_ + 1; }
    uint64_t last_tick() const { return tick_; }

    // 呼叫時 wineopenxr 已鎖住 DXVK 的送出佇列，可以直接用遊戲的 VkQueue
    void on_end_frame(const EyeSource eyes[2], const std::vector<QuadDraw> &quads_in, int64_t display_time_ns) {
      tick_++;
      if (!enabled_ || !eyes[0].image || !eyes[1].image) return;
      const uint32_t ew = (uint32_t) eyes[0].rect.extent.width, eh = (uint32_t) eyes[0].rect.extent.height;
      if (ew == 0 || eh == 0 || eyes[1].rect.extent.width != (int32_t) ew || eyes[1].rect.extent.height != (int32_t) eh) return;
      const VkFormat dst_fmt = (eyes[0].format == VK_FORMAT_B8G8R8A8_SRGB || eyes[0].format == VK_FORMAT_B8G8R8A8_UNORM) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;

      std::unique_lock lk(m_);
      if (sock_ < 0) {
        const int64_t now = mono();
        if (now - last_connect_ns_ < 2000000000ll) return;
        last_connect_ns_ = now;
        lk.unlock();
        const int fd = try_connect();
        lk.lock();
        if (fd < 0) return;
        sock_ = fd;
        ring_sent_ = false;
        for (auto &s : state_) s = FREE;
        note("[VIPLE-XR-CAP] 已連上接收端");
      }
      if (ew * 2 != width_ || eh != height_ || dst_fmt != format_) {
        // 尺寸或格式變了：等還在路上的幀結束再重建
        for (int i = 0; i < kSlots; i++) {
          if (state_[i] == COPYING) return;
        }
        lk.unlock();
        vkDeviceWaitIdle(dev_);
        destroy_ring();
        const bool ok = create_ring(ew * 2, eh, ew, dst_fmt);
        lk.lock();
        if (!ok) {
          enabled_ = false;
          note("[VIPLE-XR-CAP] 停用：建不出擷取環");
          return;
        }
        epoch_++;
        ring_sent_ = false;
        for (auto &s : state_) s = FREE;
      }
      if (!ring_sent_) {
        if (!send_init()) {
          drop_connection_locked("送 InitMsg 失敗");
          return;
        }
        ring_sent_ = true;
      }
      int slot = -1;
      for (int i = 0; i < kSlots; i++) {
        const int c = (int) ((next_slot_ + i) % kSlots);
        if (state_[c] == FREE) {
          slot = c;
          break;
        }
      }
      if (slot < 0) {
        dropped_++;
        return;
      }
      next_slot_ = (uint32_t) slot + 1;
      state_[slot] = COPYING;
      lk.unlock();

      const bool same_class = is_rgba8(eyes[0].format) && is_rgba8(eyes[1].format);
      VkCommandBuffer cb = cmd_[slot];
      vkResetCommandBuffer(cb, 0);
      VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      vkBeginCommandBuffer(cb, &bi);
      const bool one_src = eyes[0].image == eyes[1].image;
      // 來源：遊戲（DXVK）交回來時是 COLOR_ATTACHMENT_OPTIMAL，用完還原
      barrier(cb, eyes[0].image, eyes[0].array_index, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      if (!one_src) barrier(cb, eyes[1].image, eyes[1].array_index, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      for (int e = 0; e < 2; e++) {
        const XrRect2Di &r = eyes[e].rect;
        if (same_class) {
          VkImageCopy c {};
          c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eyes[e].array_index, 1};
          c.srcOffset = {r.offset.x, r.offset.y, 0};
          c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          c.dstOffset = {(int32_t) (e * ew), 0, 0};
          c.extent = {ew, eh, 1};
          vkCmdCopyImage(cb, eyes[e].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ring_[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        } else {
          VkImageBlit b {};
          b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eyes[e].array_index, 1};
          b.srcOffsets[0] = {r.offset.x, r.offset.y, 0};
          b.srcOffsets[1] = {r.offset.x + (int32_t) ew, r.offset.y + (int32_t) eh, 1};
          b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          b.dstOffsets[0] = {(int32_t) (e * ew), 0, 0};
          b.dstOffsets[1] = {(int32_t) (e * ew + ew), (int32_t) eh, 1};
          vkCmdBlitImage(cb, eyes[e].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ring_[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        }
      }
      barrier(cb, eyes[0].image, eyes[0].array_index, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      if (!one_src) barrier(cb, eyes[1].image, eyes[1].array_index, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      // 平面層（遊戲介面、UEVR 選單）疊上去
      std::vector<std::pair<const QuadDraw *, VkDescriptorSet>> quads;
      if (quad_ok_) {
        for (const QuadDraw &q : quads_in) {
          const VkDescriptorSet set = q.image ? set_for(q.image, q.format) : VK_NULL_HANDLE;
          if (set) quads.emplace_back(&q, set);
        }
      }
      if (quads.empty()) {
        barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
      } else {
        barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        for (size_t i = 0; i < quads.size(); i++) {
          bool dup = false;
          for (size_t k = 0; k < i; k++) dup = dup || quads[k].first->image == quads[i].first->image;
          if (!dup) barrier(cb, quads[i].first->image, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        VkRenderPassBeginInfo rbi {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = render_pass_;
        rbi.framebuffer = ring_fb_[slot];
        rbi.renderArea = {{0, 0}, {width_, height_}};
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        for (int e = 0; e < 2; e++) {
          const VkViewport vp {(float) (e * ew), 0.0f, (float) ew, (float) eh, 0.0f, 1.0f};
          const VkRect2D sc {{(int32_t) (e * ew), 0}, {ew, eh}};
          vkCmdSetViewport(cb, 0, 1, &vp);
          vkCmdSetScissor(cb, 0, 1, &sc);
          for (auto &[q, set] : quads) {
            if (!q->eye[e]) continue;
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_[q->blend < 0 || q->blend > 2 ? 0 : q->blend]);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0, 1, &set, 0, nullptr);
            float pc[20];
            memcpy(pc, q->mvp[e], 64);
            memcpy(pc + 16, q->uv, 16);
            vkCmdPushConstants(cb, pipe_layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
            vkCmdDraw(cb, 4, 1, 0, 0);
          }
        }
        vkCmdEndRenderPass(cb);
        for (size_t i = 0; i < quads.size(); i++) {
          bool dup = false;
          for (size_t k = 0; k < i; k++) dup = dup || quads[k].first->image == quads[i].first->image;
          if (!dup) barrier(cb, quads[i].first->image, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        quads_drawn_ += quads.size();
      }
      vkEndCommandBuffer(cb);
      vkResetFences(dev_, 1, &fence_[slot]);
      VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cb;
      const int64_t t_submit = mono();
      const VkResult r = vkQueueSubmit(queue_, 1, &si, fence_[slot]);
      lk.lock();
      if (r != VK_SUCCESS) {
        state_[slot] = FREE;
        note("[VIPLE-XR-CAP] vkQueueSubmit 失敗");
        return;
      }
      pending_.push_back({tick_, (uint32_t) slot, epoch_, t_submit, display_time_ns});
      lk.unlock();
      cv_.notify_all();
    }

    std::string stats() {
      std::lock_guard lk(m_);
      char buf[160];
      snprintf(buf, sizeof(buf), "cap[%s %ux%u sent=%llu acked=%llu dropped=%llu quads=%llu]", sock_ >= 0 ? "on" : "off", width_, height_,
        (unsigned long long) sent_, (unsigned long long) acked_, (unsigned long long) dropped_, (unsigned long long) quads_drawn_);
      return buf;
    }

  private:
    enum SlotState { FREE, COPYING, SENT };
    struct Pending {
      uint64_t tick;
      uint32_t slot, epoch;
      int64_t t_submit, display_time;
    };

    static int64_t mono() {
      timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return (int64_t) ts.tv_sec * 1000000000ll + ts.tv_nsec;
    }

    static void note(const char *s) {
      log_line(s);  // 背景執行緒寫；這裡可能是遊戲交幀的執行緒
    }

    static bool is_rgba8(VkFormat f) {
      return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
    }

    static void barrier(VkCommandBuffer cb, VkImage img, uint32_t layer, VkImageLayout from, VkImageLayout to) {
      VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      b.oldLayout = from;
      b.newLayout = to;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.image = img;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    bool create_ring(uint32_t w, uint32_t h, uint32_t eye_w, VkFormat fmt) {
      VkPhysicalDeviceMemoryProperties mp;
      vkGetPhysicalDeviceMemoryProperties(phys_, &mp);
      for (int i = 0; i < kSlots; i++) {
        VkExternalMemoryImageCreateInfo emi {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &emi;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev_, &ici, nullptr, &ring_[i]) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev_, ring_[i], &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
          if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = t;
            break;
          }
        }
        if (type == UINT32_MAX) return false;
        VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = ring_[i];
        VkExportMemoryAllocateInfo exp {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.pNext = &ded;
        exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &exp;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (vkAllocateMemory(dev_, &ai, nullptr, &ring_mem_[i]) != VK_SUCCESS) return false;
        if (vkBindImageMemory(dev_, ring_[i], ring_mem_[i], 0) != VK_SUCCESS) return false;
        ring_size_[i] = req.size;
      }
      width_ = w;
      height_ = h;
      eye_width_ = eye_w;
      format_ = fmt;
      quad_ok_ = create_quad_targets(w, h, fmt);
      char buf[128];
      snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 擷取環 %ux%u fmt=%d 每張 %llu bytes", w, h, (int) fmt, (unsigned long long) ring_size_[0]);
      note(buf);
      return true;
    }

    void destroy_ring() {
      for (int i = 0; i < 3; i++) {
        if (pipeline_[i]) vkDestroyPipeline(dev_, pipeline_[i], nullptr);
        pipeline_[i] = VK_NULL_HANDLE;
      }
      for (int i = 0; i < kSlots; i++) {
        if (ring_fb_[i]) vkDestroyFramebuffer(dev_, ring_fb_[i], nullptr);
        if (ring_view_[i]) vkDestroyImageView(dev_, ring_view_[i], nullptr);
        ring_fb_[i] = VK_NULL_HANDLE;
        ring_view_[i] = VK_NULL_HANDLE;
      }
      if (render_pass_) vkDestroyRenderPass(dev_, render_pass_, nullptr);
      render_pass_ = VK_NULL_HANDLE;
      quad_ok_ = false;
      for (int i = 0; i < kSlots; i++) {
        if (ring_[i]) vkDestroyImage(dev_, ring_[i], nullptr);
        if (ring_mem_[i]) vkFreeMemory(dev_, ring_mem_[i], nullptr);
        ring_[i] = VK_NULL_HANDLE;
        ring_mem_[i] = VK_NULL_HANDLE;
      }
      width_ = height_ = 0;
    }

    // ---- 平面層：固定物件（sampler、layout、shader），跟擷取環的尺寸無關
    void init_quad_objects() {
      VkSamplerCreateInfo sci {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
      sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      VkDescriptorSetLayoutBinding b {};
      b.binding = 0;
      b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      b.descriptorCount = 1;
      b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      VkDescriptorSetLayoutCreateInfo dci {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dci.bindingCount = 1;
      dci.pBindings = &b;
      VkPushConstantRange pcr {VK_SHADER_STAGE_VERTEX_BIT, 0, 80};
      VkDescriptorPoolSize ps {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64};
      VkDescriptorPoolCreateInfo pci {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
      pci.maxSets = 64;
      pci.poolSizeCount = 1;
      pci.pPoolSizes = &ps;
      VkShaderModuleCreateInfo vsi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      vsi.codeSize = sizeof(kQuadVertSpv);
      vsi.pCode = kQuadVertSpv;
      VkShaderModuleCreateInfo fsi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      fsi.codeSize = sizeof(kQuadFragSpv);
      fsi.pCode = kQuadFragSpv;
      bool ok = vkCreateSampler(dev_, &sci, nullptr, &sampler_) == VK_SUCCESS && vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &dsl_) == VK_SUCCESS;
      if (ok) {
        VkPipelineLayoutCreateInfo pli {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl_;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pcr;
        ok = vkCreatePipelineLayout(dev_, &pli, nullptr, &pipe_layout_) == VK_SUCCESS && vkCreateDescriptorPool(dev_, &pci, nullptr, &desc_pool_) == VK_SUCCESS &&
             vkCreateShaderModule(dev_, &vsi, nullptr, &vs_) == VK_SUCCESS && vkCreateShaderModule(dev_, &fsi, nullptr, &fs_) == VK_SUCCESS;
      }
      quad_objects_ok_ = ok;
      if (!ok) note("[VIPLE-XR-CAP] 平面層停用：建不出 sampler／layout／shader");
    }

    // ---- 平面層：跟擷取環綁在一起的物件（render pass、framebuffer、pipeline）
    bool create_quad_targets(uint32_t w, uint32_t h, VkFormat fmt) {
      if (!quad_objects_ok_) return false;
      VkAttachmentDescription att {};
      att.format = fmt;
      att.samples = VK_SAMPLE_COUNT_1_BIT;
      att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      VkAttachmentReference ref {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      VkSubpassDescription sub {};
      sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
      sub.colorAttachmentCount = 1;
      sub.pColorAttachments = &ref;
      VkRenderPassCreateInfo rci {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
      rci.attachmentCount = 1;
      rci.pAttachments = &att;
      rci.subpassCount = 1;
      rci.pSubpasses = &sub;
      if (vkCreateRenderPass(dev_, &rci, nullptr, &render_pass_) != VK_SUCCESS) return false;
      for (int i = 0; i < kSlots; i++) {
        VkImageViewCreateInfo vci {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = ring_[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(dev_, &vci, nullptr, &ring_view_[i]) != VK_SUCCESS) return false;
        VkFramebufferCreateInfo fci {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = render_pass_;
        fci.attachmentCount = 1;
        fci.pAttachments = &ring_view_[i];
        fci.width = w;
        fci.height = h;
        fci.layers = 1;
        if (vkCreateFramebuffer(dev_, &fci, nullptr, &ring_fb_[i]) != VK_SUCCESS) return false;
      }
      for (int mode = 0; mode < 3; mode++) {
        VkPipelineShaderStageCreateInfo st[2] {};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs_;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs_;
        st[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vi {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        VkPipelineViewportStateCreateInfo vps {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vps.viewportCount = 1;
        vps.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba {};
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        if (mode != 0) {
          ba.blendEnable = VK_TRUE;
          ba.srcColorBlendFactor = mode == 1 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA;
          ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
          ba.colorBlendOp = VK_BLEND_OP_ADD;
          ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
          ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
          ba.alphaBlendOp = VK_BLEND_OP_ADD;
        }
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
        gp.layout = pipe_layout_;
        gp.renderPass = render_pass_;
        if (vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline_[mode]) != VK_SUCCESS) return false;
      }
      return true;
    }

    // 平面層來源影像的 view＋descriptor set（快取）。swapchain 是 sRGB 格式時用 UNORM 的 view 取樣，
    // 拿到的是編碼後的值，跟眼圖（原樣複製）一致。
    VkDescriptorSet set_for(VkImage image, VkFormat fmt) {
      auto it = views_.find(image);
      if (it != views_.end()) return it->second.set;
      if (views_.size() >= 60) return VK_NULL_HANDLE;
      VkFormat vf = fmt;
      if (fmt == VK_FORMAT_B8G8R8A8_SRGB) vf = VK_FORMAT_B8G8R8A8_UNORM;
      else if (fmt == VK_FORMAT_R8G8B8A8_SRGB) vf = VK_FORMAT_R8G8B8A8_UNORM;
      ViewEntry ve {};
      VkImageViewCreateInfo vci {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vci.image = image;
      vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vci.format = vf;
      vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      if (vkCreateImageView(dev_, &vci, nullptr, &ve.view) != VK_SUCCESS) return VK_NULL_HANDLE;
      VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ai.descriptorPool = desc_pool_;
      ai.descriptorSetCount = 1;
      ai.pSetLayouts = &dsl_;
      if (vkAllocateDescriptorSets(dev_, &ai, &ve.set) != VK_SUCCESS) {
        vkDestroyImageView(dev_, ve.view, nullptr);
        return VK_NULL_HANDLE;
      }
      VkDescriptorImageInfo ii {sampler_, ve.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet wr {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      wr.dstSet = ve.set;
      wr.descriptorCount = 1;
      wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      wr.pImageInfo = &ii;
      vkUpdateDescriptorSets(dev_, 1, &wr, 0, nullptr);
      views_[image] = ve;
      return ve.set;
    }

    int try_connect() {
      // §VR-IPC：控制 socket 給了 abstract 擷取名稱就先連那個（Steam 容器裡看不到下面的路徑）；連不上才試路徑
      std::string abstract_name;
      {
        std::lock_guard lk(name_m_);
        abstract_name = abstract_name_;
      }
      if (!abstract_name.empty()) {
        std::string err;
        const int afd = viple_vr_ipc::connect_abstract(abstract_name, getuid(), &err);
        if (afd >= 0) return afd;
        if (!abstract_logged_) {
          abstract_logged_ = true;
          std::string line = "[VIPLE-XR-CAP] @" + abstract_name + " 連不上（" + err + "），改試路徑式 capture.sock";
          note(line.c_str());
        }
      }
      const char *xdg = getenv("XDG_RUNTIME_DIR");
      sockaddr_un addr {};
      addr.sun_family = AF_UNIX;
      snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s/%s", xdg ? xdg : "/tmp", kSocketDir, kSocketName);
      const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
      if (fd < 0) return -1;
      if (connect(fd, (sockaddr *) &addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
      }
      return fd;
    }

    // 持有 m_ 時呼叫
    bool send_init() {
      InitMsg msg {};
      msg.magic = kProtoMagic;
      msg.epoch = epoch_;
      msg.width = width_;
      msg.height = height_;
      msg.eye_width = eye_width_;
      msg.vk_format = (uint32_t) format_;
      msg.pid = (uint32_t) getpid();
      memcpy(msg.device_uuid, uuid_, 16);
      int fds[kSlots];
      for (int i = 0; i < kSlots; i++) {
        msg.alloc_size[i] = ring_size_[i];
        VkMemoryGetFdInfoKHR gi {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gi.memory = ring_mem_[i];
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        if (get_mem_fd_(dev_, &gi, &fds[i]) != VK_SUCCESS) {
          for (int k = 0; k < i; k++) close(fds[k]);
          return false;
        }
      }
      char ctrl[CMSG_SPACE(sizeof(fds))] {};
      iovec iov {&msg, sizeof(msg)};
      msghdr mh {};
      mh.msg_iov = &iov;
      mh.msg_iovlen = 1;
      mh.msg_control = ctrl;
      mh.msg_controllen = sizeof(ctrl);
      cmsghdr *cm = CMSG_FIRSTHDR(&mh);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(fds));
      memcpy(CMSG_DATA(cm), fds, sizeof(fds));
      const ssize_t n = sendmsg(sock_, &mh, MSG_NOSIGNAL);
      for (int fd : fds) close(fd);
      return n == (ssize_t) sizeof(msg);
    }

    // 持有 m_ 時呼叫
    void drop_connection_locked(const char *why) {
      if (sock_ >= 0) close(sock_);
      sock_ = -1;
      ring_sent_ = false;
      for (auto &s : state_) {
        if (s == SENT) s = FREE;
      }
      char buf[128];
      snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 與接收端斷線：%s", why);
      note(buf);
    }

    // 背景執行緒：等 GPU 複製完成後通知接收端；收接收端的 ack
    void worker() {
      std::unique_lock lk(m_);
      while (!stop_) {
        if (pending_.empty()) {
          const int fd = sock_;
          if (fd < 0) {
            cv_.wait_for(lk, std::chrono::milliseconds(200));
            continue;
          }
          lk.unlock();
          pollfd pfd {fd, POLLIN, 0};
          const int pr = poll(&pfd, 1, 2);
          lk.lock();
          if (pr > 0 && sock_ == fd) read_acks_locked();
          continue;
        }
        const Pending p = pending_.front();
        pending_.pop_front();
        lk.unlock();
        const VkResult r = vkWaitForFences(dev_, 1, &fence_[p.slot], VK_TRUE, 2000000000ull);
        const int64_t t_ready = mono();
        lk.lock();
        if (r != VK_SUCCESS || sock_ < 0 || p.epoch != epoch_) {
          state_[p.slot] = FREE;
          continue;
        }
        FrameMsg fm {p.tick, p.epoch, p.slot, p.t_submit, t_ready, p.display_time};
        if (send(sock_, &fm, sizeof(fm), MSG_NOSIGNAL) != (ssize_t) sizeof(fm)) {
          state_[p.slot] = FREE;
          drop_connection_locked("送 FrameMsg 失敗");
          continue;
        }
        state_[p.slot] = SENT;
        sent_++;
        read_acks_locked();
      }
    }

    // 持有 m_ 時呼叫；不阻塞
    void read_acks_locked() {
      for (;;) {
        AckMsg a;
        const ssize_t n = recv(sock_, &a, sizeof(a), MSG_DONTWAIT);
        if (n == (ssize_t) sizeof(a)) {
          if (a.epoch == epoch_ && a.slot < (uint32_t) kSlots && state_[a.slot] == SENT) {
            state_[a.slot] = FREE;
            acked_++;
          }
          continue;
        }
        if (n == 0) drop_connection_locked("接收端關閉");
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) drop_connection_locked("recv 錯誤");
        return;
      }
    }

    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR get_mem_fd_ = nullptr;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_[kSlots] {};
    VkFence fence_[kSlots] {};
    VkImage ring_[kSlots] {};
    VkDeviceMemory ring_mem_[kSlots] {};
    uint64_t ring_size_[kSlots] {};
    uint32_t width_ = 0, height_ = 0, eye_width_ = 0;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    uint8_t uuid_[16] {};
    bool enabled_ = false;

    struct ViewEntry {
      VkImageView view;
      VkDescriptorSet set;
    };
    std::unordered_map<VkImage, ViewEntry> views_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE;
    VkRenderPass render_pass_ = VK_NULL_HANDLE;
    VkImageView ring_view_[kSlots] {};
    VkFramebuffer ring_fb_[kSlots] {};
    VkPipeline pipeline_[3] {};
    bool quad_objects_ok_ = false, quad_ok_ = false;
    uint64_t quads_drawn_ = 0;

    std::mutex name_m_;
    std::string abstract_name_;
    bool abstract_logged_ = false;

    std::mutex m_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_ = false;
    int sock_ = -1;
    bool ring_sent_ = false;
    int64_t last_connect_ns_ = 0;
    uint32_t epoch_ = 0, next_slot_ = 0;
    SlotState state_[kSlots] {FREE, FREE, FREE};
    std::deque<Pending> pending_;
    uint64_t tick_ = 0, sent_ = 0, acked_ = 0, dropped_ = 0;
  };

}  // namespace viple_xr
