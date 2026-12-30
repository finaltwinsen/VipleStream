// §LINUX-VR runtime 的擷取端：xrEndFrame 時把左右眼複製到可匯出的擷取環，交給接收端（見 viple_xr_proto.h）。
// 接收端不在時什麼都不做（每 2 秒試著連一次），遊戲照跑。
// §VR-XR-PORT（2026-12-08）：連線與 handle 傳遞在 viple_xr_capture_link.h（Linux OPAQUE_FD＋SCM_RIGHTS、
// Windows OPAQUE_WIN32＋named pipe）。D3D11（DXVK）binding 用 set_queue_lock() 掛上 DXVK 的送出佇列鎖，
// EyeSource／QuadDraw 的 layout 由呼叫端每幀查（DXVK 的影像不一定在 COLOR_ATTACHMENT_OPTIMAL）。
#pragma once

#if defined(_WIN32) && !defined(VK_USE_PLATFORM_WIN32_KHR)
  #define VK_USE_PLATFORM_WIN32_KHR  // VkMemoryGetWin32HandleInfoKHR（要在第一次 include vulkan.h 之前）
#endif
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../common/viple_swap_eyes.h"
#include "../common/viple_vr_capture_status.h"
#include "../common/viple_vr_ipc.h"
#include "../common/viple_xr_quads.h"
#include "viple_xr_capture_link.h"
#include "viple_xr_capture_slots.h"
#include "viple_xr_capture_wait.h"
#include "viple_xr_queue_trim.h"
#include "viple_xr_log.h"
#include "viple_xr_platform.h"
#include "viple_xr_proto.h"
#include "viple_xr_ring_policy.h"

namespace viple_xr {

  struct EyeSource {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    XrRect2Di rect {};
    uint32_t array_index = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;  ///< 影像平常所在的 layout（複製前後都回到這裡）
    /// 影像建立時的格式。D3D11 的 sRGB swapchain 底下其實是 UNORM（DXGI 的 TYPELESS），blit 看的是這個格式：
    /// 當成 sRGB 先 blit 進 sRGB 暫存圖會多編碼一次、畫面偏亮。UNDEFINED＝與 format 相同
    VkFormat image_format = VK_FORMAT_UNDEFINED;
    VkFormat blit_format() const { return image_format != VK_FORMAT_UNDEFINED ? image_format : format; }
  };

  // 要疊到眼圖上的平面層（OpenXR quad layer）
  struct QuadDraw {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t array_index = 0;  // §REVIEW-1215 R032：QuadDraw 要記住 subImage.imageArrayIndex，取樣與屏障都只處理這一層
    float mvp[2][16] {};   // 每眼一份，row-major
    float uv[4] {0, 0, 1, 1};
    uint32_t pipe = 0;     // 混色與前後（viple_xr_quads::pipe_of）。清單已照要畫的順序排好
    uint64_t content = 0, source = 0;  // 給雙卡 layer：這個 swapchain 交回過幾次、哪一個 swapchain
    bool eye[2] {true, true};
    VkImageLayout layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;  ///< 同 EyeSource::layout
  };

  /// 擷取在遊戲的 VkQueue 上送指令。queue 由別人（DXVK）同時在用時，送出與 vkDeviceWaitIdle 前後要拿它的鎖。
  /// lock 為空＝呼叫端已經保證獨佔（Vulkan binding；wineopenxr 在 xrEndFrame 期間本來就鎖著 DXVK 的佇列）。
  struct QueueLock {
    void (*lock)(void *ctx) = nullptr;
    void (*unlock)(void *ctx) = nullptr;
    void *ctx = nullptr;
  };

#if defined(_WIN32)
  inline constexpr VkExternalMemoryHandleTypeFlagBits kCaptureMemHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#else
  inline constexpr VkExternalMemoryHandleTypeFlagBits kCaptureMemHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif

  inline const uint32_t kQuadVertSpv[] =
#include "quad_vert.inc"
    ;
  inline const uint32_t kQuadFragSpv[] =
#include "quad_frag.inc"
    ;

  class Capture {
  public:
    void init(VkInstance, VkPhysicalDevice phys, VkDevice dev, uint32_t queue_family, VkQueue queue) {
      wait_.reset();
      trim_.reset();
      phys_ = phys;
      dev_ = dev;
      queue_ = queue;
#if defined(_WIN32)
      get_mem_win32_ = (PFN_vkGetMemoryWin32HandleKHR) vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandleKHR");
      const bool can_export = get_mem_win32_ != nullptr;
      const char *no_export = "[VIPLE-XR-CAP] 停用：裝置沒有 VK_KHR_external_memory_win32 或建不出 command pool";
#else
      get_mem_fd_ = (PFN_vkGetMemoryFdKHR) vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
      const bool can_export = get_mem_fd_ != nullptr;
      const char *no_export = "[VIPLE-XR-CAP] 停用：裝置沒有 VK_KHR_external_memory_fd 或建不出 command pool";
#endif
      VkCommandPoolCreateInfo pci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pci.queueFamilyIndex = queue_family;
      if (!can_export || vkCreateCommandPool(dev, &pci, nullptr, &pool_) != VK_SUCCESS) {
        note(no_export);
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
          wait_.cancel_all_pending();
        }
        cv_.notify_all();
        worker_.join();
      }
      if (!dev_) return;
      wait_idle();
      destroy_ring();
      for (auto &kv : views_) {
        for (ViewEntry &ve : kv.second) vkDestroyImageView(dev_, ve.view, nullptr);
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
      link_.close();
      enabled_ = false;
    }

    void on_begin_frame() {}

    /// D3D11（DXVK）binding：送出與 vkDeviceWaitIdle 前後要拿 DXVK 的送出佇列鎖。init 之前設。
    void set_queue_lock(const QueueLock &q) {
      qlock_ = q;
    }

    /// §VR-IPC：server 的 abstract 擷取名稱（空＝只用路徑式）。任何時候都可以設，下一次連線生效。
    void set_abstract_name(const std::string &name) {
      std::lock_guard lk(name_m_);
      abstract_name_ = name;
    }

    /// §DUAL-SWAP-EYES：xrLocateViews 已把左右眼對調（第 0 眼畫使用者右眼）時，自己擷取並排要把
    /// 兩眼放進的半邊跟著對調（第 0 眼的畫面進右半），不然主機照左右半分會相反。本場次決定一次之後不變。
    void set_swap_eyes(bool on) {
      swap_eyes_ = on;
    }

    // swapchain 影像要被銷毀之前呼叫（丟掉為它建的 view）
    void forget_image(VkImage image) {
      cancel_wait();  // §VR-CAP-WAIT：swapchain 重建不可以讓 xrWaitFrame 卡在舊的 fence
      auto it = views_.find(image);
      if (it == views_.end()) return;
      wait_idle();
      for (ViewEntry &ve : it->second) {
        vkFreeDescriptorSets(dev_, desc_pool_, 1, &ve.set);
        vkDestroyImageView(dev_, ve.view, nullptr);
        view_count_--;
      }
      views_.erase(it);
    }

    // on_end_frame 開頭會把 tick 加一。呼叫前先蓋章，server 才不會在戳記寫完前看到這一幀。
    uint64_t next_tick() const { return tick_ + 1; }
    uint64_t last_tick() const { return tick_; }

    // 呼叫時 wineopenxr 已鎖住 DXVK 的送出佇列，可以直接用遊戲的 VkQueue
    // frame_id＝遊戲的 xrEndFrame 序號（§VR-CAP-WAIT 以它對第 k−2 幀）；frame_wait_ns＝這一幀在 xrWaitFrame 等的時間。
    void on_end_frame(const EyeSource eyes[2], const std::vector<QuadDraw> &quads_in, int64_t display_time_ns, uint64_t frame_id = 0, int64_t frame_wait_ns = 0) {
      tick_++;
      if (frame_id != 0 && wait_tracking_.load(std::memory_order_relaxed)) {
        // 先當這一幀被丟掉（沒有 fence）；真的送出複製才在下面改成有待等的 fence。
        std::lock_guard lk(m_);
        wait_.note_dropped(frame_id);
      }
      if (!enabled_ || !eyes[0].image || !eyes[1].image) return;
      // §RECT-FLIP（2026-12-16）：負的寬或高＝這個方向要翻轉（OpenComposite、xrizer 用它表示上下顛倒的貼圖；The Forest、Tilt Brush）。
      // 尺寸取絕對值；翻轉靠 blit 的起訖座標對調，所以這種幀一定走 blit
      const uint32_t ew = (uint32_t) std::abs(eyes[0].rect.extent.width), eh = (uint32_t) std::abs(eyes[0].rect.extent.height);
      if (ew == 0 || eh == 0 || std::abs(eyes[1].rect.extent.width) != (int32_t) ew || std::abs(eyes[1].rect.extent.height) != (int32_t) eh) return;
      const bool flip = eyes[0].rect.extent.width < 0 || eyes[0].rect.extent.height < 0 || eyes[1].rect.extent.width < 0 || eyes[1].rect.extent.height < 0;
      // §REVIEW-1215 R032：不修——非 8 位元的投影層（runtime 自己公告的 R16G16B16A16_SFLOAT、A2B10G10R10）照舊走 blit 轉進擷取環；
      // 非整數格式之間的 vkCmdBlitImage 合法，改成略過擷取會讓選這兩種格式的遊戲整場沒有畫面
      const VkFormat dst_fmt = is_bgra8(eyes[0].format) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;

      std::unique_lock lk(m_);
      if (!link_.valid()) {
        const int64_t now = mono();
        if (now - last_connect_ns_ < 2000000000ll) return;
        last_connect_ns_ = now;
        lk.unlock();
        CaptureLink nl = try_connect();
        lk.lock();
        if (!nl.valid()) return;
        link_ = nl;
        ring_sent_ = false;
        // §REVIEW-1214 U065#2b：以前這裡把每個 slot 都清成 FREE，連還在 GPU 上寫的 COPYING 也是，下一幀就可能
        // reset 還 pending 的 command buffer、跟還沒寫完的複製搶同一張環影像。現在只收 SENT；COPYING 等背景執行緒
        // 確認 fence 完成才放（連線世代不同，那一幀不會送給新的接收端）。
        slots_on_reconnect(state_, kSlots);
        conn_gen_++;
        note("[VIPLE-XR-CAP] 已連上接收端");
      }
      if (ew * 2 != width_ || eh != height_ || dst_fmt != format_) {
        // 尺寸或格式變了：跟雙卡 layer 2.0.569 一樣，新尺寸要連續 30 幀不變才重建（前 2 次立即、之後每 10 秒最多一次），
        // 其餘時間把這一幀縮放進現有的環，不再每次 imageRect 改變就重建。等還在路上的幀結束再動。
        for (int i = 0; i < kSlots; i++) {
          if (state_[i] == COPYING) return;
        }
        const int64_t now = mono();
        if (ring_next_retry_ns_ != 0 && now < ring_next_retry_ns_) return;
        const bool had_ring = (width_ != 0 || height_ != 0);
        // §REVIEW-1215 R032：兩眼都是 RGBA8/BGRA8 時 blit 可以處理通道順序差異（BGRA↔RGBA），
        // 所以不再要求兩眼的通道順序相同；只有 copy 路徑需要另外逐眼比對。
        const bool blit_ok = is_rgba8(eyes[0].format) && is_rgba8(eyes[1].format);
        const MpRingAction act = ring_policy_.decide(width_, height_, (uint32_t) format_, ew * 2, eh, (uint32_t) dst_fmt, now, blit_ok);
        if (act == MpRingAction::Skip) {
          scaling_ = false;
          return;
        }
        if (act == MpRingAction::BlitScale) {
          lk.unlock();
          const bool tmp_ok = ensure_scale_tmp(eyes[0].blit_format(), eyes[1].blit_format(), dst_fmt);
          lk.lock();
          if (!tmp_ok) return;
          if (!scaling_) {
            scaling_ = true;
            scale_enters_++;
            char buf[192];
            snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 進入縮放模式（來源 %ux%u → 環每眼 %ux%u，第 %u 次；環再穩定 30 幀才重建）", ew, eh, eye_width_,
              height_, scale_enters_);
            note(buf);
          }
          scale_frames_++;
          if (scale_log_ns_ == 0 || now - scale_log_ns_ >= 10000000000ll) {
            scale_log_ns_ = now;
            char buf[192];
            snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 縮放模式摘要（本視窗 %llu 幀，累計 %llu 幀，來源 %ux%u → 環每眼 %ux%u）",
              (unsigned long long) scale_win_, (unsigned long long) scale_frames_, ew, eh, eye_width_, height_);
            note(buf);
            scale_win_ = 0;
          }
          scale_win_++;
        } else {
          scaling_ = false;
          if (had_ring && wait_tracking_.load(std::memory_order_relaxed)) {
            // §VR-CAP-WAIT：舊環的等待一律取消，重建不可以卡住 xrWaitFrame（不是逾時）。
            wait_.cancel_all_pending();
            cv_.notify_all();
          }
          lk.unlock();
          if (had_ring) {
            wait_idle();
            destroy_ring();
          }
          const char *fail_step = "";
          VkResult fail_res = VK_SUCCESS;
          VkDeviceSize fail_bytes = 0;
          int fail_slot = 0;
          const bool ok = create_ring(ew * 2, eh, ew, dst_fmt, &fail_step, &fail_res, &fail_bytes, &fail_slot);
          lk.lock();
          if (!ok) {
            const int64_t fail_now = mono();
            if (ring_first_fail_ns_ == 0) ring_first_fail_ns_ = fail_now;
            ring_fail_count_++;
            // 前 60 秒每 1 秒重試，之後每 5 秒重試直到成功或場次結束
            const int64_t delay_ns = (fail_now - ring_first_fail_ns_ < 60000000000ll) ? 1000000000ll : 5000000000ll;
            ring_next_retry_ns_ = fail_now + delay_ns;
            char buf[240];
            snprintf(buf, sizeof(buf),
              "[VIPLE-XR-CAP] 建擷取環失敗（%ux%u fmt=%d slot=%d %s VkResult=%d size=%llu bytes，第 %u 次，%lld 秒後重試）",
              ew * 2, eh, (int) dst_fmt, fail_slot, fail_step, (int) fail_res, (unsigned long long) fail_bytes,
              ring_fail_count_, (long long) (delay_ns / 1000000000ll));
            note(buf);
            return;
          }
          if (ring_fail_count_ > 0) {
            char buf[160];
            snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 建擷取環重試成功（重試 %u 次，%ux%u fmt=%d）",
              ring_fail_count_, ew * 2, eh, (int) dst_fmt);
            note(buf);
          }
          ring_fail_count_ = 0;
          ring_first_fail_ns_ = 0;
          ring_next_retry_ns_ = 0;
          if (had_ring) {
            ring_policy_.note_rebuilt(mono());
            char buf[160];
            snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 擷取環重建（第 %u 次，每眼 %ux%u fmt=%d）", ring_policy_.rebuilds, ew, eh, (int) dst_fmt);
            note(buf);
          } else {
            ring_policy_.note_created(mono());
          }
          epoch_++;
          ring_sent_ = false;
          for (auto &s : state_) s = FREE;
        }
      } else {
        ring_policy_.reset_pending();
        scaling_ = false;
      }
      if (flip && !scaling_) {
        lk.unlock();
        const bool tmp_ok = ensure_scale_tmp(eyes[0].blit_format(), eyes[1].blit_format(), dst_fmt);
        lk.lock();
        if (!tmp_ok) return;
        if (!flip_noted_) {
          flip_noted_ = true;
          char buf[160];
          snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 遊戲送來的畫面要翻轉（imageRect %dx%d），擷取時轉正", eyes[0].rect.extent.width, eyes[0].rect.extent.height);
          note(buf);
        }
      }
      if (!ring_sent_) {
        if (!send_init()) {
          drop_connection_locked("送 InitMsg 失敗");
          return;
        }
        ring_sent_ = true;
      }
      // §REVIEW-1224 P9-2：都忙時先收 ack 再找（pick_slot）；收 ack 時可能斷線，link 沒了就跟沒連上一樣直接返回
      const SlotPick pick = pick_slot(state_, kSlots, next_slot_, [this] {
        read_acks_locked();
        return link_.valid();
      });
      if (!pick.link) return;
      const int slot = pick.slot;
      if (slot < 0) {
        dropped_++;
        return;
      }
      next_slot_ = (uint32_t) slot + 1;
      state_[slot] = COPYING;
      lk.unlock();

      const bool same_class = is_rgba8(eyes[0].format) && is_rgba8(eyes[1].format);
      const bool exact = (!scaling_ && !flip && (int32_t) eye_width_ == ew && (int32_t) height_ == eh);
      // §REVIEW-1215 R032：copy 不做通道轉換。右眼 swapchain 的 BGRA／RGBA 排列若與左眼（決定 dst_fmt）不同，
      // 右眼必須走 blit（由 Vulkan 做通道轉換），不能原樣 vkCmdCopyImage。
      const bool eye_bgra[2] = {is_bgra8(eyes[0].format), is_bgra8(eyes[1].format)};
      VkCommandBuffer cb = cmd_[slot];
      vkResetCommandBuffer(cb, 0);
      VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      vkBeginCommandBuffer(cb, &bi);
      // §REVIEW-1213 H16：barrier() 只轉一層。兩眼共用同一張影像但在不同層（xrizer 的 OpenVR 路徑：一個兩層 swapchain，
      // 第 0 層左眼、第 1 層右眼）時，原本只轉第 0 層，右眼那層留在 COLOR_ATTACHMENT_OPTIMAL 就被 vkCmdCopyImage 讀
      // （VUID-vkCmdCopyImage-srcImageLayout-00128；tile-based GPU 可能黑畫面或 device lost）。只有「同一張影像、同一層」
      // （左右並排在一層裡）才只轉一次。
      const bool one_src = eyes[0].image == eyes[1].image && eyes[0].array_index == eyes[1].array_index;
      // 來源：遊戲（DXVK）交回來時是 COLOR_ATTACHMENT_OPTIMAL（D3D11 binding 由呼叫端查到實際的 layout），用完還原
      barrier(cb, eyes[0].image, eyes[0].array_index, eyes[0].layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      if (!one_src) barrier(cb, eyes[1].image, eyes[1].array_index, eyes[1].layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      for (int e = 0; e < 2; e++) {
        const int dst_e = vswap::wire_index(e, swap_eyes_);  // §DUAL-SWAP-EYES：落到環的哪一半
        const XrRect2Di &r = eyes[e].rect;
        if (exact && same_class && eye_bgra[e] == eye_bgra[0]) {
          VkImageCopy c {};
          c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eyes[e].array_index, 1};
          c.srcOffset = {r.offset.x, r.offset.y, 0};
          c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          c.dstOffset = {(int32_t) (dst_e * eye_width_), 0, 0};
          c.extent = {ew, eh, 1};
          vkCmdCopyImage(cb, eyes[e].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ring_[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        } else {
          // 縮放模式或來源格式要轉換：縮／放大到環的每眼區域，線性濾波（縮小不閃爍）
          const VkImage tmp = (scaling_ || flip) ? scale_tmp_img_[e] : VK_NULL_HANDLE;
          VkImage blit_dst = ring_[slot];
          VkImageLayout blit_dst_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          int32_t dx = (int32_t) (dst_e * eye_width_);
          int32_t dy = 0;
          int32_t dw = (int32_t) eye_width_;
          int32_t dh = (int32_t) height_;
          if (tmp) {
            // sRGB 來源：先 blit 進同格式（sRGB）的暫存圖，再逐位元複製進 UNORM 的環，避免 blit 順便解碼而變暗
            barrier(cb, tmp, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            blit_dst = tmp;
            dx = 0;
            dw = (int32_t) eye_width_;
          }
          VkImageBlit b {};
          b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, eyes[e].array_index, 1};
          b.srcOffsets[0] = {r.offset.x, r.offset.y, 0};
          b.srcOffsets[1] = {r.offset.x + r.extent.width, r.offset.y + r.extent.height, 1};
          b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          b.dstOffsets[0] = {dx, dy, 0};
          b.dstOffsets[1] = {dx + dw, dy + dh, 1};
          vkCmdBlitImage(cb, eyes[e].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, blit_dst, blit_dst_layout, 1, &b, VK_FILTER_LINEAR);
          if (tmp) {
            barrier(cb, tmp, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageCopy c {};
            c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.srcOffset = {0, 0, 0};
            c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.dstOffset = {(int32_t) (dst_e * eye_width_), 0, 0};
            c.extent = {eye_width_, height_, 1};
            vkCmdCopyImage(cb, tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ring_[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
          }
        }
      }
      barrier(cb, eyes[0].image, eyes[0].array_index, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, eyes[0].layout);
      if (!one_src) barrier(cb, eyes[1].image, eyes[1].array_index, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, eyes[1].layout);
      // 平面層（遊戲介面、UEVR 選單）疊上去。§REVIEW-1215 R032：改用成員向量重用容量，避免每幀配置。
      quad_sets_.clear();
      if (quad_ok_) {
        for (const QuadDraw &q : quads_in) {
          const VkDescriptorSet set = q.image ? set_for(q.image, q.format, q.array_index) : VK_NULL_HANDLE;
          if (set) quad_sets_.emplace_back(&q, set);
          else if (quads_failed_++ == 0) note("[VIPLE-XR-QUAD] cannot sample a quad layer image (view or descriptor failed); that layer is not drawn");
        }
      }
      if (quad_sets_.empty()) {
        barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
      } else {
        barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        for (size_t i = 0; i < quad_sets_.size(); i++) {
          bool dup = false;
          for (size_t k = 0; k < i; k++) {
            dup = dup || (quad_sets_[k].first->image == quad_sets_[i].first->image && quad_sets_[k].first->array_index == quad_sets_[i].first->array_index);
          }
          if (!dup) barrier(cb, quad_sets_[i].first->image, quad_sets_[i].first->array_index, quad_sets_[i].first->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        VkRenderPassBeginInfo rbi {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = render_pass_;
        rbi.framebuffer = ring_fb_[slot];
        rbi.renderArea = {{0, 0}, {width_, height_}};
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        for (int e = 0; e < 2; e++) {
          // §REVIEW-1215 R032：縮放模式下眼圖被 blit 到環的 eye_width_×height_ 區域；平面層的 viewport／scissor
          // 也要跟著用環的眼尺寸，不能用本幀來源的 ew／eh（放大時右眼會超出 renderArea、縮小時對不上）。
          // §DUAL-SWAP-EYES：畫面放進環的半邊已對調，viewport／scissor 要跟著到同一半；mvp／eyeVisibility 仍按第 e 眼（slot）
          const int dst_e = vswap::wire_index(e, swap_eyes_);
          const VkViewport vp {(float) (dst_e * eye_width_), 0.0f, (float) eye_width_, (float) height_, 0.0f, 1.0f};
          const VkRect2D sc {{(int32_t) (dst_e * eye_width_), 0}, {(int32_t) eye_width_, (int32_t) height_}};
          vkCmdSetViewport(cb, 0, 1, &vp);
          vkCmdSetScissor(cb, 0, 1, &sc);
          for (auto &[q, set] : quad_sets_) {
            if (!q->eye[e]) continue;
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_[q->pipe < viple_xr_quads::kPipes ? q->pipe : 0]);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0, 1, &set, 0, nullptr);
            float pc[20];
            memcpy(pc, q->mvp[e], 64);
            memcpy(pc + 16, q->uv, 16);
            vkCmdPushConstants(cb, pipe_layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
            vkCmdDraw(cb, 4, 1, 0, 0);
          }
        }
        vkCmdEndRenderPass(cb);
        for (size_t i = 0; i < quad_sets_.size(); i++) {
          bool dup = false;
          for (size_t k = 0; k < i; k++) {
            dup = dup || (quad_sets_[k].first->image == quad_sets_[i].first->image && quad_sets_[k].first->array_index == quad_sets_[i].first->array_index);
          }
          if (!dup) barrier(cb, quad_sets_[i].first->image, quad_sets_[i].first->array_index, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, quad_sets_[i].first->layout);
        }
        barrier(cb, ring_[slot], 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        quads_drawn_ += quad_sets_.size();
      }
      vkEndCommandBuffer(cb);
      vkResetFences(dev_, 1, &fence_[slot]);
      VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cb;
      const int64_t t_submit = mono();
      queue_lock();
      const VkResult r = vkQueueSubmit(queue_, 1, &si, fence_[slot]);
      queue_unlock();
      lk.lock();
      if (r != VK_SUCCESS) {
        state_[slot] = FREE;
        note("[VIPLE-XR-CAP] vkQueueSubmit 失敗");
        return;
      }
      if (frame_id != 0 && wait_tracking_.load(std::memory_order_relaxed)) {
        wait_.note_submitted(frame_id, 1);
        trim_.note_submitted(frame_id, t_submit, trim_period_ns_);
      }
      // §VR-RSCALE-RT：server 用 t_ready − t_submit 量顯示卡時間；把這一幀的等待時間往前放，避免佇列變淺被當成變閒。
      const int64_t reported_submit = capture_wait_adjusted_submit_ns(t_submit, frame_wait_ns);
      pending_.push_back({tick_, (uint32_t) slot, epoch_, conn_gen_, reported_submit, display_time_ns, frame_id});
      lk.unlock();
      cv_.notify_all();
    }

    /// 開啟／關閉這一場的等待追蹤（runtime.conf 的 wait_capture_fence）。關閉時 on_end_frame／worker 不碰 wait_。
    void set_wait_enabled(bool on) {
      const bool was = wait_tracking_.exchange(on, std::memory_order_relaxed);
      if (on || !was) {
        return;
      }
      std::lock_guard lk(m_);
      wait_.cancel_all_pending();
      cv_.notify_all();
    }

    /// 換等待對象（runtime 自己擷取 ↔ 一卡一眼 layer 擷取）時把等待狀態與統計重新起算，免得舊紀錄對到新的幀號。
    void reset_wait() {
      std::lock_guard lk(m_);
      wait_.reset();
      trim_.reset();
      cv_.notify_all();
    }

    /// §VR-CAP-WAIT：等 frame_k−2 幀的擷取 fence（單卡一個 fence），最多 period_ns。
    /// 呼叫端不可持有 inst->m；這裡只在 m_ 下查狀態，等待時放掉 m_ 睡在 cv_ 上。
    /// 回傳實際等了幾 ns（0＝不用等）。期限到、被取消、場次結束或錯誤都不會卡住遊戲。
    /// 等完之後再照 §VR-QUEUE-TRIM 往後挪一小段（最多兩格，顯示卡沒吃滿時是 0）。
    int64_t wait_frame_fence(uint64_t frame_k, int64_t period_ns) {
      const int64_t start = mono();
      const int64_t waited = wait_frame_fence_only(frame_k, period_ns);
      int64_t release = 0;
      {
        std::lock_guard lk(m_);
        if (!stop_ && !wait_.session_disabled()) release = trim_.release_at(frame_k);
      }
      if (release <= mono()) return waited;
      plat::sleep_until_ns(release);  // 不拿鎖；時間有上限，離場時不必叫醒
      return mono() - start;
    }

    /// §VR-QUEUE-TRIM：runtime.conf 的 wait_trim（預設開；0＝只等第 k−2 張，對照用）
    void set_trim_enabled(bool on) {
      std::lock_guard lk(m_);
      trim_.set_enabled(on);
    }

    int64_t wait_frame_fence_only(uint64_t frame_k, int64_t period_ns) {
      std::unique_lock lk(m_);
      trim_period_ns_ = period_ns;
      const int64_t start = mono();
      const CaptureWaitDecision d = wait_.decide(frame_k, CaptureWaitMode::Single, start, period_ns);
      if (!d.wait) {
        return 0;
      }
      const bool was_disabled = wait_.session_disabled();
      for (;;) {
        const int64_t now = mono();
        if (wait_.frame_done(d.frame)) {
          wait_.note_result(d.frame, CaptureWaitResult::Done, now - start);
          return now - start;
        }
        if (stop_ || !wait_.frame_waitable(d.frame)) {
          wait_.note_result(d.frame, CaptureWaitResult::Cancelled, now - start);
          return now - start;  // 取消不是逾時；真的有等到時間照樣算，遊戲沒有被卡住
        }
        if (now >= d.deadline_ns) {
          wait_.note_result(d.frame, CaptureWaitResult::Timeout, now - start);
          if (!was_disabled && wait_.session_disabled()) {
            char buf[160];
            snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 擷取等待連續逾時 %d 次，先停用一段時間再試", kCaptureWaitMaxTimeouts);
            note(buf);
          }
          return now - start;
        }
        cv_.wait_for(lk, std::chrono::nanoseconds(d.deadline_ns - now));
      }
    }

    /// §VR-CAP-WAIT：一卡一眼時，雙卡 layer 在兩張卡各擷取一眼。等第 k−2 幀的兩個 fence 都完成，最多 period_ns。
    /// frame_seq＝呼叫當下 eye_state.frame_tick（上一格 BeginFrame 的 tick），接下來要畫的是下一個。layer 目前沒有
    /// 有效的兩張卡分眼擷取、或這一幀沒有送出兩個 fence（被丟掉、沒有紀錄）都不等。不拿 layer 的鎖；只在 m_ 下
    /// 讀共享狀態的快照，等待時放掉 m_ 睡在 cv_ 上（cancel_wait 立刻叫醒），每 250 µs 再看一次共享狀態。
    /// 回傳實際等了幾 ns（0＝不用等）。期限到、被取消、layer 停分眼或裝置錯誤都不會卡住遊戲。
    int64_t wait_layer_frame_fence(uint64_t frame_seq, int64_t period_ns, const viple_vr_capture::Status *status) {
      uint64_t target = 0;
      if (!status || !viple_vr_capture::status_header_ok(status) || !layer_capture_wait_target(frame_seq, &target)) {
        return 0;
      }
      const uint64_t frame_k = frame_seq + 1;
      const viple_vr_capture::HeaderView h0 = viple_vr_capture::read_header(status);
      if (!h0.ok || h0.tick_source != viple_vr_capture::kTickSourceFrameTick) {
        return 0;
      }
      const uint32_t epoch = h0.epoch;
      const viple_vr_capture::FrameView snap0 = viple_vr_capture::read_frame(status, target, epoch);
      if (!snap0.valid || snap0.dropped || !snap0.submitted) {
        return 0;  // 沒有紀錄或被丟掉：不等，也不拿別的幀頂替
      }
      std::unique_lock lk(m_);
      const int64_t start = mono();
      if (stop_) {
        return 0;
      }
      // 進了 m_ 再確認一次，避免剛才的無鎖快照已經過期
      const viple_vr_capture::HeaderView h1 = viple_vr_capture::read_header(status);
      const viple_vr_capture::FrameView snap1 = viple_vr_capture::read_frame(status, target, epoch);
      if (!h1.ok || h1.epoch != epoch || h1.tick_source != viple_vr_capture::kTickSourceFrameTick || !snap1.valid || snap1.dropped || !snap1.submitted) {
        return 0;
      }
      wait_.note_submitted(target, 2);
      if (snap1.done_mask & 1) wait_.note_fence_done(target, 1);
      if (snap1.done_mask & 2) wait_.note_fence_done(target, 2);
      const CaptureWaitDecision d = wait_.decide(frame_k, CaptureWaitMode::Dual, start, period_ns);
      if (!d.wait) {
        return 0;
      }
      const bool was_disabled = wait_.session_disabled();
      constexpr int64_t kPollNs = 250000;  // layer 沒有跨模組的通知；0.25 ms 看一次共享狀態
      for (;;) {
        const int64_t now = mono();
        const viple_vr_capture::HeaderView hh = viple_vr_capture::read_header(status);
        const viple_vr_capture::FrameView fv = viple_vr_capture::read_frame(status, target, epoch);
        if (!hh.ok || hh.epoch != epoch || hh.tick_source != viple_vr_capture::kTickSourceFrameTick || !fv.valid || fv.dropped || !fv.submitted) {
          wait_.note_result(d.frame, CaptureWaitResult::Cancelled, now - start);
          return now - start;  // 場次結束、重建、layer 停分眼／裝置錯誤、掉幀：不是逾時
        }
        if (fv.done_mask & 1) wait_.note_fence_done(d.frame, 1);
        if (fv.done_mask & 2) wait_.note_fence_done(d.frame, 2);
        if (wait_.frame_done(d.frame)) {
          wait_.note_result(d.frame, CaptureWaitResult::Done, now - start);
          return now - start;
        }
        if (stop_ || !wait_.frame_waitable(d.frame)) {
          wait_.note_result(d.frame, CaptureWaitResult::Cancelled, now - start);
          return now - start;
        }
        if (now >= d.deadline_ns) {
          wait_.note_result(d.frame, CaptureWaitResult::Timeout, now - start);
          if (!was_disabled && wait_.session_disabled()) {
            char buf[160];
            snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 擷取等待連續逾時 %d 次，先停用一段時間再試", kCaptureWaitMaxTimeouts);
            note(buf);
          }
          return now - start;
        }
        const int64_t left = d.deadline_ns - now;
        cv_.wait_for(lk, std::chrono::nanoseconds(left < kPollNs ? left : kPollNs));
      }
    }

    /// 場次結束、離開、swapchain 重建、錯誤：叫醒正在等的 xrWaitFrame（不是逾時，不停用整場）。
    void cancel_wait() {
      if (!wait_tracking_.load(std::memory_order_relaxed)) {
        return;
      }
      std::lock_guard lk(m_);
      wait_.cancel_all_pending();
      cv_.notify_all();
    }

    /// 定期統計行的等待欄位（取走本視窗樣本）：等了幾次、p50／p95 毫秒、逾時次數、是否停用。
    std::string wait_stats() {
      std::lock_guard lk(m_);
      const CaptureWaitWindow w = wait_.take_window();
      uint64_t starved = 0, samples = 0;
      trim_.take_counts(starved, samples);
      char buf[256];
      snprintf(buf, sizeof(buf), "wait=%llu p50=%.2fms p95=%.2fms timeout=%llu wait_off=%d trim=%.2fms slack=%.2fms starved=%llu/%llu",
        (unsigned long long) w.waited, (double) w.p50_ns / 1e6, (double) w.p95_ns / 1e6, (unsigned long long) w.timeouts, w.disabled ? 1 : 0,
        (double) trim_.delay_ns() / 1e6, (double) trim_.slack_ns() / 1e6, (unsigned long long) starved, (unsigned long long) samples);
      return buf;
    }

    std::string stats() {
      std::lock_guard lk(m_);
      char buf[160];
      snprintf(buf, sizeof(buf), "cap[%s %ux%u sent=%llu acked=%llu dropped=%llu quads=%llu]", link_.valid() ? "on" : "off", width_, height_,
        (unsigned long long) sent_, (unsigned long long) acked_, (unsigned long long) dropped_, (unsigned long long) quads_drawn_);
      return buf;
    }

  private:
    struct Pending {
      uint64_t tick;
      uint32_t slot, epoch;
      uint32_t conn;  ///< §REVIEW-1214 U065#2b：提交時的連線世代
      int64_t t_submit, display_time;
      uint64_t frame_id;
    };

    static int64_t mono() {
      return plat::mono_ns();
    }

    void queue_lock() {
      if (qlock_.lock) qlock_.lock(qlock_.ctx);
    }

    void queue_unlock() {
      if (qlock_.unlock) qlock_.unlock(qlock_.ctx);
    }

    // vkDeviceWaitIdle 要求外部同步這個裝置的所有 queue：DXVK 的裝置要拿它的送出佇列鎖
    void wait_idle() {
      queue_lock();
      vkDeviceWaitIdle(dev_);
      queue_unlock();
    }

    static void note(const char *s) {
      log_line(s);  // 背景執行緒寫；這裡可能是遊戲交幀的執行緒
    }

    static bool is_rgba8(VkFormat f) {
      return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
    }

    static bool is_bgra8(VkFormat f) {
      return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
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

    // 縮放用的 sRGB 暫存圖（來源是 sRGB、環是 UNORM 時才需要）：每眼一張，尺寸與環的每眼區域相同。
    // 建立失敗就當作不需要（直接 blit 進環，畫面可能略暗），不讓縮放模式整個停掉。
    bool ensure_scale_tmp(VkFormat src0, VkFormat src1, VkFormat ring_fmt) {
      if (!dev_ || eye_width_ == 0 || height_ == 0) return false;
      const VkFormat want[2] = {(VkFormat) mp_scale_tmp_format((uint32_t) src0, (uint32_t) ring_fmt),
        (VkFormat) mp_scale_tmp_format((uint32_t) src1, (uint32_t) ring_fmt)};
      for (int e = 0; e < 2; e++) {
        if (scale_tmp_img_[e] && scale_tmp_fmt_[e] == want[e]) continue;
        if (scale_tmp_img_[e]) {
          vkDestroyImage(dev_, scale_tmp_img_[e], nullptr);
          scale_tmp_img_[e] = VK_NULL_HANDLE;
        }
        if (scale_tmp_mem_[e]) {
          vkFreeMemory(dev_, scale_tmp_mem_[e], nullptr);
          scale_tmp_mem_[e] = VK_NULL_HANDLE;
        }
        scale_tmp_fmt_[e] = VK_FORMAT_UNDEFINED;
        if (want[e] == VK_FORMAT_UNDEFINED) continue;
        VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = want[e];
        ici.extent = {eye_width_, height_, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev_, &ici, nullptr, &scale_tmp_img_[e]) != VK_SUCCESS) {
          scale_tmp_img_[e] = VK_NULL_HANDLE;
          note("[VIPLE-XR-CAP] 縮放暫存圖建立失敗，改直接 blit 進擷取環（sRGB 畫面可能略暗）");
          continue;
        }
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev_, scale_tmp_img_[e], &req);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(phys_, &mp);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
          if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = t;
            break;
          }
        }
        VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (type == UINT32_MAX || vkAllocateMemory(dev_, &ai, nullptr, &scale_tmp_mem_[e]) != VK_SUCCESS ||
            vkBindImageMemory(dev_, scale_tmp_img_[e], scale_tmp_mem_[e], 0) != VK_SUCCESS) {
          if (scale_tmp_mem_[e]) vkFreeMemory(dev_, scale_tmp_mem_[e], nullptr);
          vkDestroyImage(dev_, scale_tmp_img_[e], nullptr);
          scale_tmp_mem_[e] = VK_NULL_HANDLE;
          scale_tmp_img_[e] = VK_NULL_HANDLE;
          note("[VIPLE-XR-CAP] 縮放暫存圖配置失敗，改直接 blit 進擷取環（sRGB 畫面可能略暗）");
          continue;
        }
        scale_tmp_fmt_[e] = want[e];
      }
      return true;
    }

    bool create_ring(uint32_t w, uint32_t h, uint32_t eye_w, VkFormat fmt,
                     const char **fail_step, VkResult *fail_res, VkDeviceSize *fail_bytes, int *fail_slot) {
      VkPhysicalDeviceMemoryProperties mp;
      vkGetPhysicalDeviceMemoryProperties(phys_, &mp);
      const VkDeviceSize est_bytes = (VkDeviceSize) w * h * 4;
      auto fail = [&](int slot, const char *step, VkResult res, VkDeviceSize bytes) {
        if (fail_slot) *fail_slot = slot;
        if (fail_step) *fail_step = step;
        if (fail_res) *fail_res = res;
        if (fail_bytes) *fail_bytes = bytes;
        destroy_ring();
        return false;
      };
      for (int i = 0; i < kSlots; i++) {
        VkExternalMemoryImageCreateInfo emi {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = kCaptureMemHandleType;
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
        VkResult r = vkCreateImage(dev_, &ici, nullptr, &ring_[i]);
        if (r != VK_SUCCESS) return fail(i, "vkCreateImage", r, est_bytes);
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev_, ring_[i], &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
          if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = t;
            break;
          }
        }
        if (type == UINT32_MAX) return fail(i, "pick_mem_type", VK_ERROR_FEATURE_NOT_PRESENT, req.size);
        VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = ring_[i];
        VkExportMemoryAllocateInfo exp {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.pNext = &ded;
        exp.handleTypes = kCaptureMemHandleType;
        VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &exp;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        r = vkAllocateMemory(dev_, &ai, nullptr, &ring_mem_[i]);
        if (r != VK_SUCCESS) return fail(i, "vkAllocateMemory", r, req.size);
        r = vkBindImageMemory(dev_, ring_[i], ring_mem_[i], 0);
        if (r != VK_SUCCESS) return fail(i, "vkBindImageMemory", r, req.size);
        ring_size_[i] = req.size;
#if defined(_WIN32)
        // Windows：handle 跟著擷取環活（Pull 模式下 server 收到 InitMsg 才自己複製，送出當下不能關），destroy_ring 才關
        VkMemoryGetWin32HandleInfoKHR gi {VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        gi.memory = ring_mem_[i];
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        HANDLE h = nullptr;
        r = get_mem_win32_(dev_, &gi, &h);
        if (r != VK_SUCCESS || !h) return fail(i, "vkGetMemoryWin32HandleKHR", r != VK_SUCCESS ? r : VK_ERROR_INVALID_EXTERNAL_HANDLE, req.size);
        ring_handle_[i] = h;
#endif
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
      for (int i = 0; i < 2; i++) {
        if (scale_tmp_img_[i]) vkDestroyImage(dev_, scale_tmp_img_[i], nullptr);
        if (scale_tmp_mem_[i]) vkFreeMemory(dev_, scale_tmp_mem_[i], nullptr);
        scale_tmp_img_[i] = VK_NULL_HANDLE;
        scale_tmp_mem_[i] = VK_NULL_HANDLE;
        scale_tmp_fmt_[i] = VK_FORMAT_UNDEFINED;
      }
      for (uint32_t i = 0; i < viple_xr_quads::kPipes; i++) {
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
#if defined(_WIN32)
        viple_vr_ipc::close_handle(ring_handle_[i]);
        ring_handle_[i] = viple_vr_ipc::kInvalidPlatformHandle;
#endif
      }
      width_ = height_ = eye_width_ = 0;
      format_ = VK_FORMAT_UNDEFINED;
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
      for (uint32_t mode = 0; mode < viple_xr_quads::kPipes; mode++) {
        const viple_xr_quads::PipeBlend pb = viple_xr_quads::pipe_blend(mode);
        const VkSpecializationMapEntry sme {0, 0, sizeof(pb.frag_alpha)};
        const VkSpecializationInfo spec {1, &sme, sizeof(pb.frag_alpha), &pb.frag_alpha};
        VkPipelineShaderStageCreateInfo st[2] {};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs_;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs_;
        st[1].pName = "main";
        st[1].pSpecializationInfo = &spec;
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
        ba.blendEnable = pb.enable ? VK_TRUE : VK_FALSE;
        ba.srcColorBlendFactor = (VkBlendFactor) pb.src;
        ba.dstColorBlendFactor = (VkBlendFactor) pb.dst;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = (VkBlendFactor) pb.src_a;
        ba.dstAlphaBlendFactor = (VkBlendFactor) pb.dst_a;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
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
    // §REVIEW-1215 R032：快取鍵包含 image、array_index、format，並用 subresourceRange.firstLayer 取用
    // subImage.imageArrayIndex 指定的那一層（原本固定第一層 0）。
    VkDescriptorSet set_for(VkImage image, VkFormat fmt, uint32_t array_index) {
      auto &bucket = views_[image];
      for (ViewEntry &ve : bucket) {
        if (ve.format == fmt && ve.array_index == array_index) return ve.set;
      }
      if (view_count_ >= 60) {
        if (bucket.empty()) views_.erase(image);
        return VK_NULL_HANDLE;
      }
      VkFormat vf = fmt;
      if (fmt == VK_FORMAT_B8G8R8A8_SRGB) vf = VK_FORMAT_B8G8R8A8_UNORM;
      else if (fmt == VK_FORMAT_R8G8B8A8_SRGB) vf = VK_FORMAT_R8G8B8A8_UNORM;
      ViewEntry ve {};
      ve.format = fmt;
      ve.array_index = array_index;
      VkImageViewCreateInfo vci {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vci.image = image;
      vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vci.format = vf;
      vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, array_index, 1};
      if (vkCreateImageView(dev_, &vci, nullptr, &ve.view) != VK_SUCCESS) {
        if (bucket.empty()) views_.erase(image);
        return VK_NULL_HANDLE;
      }
      VkDescriptorSetAllocateInfo ai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ai.descriptorPool = desc_pool_;
      ai.descriptorSetCount = 1;
      ai.pSetLayouts = &dsl_;
      if (vkAllocateDescriptorSets(dev_, &ai, &ve.set) != VK_SUCCESS) {
        vkDestroyImageView(dev_, ve.view, nullptr);
        if (bucket.empty()) views_.erase(image);
        return VK_NULL_HANDLE;
      }
      VkDescriptorImageInfo ii {sampler_, ve.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet wr {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      wr.dstSet = ve.set;
      wr.descriptorCount = 1;
      wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      wr.pImageInfo = &ii;
      vkUpdateDescriptorSets(dev_, 1, &wr, 0, nullptr);
      bucket.push_back(ve);
      view_count_++;
      return ve.set;
    }

    CaptureLink try_connect() {
      // §VR-IPC：控制通道給的擷取名稱（Linux abstract、Windows pipe）；細節在 CaptureLink::open
      std::string abstract_name;
      {
        std::lock_guard lk(name_m_);
        abstract_name = abstract_name_;
      }
      return CaptureLink::open(abstract_name, &abstract_logged_);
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
      msg.pid = plat::process_id();
      memcpy(msg.device_uuid, uuid_, 16);
#if defined(_WIN32)
      for (int i = 0; i < kSlots; i++) msg.alloc_size[i] = ring_size_[i];
      return link_.send_init(msg, ring_handle_);
#else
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
      const bool ok = link_.send_init(msg, fds);
      for (int fd : fds) close(fd);
      return ok;
#endif
    }

    // 持有 m_ 時呼叫
    void drop_connection_locked(const char *why) {
      link_.close();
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
          if (!link_.valid()) {
            cv_.wait_for(lk, std::chrono::milliseconds(200));
            continue;
          }
#if defined(_WIN32)
          // §REVIEW-1215 R032：Windows 沒有 poll；改在 m_ 的 condition_variable 上等（有新 pending 會被叫醒），
          // 最多 20 ms 再查一次 ack，取代原本每 2 ms 醒來一次 PeekNamedPipe。
          const CaptureLink::Token tok = link_.token();
          cv_.wait_for(lk, std::chrono::milliseconds(20));
          if (link_.valid() && link_.token() == tok) read_acks_locked();
          continue;
#else
          const CaptureLink::Token tok = link_.token();
          lk.unlock();
          const bool readable = CaptureLink::wait_readable(tok, 2);
          lk.lock();
          if (readable && link_.valid() && link_.token() == tok) read_acks_locked();
          continue;
#endif
        }
        const Pending p = pending_.front();
        pending_.pop_front();
        lk.unlock();
        const VkResult r = vkWaitForFences(dev_, 1, &fence_[p.slot], VK_TRUE, 2000000000ull);
        const int64_t t_ready = mono();
        lk.lock();
        if (r == VK_SUCCESS && p.frame_id != 0 && wait_tracking_.load(std::memory_order_relaxed)) {
          wait_.note_fence_done(p.frame_id, 1);
          trim_.note_done(p.frame_id, t_ready);
          cv_.notify_all();  // 叫醒 xrWaitFrame 的等待（§VR-CAP-WAIT）
        }
        // §REVIEW-1213 U065#2：逾時不是失敗。複製排在遊戲的佇列上，DXVK／驅動編 pipeline 時可以超過 2 秒；
        // 這時 command buffer 仍是 pending、fence 還沒 signal，若把 slot 改 FREE，下一個 xrEndFrame 會
        // vkResetCommandBuffer／vkResetFences（規範禁止），並和還在跑的複製寫同一張環影像。
        // 改成放回佇列前端、slot 維持 COPYING，下一圈再等；要停止時直接離開，shutdown 會先 wait_idle 再銷毀。
        const CopyDone act = copy_done_action(r == VK_TIMEOUT ? FenceWait::Timeout : (r == VK_SUCCESS ? FenceWait::Signaled : FenceWait::Error),
          link_.valid(), ring_sent_, p.epoch == epoch_, p.conn == conn_gen_);
        if (act == CopyDone::Retry) {
          pending_.push_front(p);
          if (!timeout_noted_) {
            timeout_noted_ = true;
            note("[VIPLE-XR-CAP] 複製超過 2 秒還沒完成，繼續等（不重用這個 slot）");
          }
          continue;
        }
        if (act == CopyDone::Disable) {
          // 裝置遺失等錯誤：不可 reset 這份 command buffer，slot 維持 COPYING 不再使用（之後的幀照 dropped 計）。
          if (wait_tracking_.load(std::memory_order_relaxed)) {
            wait_.cancel_all_pending();  // §VR-CAP-WAIT：fence 等出錯不可以讓 xrWaitFrame 卡住
            cv_.notify_all();
          }
          char buf[128];
          snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 等複製完成失敗（VkResult=%d），停用 slot %u", (int) r, (unsigned) p.slot);
          note(buf);
          continue;
        }
        if (act == CopyDone::Release) {
          state_[p.slot] = FREE;
          continue;
        }
        FrameMsg fm {p.tick, p.epoch, p.slot, p.t_submit, t_ready, p.display_time};
        if (!link_.send_frame(fm)) {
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
        const LinkRecv n = link_.recv_ack(a);
        if (n == LinkRecv::Data) {
          if (a.epoch == epoch_ && a.slot < (uint32_t) kSlots && state_[a.slot] == SENT) {
            state_[a.slot] = FREE;
            acked_++;
          }
          continue;
        }
        if (n == LinkRecv::Closed) drop_connection_locked("接收端關閉");
        else if (n == LinkRecv::Error) drop_connection_locked("recv 錯誤");
        return;
      }
    }

    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
#if defined(_WIN32)
    PFN_vkGetMemoryWin32HandleKHR get_mem_win32_ = nullptr;
    viple_vr_ipc::PlatformHandle ring_handle_[kSlots] {};  ///< 匯出的 NT handle，跟擷取環同生命週期
#else
    PFN_vkGetMemoryFdKHR get_mem_fd_ = nullptr;
#endif
    QueueLock qlock_ {};
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_[kSlots] {};
    VkFence fence_[kSlots] {};
    VkImage ring_[kSlots] {};
    VkDeviceMemory ring_mem_[kSlots] {};
    uint64_t ring_size_[kSlots] {};
    uint32_t width_ = 0, height_ = 0, eye_width_ = 0;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    ring_policy_t ring_policy_;             ///< §VR-XR-RING：尺寸穩定 30 幀才重建（同 layer 2.0.569）
    bool scaling_ = false;                  ///< 這幾幀是縮放進現有的環
    bool flip_noted_ = false;               ///< §RECT-FLIP：已經記過 log
    uint64_t scale_frames_ = 0, scale_win_ = 0;
    uint32_t scale_enters_ = 0;
    int64_t scale_log_ns_ = 0;
    VkImage scale_tmp_img_[2] {};
    VkDeviceMemory scale_tmp_mem_[2] {};
    VkFormat scale_tmp_fmt_[2] {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    uint8_t uuid_[16] {};
    bool enabled_ = false;
    bool swap_eyes_ = false;  ///< §DUAL-SWAP-EYES：本場次 xrLocateViews 有把左右眼對調（set_swap_eyes）

    struct ViewEntry {
      VkImageView view;
      VkDescriptorSet set;
      VkFormat format;
      uint32_t array_index;
    };
    std::unordered_map<VkImage, std::vector<ViewEntry>> views_;
    size_t view_count_ = 0;
    std::vector<std::pair<const QuadDraw *, VkDescriptorSet>> quad_sets_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE;
    VkRenderPass render_pass_ = VK_NULL_HANDLE;
    VkImageView ring_view_[kSlots] {};
    VkFramebuffer ring_fb_[kSlots] {};
    VkPipeline pipeline_[viple_xr_quads::kPipes] {};
    bool quad_objects_ok_ = false, quad_ok_ = false;
    uint64_t quads_drawn_ = 0, quads_failed_ = 0;

    QueueTrim trim_;  ///< §VR-QUEUE-TRIM：等完再往後挪多少（m_ 保護）
    int64_t trim_period_ns_ = 0;
    CaptureWaitPolicy wait_;  ///< §VR-CAP-WAIT：第 k−2 幀的擷取 fence 等待決策與統計（m_ 保護）
    std::atomic<bool> wait_tracking_ {false};  ///< 關閉時 on_end_frame／worker 不多碰 wait_，行為與原本相同
    std::mutex name_m_;
    std::string abstract_name_;
    bool abstract_logged_ = false;

    std::mutex m_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_ = false;
    bool timeout_noted_ = false;  ///< §REVIEW-1213 U065#2：複製逾時的提示只記一次
    CaptureLink link_ {};
    bool ring_sent_ = false;
    int64_t last_connect_ns_ = 0;
    uint32_t ring_fail_count_ = 0;
    int64_t ring_first_fail_ns_ = 0;
    int64_t ring_next_retry_ns_ = 0;
    uint32_t epoch_ = 0, next_slot_ = 0;
    uint32_t conn_gen_ = 0;  ///< §REVIEW-1214 U065#2b：每次重新連上接收端加一
    SlotState state_[kSlots] {FREE, FREE, FREE};
    std::deque<Pending> pending_;
    uint64_t tick_ = 0, sent_ = 0, acked_ = 0, dropped_ = 0;
  };

}  // namespace viple_xr
