// SPDX-License-Identifier: GPL-3.0-only
// VK_LAYER_VIPLE_dualgpu
// 應用程式只看得到 GPU A。這個 layer 在 GPU B 建對應的裝置與物件，
// 把 command buffer 的錄製寫成兩份；提交時依 OpenXR 的 active_eye
//（runtime 寫在 $XDG_RUNTIME_DIR/viple-vr/eye_state，xrBeginFrame=左、
// 放開左眼 swapchain=右、放開右眼=-1）決定只送 A、只送 B，或兩邊都送。
// 右眼畫在 B 的影子 swapchain 影像上，再複製到 B 自己的擷取環。
//
// 第三輪：未修改的應用程式仍是「左眼提交並 vkWaitForFences，之後才錄右眼」。
// 右眼的影子 CB 在 vkQueueSubmit 時先停著，不送進 GPU B。下一次左眼提交
// 才把停著的右眼與這一幀的左眼接連送出，兩張卡的繪圖因此重疊。
// 應用程式接著等的那個 fence，要等「已經送出去的左眼（A）與右眼（B）」都
// 完成才信號；剛錄好、還沒送出的右眼不在這次等待裡，否則會等自己被送出、
// 形成死結。停著的那一批改由下一幀的等待負責。
//
// GPU B 的裝置用 loader 在 CreateInstance 時給的 pfnLayerCreateDevice，
// 從本 layer 的下一層開始建，而且是在 vkCreateDevice 返回之後才建、建完留著。
// 不使用「loader terminator 開完即關」那條會讓這版驅動 segfault 的路。
//
// 本檔不連結 libvulkan，禁止直接呼叫 vk* 全域符號（那會繞回 loader 再進到自己）。
//
// 第四輪：VIPLE_MIRROR_SPLIT=viewport 時不看 eye_state。同一張 color attachment
// 依每個 draw 的 viewport∩scissor 判斷：左半只在 GPU A 執行，右半只在 GPU B，
// 跨過中線或蓋滿的全畫面兩邊都畫。vkQueueSubmit2 等兩邊畫完，把 B 的右半貼回 A，
// 再信號應用程式的 semaphore／fence。環境變數沒設時，眼別路徑與 vkQueueSubmit 維持原樣。
//
// 第五輪：同一條 command buffer 裡若有 draw／dispatch／copy 取樣「這一幀已經分眼畫過」
// 的 color，先把錄到一半的 A、B 送出並等完，把 B 的右半貼回 A，再重新 begin 接著錄。
// 這樣後處理在 A 上讀到的是完整場景。swapchain 改回 layer 的代理影像，Present 前 blit 到真的。

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <map>
#include <tuple>

#include "../runtime/viple_eye_state.h"
#include "viple_dual_proto.h"
#include "viple_layer_ring_policy.h"
#include "viple_layer_bfail.h"
#include "viple_layer_memtype.h"  // §DUAL-REBAR：小 BAR heap 判斷與系統記憶體備援型別挑選
#include "viple_layer_verify.h"  // §DUAL-VERIFY：核對第二張卡的純邏輯
#include "viple_layer_inter.h"  // §EYE-INTER：中間貼圖屬於哪一眼的純邏輯
#include "viple_layer_inter_cs.h"
#include "viple_layer_inter_spv.h"
#include "viple_layer_stats.h"  // 每幀統計只留最近一段
#include "viple_layer_timing.h"  // §VR-ARRIVAL-JITTER：分段計時累積器與相位集中度
#include "viple_layer_wait_stats.h"  // 每一幀第二張卡錄製佇列的等待統計
#include "viple_layer_thread_wait.h"  // §THREAD-WAIT：每條執行緒各在等什麼（純邏輯）
#include "viple_layer_spirv_ms.h"  // 弱卡降取樣數／密度時要看或改的 SPIR-V
#include "viple_layer_vrs_map.h"  // 異色瞳不對稱：密度附件的格子離眼睛中心多遠
#include "viple_layer_asym_level.h"  // 弱卡那隻眼的自動省工級數（純邏輯）
#include "viple_layer_wcread.h"  // §WC-READ：讀顯示卡記憶體的映射
#include "viple_layer_upload_par.h"  // §UPLOAD-PAR：第二張卡 CPU 上傳的輔助執行緒與範圍切割
#include "viple_layer_rb_gpu.h"  // §DUAL-READBACK：GPU 抄回暫存環、順序與範圍合併（純邏輯）
#include "viple_layer_cmp_out.h"  // §DUAL-READBACK 工作 2：鎖外比對的 4 KB 塊清單（純邏輯）
#include "viple_layer_quad_spv.h"  // §DUAL-QUAD
#include "../common/viple_xr_quads.h"
#include "../common/viple_swap_eyes.h"  // §DUAL-SWAP-EYES：對調的純邏輯（和 runtime 共用）
#include "../common/viple_vr_capture_status.h"  // §VR-CAP-WAIT：一卡一眼完成狀態（和 runtime 共用）
#include "../common/viple_vr_ipc.h"
#include "../runtime/viple_xr_capture_wait.h"  // §VR-CAP-WAIT：capture_wait_adjusted_submit_ns
#include "../runtime/viple_xr_proto.h"

// §VR-DUALGPU-WIN：作業系統相關的部分（/proc、mmap、AF_UNIX、SCM_RIGHTS、futex、訊號、dladdr）都在 namespace vos
#if defined(_WIN32)
  #include "viple_layer_os_win32.h"
#else
  #include "viple_layer_os_posix.h"
#endif

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_VIPLE_dualgpuGetInstanceProcAddr(VkInstance inst, const char *name);

namespace {

  constexpr const char *kLayerName = "VK_LAYER_VIPLE_dualgpu";

  using viple_dual_stats::keep_recent;

  uint64_t now_ns() { return vos::mono_ns(); }

  // §THREAD-WAIT：全行程共用一張等待表，跟 VIPLE_MIRROR_RPTIME 同一個開關（rptime_cfg 開才量，
  // tw_table() 第一次建表時就把結果存進表裡，之後熱路徑只讀一個布林）。
  // rptime_cfg() 定義在稍後的 viple_layer_rptime.inc，這裡先宣告；tw_table() 第一次被叫到
  // 可能會讀設定（連 server 握手），所以各進入點都要在拿 g.mu 之前先建 ScopedWait，
  // DevMu::lock_outer() 也在真正拿外層鎖之前才呼叫 tw_table()，不讓建表卡在鎖裡面。
  bool rptime_cfg();
  inline viple_dual_thread_wait::Table &tw_table() {
    static viple_dual_thread_wait::Table t(&vos::mono_ns, &vos::tid_now, rptime_cfg());
    return t;
  }
  using TwKind = viple_dual_thread_wait::Kind;
  using TwWait = viple_dual_thread_wait::ScopedWait;
  using TwQuery = viple_dual_thread_wait::ScopedQuery;

#include "viple_layer_mu.inc"
#include "viple_layer_map.inc"
#include "viple_layer_log.inc"

  void logfmt(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logf(buf);
  }

  // 只印前幾次的說明行。以前用 g.split_mid 當次數，但沒有在一幀中間切過的遊戲它一直是 0，於是每次都印：
  // 桌球 13 分鐘印了 9.6 萬行，而且是在遊戲錄繪圖命令的執行緒上。每個呼叫點自己放一個 static 計數
  bool log_first(std::atomic<uint32_t> &printed, uint32_t limit) {
    return printed.load(std::memory_order_relaxed) < limit && printed.fetch_add(1, std::memory_order_relaxed) < limit;
  }

#include "viple_layer_cfg.inc"

  // ---- B8e：卡住時看誰停在哪個 Vulkan 呼叫 ----
  // VIPLE_MIRROR_TRACE=1 時，每個 hook 進入／離開各印一行（有上限），並開一條看門狗緒：
  // 某個 hook 超過 20 秒沒離開，就印出 hook 編號、階段號，以及行程內每條緒的 state／wchan。
  std::atomic<int> g_b8e_hook {0};
  std::atomic<long> g_b8e_tid {0};
  std::atomic<uint64_t> g_b8e_stamp {0};
  std::atomic<int> g_b8e_lines {0};
  std::atomic<int> g_b8e_watch {0};
  int g_b8e_phase = 0;

  bool b8e_on() {
    static int on = -1;
    if (on < 0) {
      const char *e = vcfg("VIPLE_MIRROR_TRACE");
      on = (e && e[0] == '1') ? 1 : 0;
    }
    return on != 0;
  }

  long b8e_tid_now() { return vos::tid_now(); }

  void b8e_thread_dump(const char *why) {
    vos::each_thread([&](const char *tid, const char *comm, char st, const char *wch) { logfmt("%s 緒 %s comm=%s state=%c wchan=%s", why, tid, comm, st, wch); });
  }

  std::atomic<int> g_b8e_bt_ok {0};
  std::atomic<int> g_b8e_bt_n {0};

  // 背蹤訊號（vos::bt_arm）：訊號處理程式跑在被中斷的那條緒上，拿到的是那一條緒的堆疊。Windows 沒有這個機制
  void b8e_arm_bt() {
    const int r = vos::bt_arm();
    if (r < 0) logfmt("SIGRT %d 已被佔用，不送背蹤", vos::bt_sig());
    if (r > 0) g_b8e_bt_ok.store(1);
  }

  void b8e_backtraces() {
    if (g_b8e_bt_ok.load() == 0) return;
    if (g_b8e_bt_n.fetch_add(1) >= 2) return;
    if (vos::bt_signal_others(b8e_tid_now())) logf("已對每條緒送背蹤訊號");
  }

  void b8e_watchdog() {
    uint64_t last = 0;
    int rounds = 0;
    for (;;) {
      struct timespec ts {2, 0};
      nanosleep(&ts, nullptr);
      if (rounds == 0) { rounds = 1; b8e_arm_bt(); }
      int h = g_b8e_hook.load();
      if (!h) continue;
      uint64_t st = g_b8e_stamp.load();
      uint64_t now = now_ns();
      if (now < st || now - st < 20000000000ull) continue;
      if (last && now - last < 20000000000ull) continue;
      last = now;
      logfmt("卡住 hook=%d phase=%d tid=%ld 已 %llu ms 沒離開", h, (int) g_b8e_phase, (long) g_b8e_tid.load(),
             (unsigned long long) ((now - st) / 1000000));
      b8e_thread_dump("卡住");
      b8e_backtraces();
    }
  }

  void b8e_enter(int id, const char *name) {
    g_b8e_hook.store(id);
    g_b8e_tid.store(b8e_tid_now());
    g_b8e_stamp.store(now_ns());
    if (b8e_on() && g_b8e_lines.load() < 40000) {
      g_b8e_lines.fetch_add(1);
      logfmt("TRACE 進 %d %s tid=%ld", id, name, b8e_tid_now());
    }
    if (g_b8e_watch.load() == 0) {
      g_b8e_watch.store(1);
      std::thread(b8e_watchdog).detach();
    }
  }

  void b8e_leave(int id, const char *name) {
    if (g_b8e_hook.load() == id) {
      g_b8e_hook.store(0);
      g_b8e_stamp.store(now_ns());
    }
    if (b8e_on() && g_b8e_lines.load() < 40000) {
      g_b8e_lines.fetch_add(1);
      logfmt("TRACE 出 %d %s tid=%ld", id, name, b8e_tid_now());
    }
  }

  // §DUAL-WD（2026-12-14）：除了 VIPLE_MIRROR_TRACE 的追蹤，每個標了 B8eTrace 的進入點一律在這條執行緒的看門狗格子
  // 記「在哪個進入點、從什麼時候開始」（巢狀只記最外層；一次 QueryPerformanceCounter＋幾個 relaxed 寫入）。
  struct B8eTrace {
    int id;
    const char *name;
    WdSlot *s;
    B8eTrace(int i, const char *n) : id(i), name(n), s(wd_me()) {
      if (s->depth++ == 0) {
        s->name.store(n, std::memory_order_relaxed);
        s->t0.store(now_ns(), std::memory_order_relaxed);
        s->seq.store(s->seq.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        s->id.store(i, std::memory_order_release);
      }
      if (b8e_on()) b8e_enter(id, name);
    }
    ~B8eTrace() {
      if (--s->depth == 0) s->id.store(0, std::memory_order_release);
      if (b8e_on()) b8e_leave(id, name);
    }
  };

  template <class T>
  uint64_t K(T h) {
    if constexpr (std::is_pointer_v<T>) return (uint64_t) (uintptr_t) h;
    else return (uint64_t) h;
  }

  template <class T>
  T as_h(uint64_t v) {
    if constexpr (std::is_pointer_v<T>) return reinterpret_cast<T>((uintptr_t) v);
    else return (T) v;
  }

  template <class T>
  T *find_layer_link(const void *pnext) {
    auto *n = (const VkBaseInStructure *) pnext;
    while (n) {
      if (n->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || n->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
        auto *t = (T *) n;
        if (t->function == VK_LAYER_LINK_INFO) return t;
      }
      n = n->pNext;
    }
    return nullptr;
  }

  bool name_is(const char *a, const char *b) { return std::strcmp(a, b) == 0; }

  struct Disp {
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkDestroyDevice destroy_device = nullptr;
    PFN_vkDeviceWaitIdle device_wait = nullptr;
    PFN_vkGetDeviceQueue get_queue = nullptr;
    PFN_vkGetDeviceQueue2 get_queue2 = nullptr;
    PFN_vkQueueSubmit queue_submit = nullptr;
    PFN_vkQueueWaitIdle queue_wait = nullptr;
    PFN_vkCreateBuffer create_buffer = nullptr;
    PFN_vkDestroyBuffer destroy_buffer = nullptr;
    PFN_vkCreateImage create_image = nullptr;
    PFN_vkDestroyImage destroy_image = nullptr;
    PFN_vkCreateImageView create_view = nullptr;
    PFN_vkDestroyImageView destroy_view = nullptr;
    PFN_vkCreateSampler create_sampler = nullptr;
    PFN_vkDestroySampler destroy_sampler = nullptr;
    PFN_vkCreateShaderModule create_shader = nullptr;
    PFN_vkDestroyShaderModule destroy_shader = nullptr;
    PFN_vkCreateDescriptorSetLayout create_dsl = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroy_dsl = nullptr;
    PFN_vkCreateDescriptorPool create_dpool = nullptr;
    PFN_vkDestroyDescriptorPool destroy_dpool = nullptr;
    PFN_vkAllocateDescriptorSets alloc_sets = nullptr;
    PFN_vkFreeDescriptorSets free_sets = nullptr;
    PFN_vkUpdateDescriptorSets update_sets = nullptr;
    PFN_vkCreatePipelineLayout create_playout = nullptr;
    PFN_vkDestroyPipelineLayout destroy_playout = nullptr;
    PFN_vkCreateRenderPass create_rp = nullptr;
    PFN_vkDestroyRenderPass destroy_rp = nullptr;
    PFN_vkCreateFramebuffer create_fb = nullptr;
    PFN_vkDestroyFramebuffer destroy_fb = nullptr;
    PFN_vkCreateGraphicsPipelines create_gp = nullptr;
    PFN_vkCreateComputePipelines create_cp = nullptr;
    PFN_vkDestroyPipeline destroy_pipe = nullptr;
    PFN_vkCreateCommandPool create_cpool = nullptr;
    PFN_vkDestroyCommandPool destroy_cpool = nullptr;
    PFN_vkAllocateCommandBuffers alloc_cb = nullptr;
    PFN_vkFreeCommandBuffers free_cb = nullptr;
    PFN_vkCreateFence create_fence = nullptr;
    PFN_vkDestroyFence destroy_fence = nullptr;
    PFN_vkResetFences reset_fences = nullptr;
    PFN_vkWaitForFences wait_fences = nullptr;
    PFN_vkGetFenceStatus fence_status = nullptr;
    PFN_vkCreateQueryPool create_qp = nullptr;
    PFN_vkDestroyQueryPool destroy_qp = nullptr;
    PFN_vkGetQueryPoolResults get_query = nullptr;
    PFN_vkAllocateMemory alloc_mem = nullptr;
    PFN_vkFreeMemory free_mem = nullptr;
    PFN_vkMapMemory map_mem = nullptr;
    PFN_vkUnmapMemory unmap_mem = nullptr;
    PFN_vkFlushMappedMemoryRanges flush_mem = nullptr;
    PFN_vkInvalidateMappedMemoryRanges inval_mem = nullptr;
    PFN_vkBindBufferMemory bind_buf = nullptr;
    PFN_vkBindImageMemory bind_img = nullptr;
    PFN_vkGetBufferMemoryRequirements buf_req = nullptr;
    PFN_vkGetImageMemoryRequirements img_req = nullptr;
    PFN_vkBeginCommandBuffer begin_cb = nullptr;
    PFN_vkEndCommandBuffer end_cb = nullptr;
    PFN_vkResetCommandBuffer reset_cb = nullptr;
    PFN_vkCmdPipelineBarrier cmd_barrier = nullptr;
    PFN_vkCmdCopyBuffer cmd_copy_buf = nullptr;
    PFN_vkCmdCopyImage cmd_copy_img = nullptr;
    PFN_vkCmdBlitImage cmd_blit = nullptr;
    PFN_vkCmdCopyBufferToImage cmd_b2i = nullptr;
    PFN_vkCmdCopyImageToBuffer cmd_i2b = nullptr;
    PFN_vkCmdBeginRenderPass cmd_begin_rp = nullptr;
    PFN_vkCmdEndRenderPass cmd_end_rp = nullptr;
    PFN_vkCmdBindPipeline cmd_bind_pipe = nullptr;
    PFN_vkCmdBindDescriptorSets cmd_bind_sets = nullptr;
    PFN_vkCmdPushConstants cmd_push = nullptr;
    PFN_vkCmdSetViewport cmd_vp = nullptr;
    PFN_vkCmdSetScissor cmd_scissor = nullptr;
    PFN_vkCmdDraw cmd_draw = nullptr;
    PFN_vkCmdDrawIndexed cmd_draw_idx = nullptr;
    PFN_vkCmdDispatch cmd_dispatch = nullptr;
    PFN_vkCmdBindVertexBuffers cmd_bind_vb = nullptr;
    PFN_vkCmdBindIndexBuffer cmd_bind_ib = nullptr;
    PFN_vkCmdResetQueryPool cmd_reset_q = nullptr;
    PFN_vkCmdWriteTimestamp cmd_ts = nullptr;
    PFN_vkGetMemoryFdKHR get_fd = nullptr;
    PFN_vkQueuePresentKHR present = nullptr;
    PFN_vkCreateSwapchainKHR create_swap = nullptr;
    PFN_vkDestroySwapchainKHR destroy_swap = nullptr;
    PFN_vkGetSwapchainImagesKHR get_swap_imgs = nullptr;
    PFN_vkReleaseSwapchainImagesEXT release_swap = nullptr;
    PFN_vkAcquireNextImageKHR acquire_next = nullptr;
    PFN_vkAcquireNextImage2KHR acquire_next2 = nullptr;
    PFN_vkWaitForPresentKHR wait_present = nullptr;
    VkResult (VKAPI_PTR *wait_present2)(VkDevice, VkSwapchainKHR, const void *) = nullptr;  // vkWaitForPresent2KHR（不靠新標頭）
    PFN_vkCreateSemaphore create_sem = nullptr;
    PFN_vkDestroySemaphore destroy_sem = nullptr;
    PFN_vkQueueSubmit2 queue_submit2 = nullptr;
    PFN_vkCmdPipelineBarrier2 cmd_barrier2 = nullptr;
    PFN_vkCmdBeginRendering cmd_begin_rendering = nullptr;
    PFN_vkCmdEndRendering cmd_end_rendering = nullptr;
    PFN_vkCmdCopyBuffer2 cmd_copy_buf2 = nullptr;
    PFN_vkCmdCopyImage2 cmd_copy_img2 = nullptr;
    PFN_vkCmdCopyBufferToImage2 cmd_b2i2 = nullptr;
    PFN_vkCmdCopyImageToBuffer2 cmd_i2b2 = nullptr;
    PFN_vkCmdBlitImage2 cmd_blit2 = nullptr;
    PFN_vkCmdSetViewportWithCount cmd_vp_count = nullptr;
    PFN_vkCmdSetScissorWithCount cmd_sc_count = nullptr;
    PFN_vkCmdBindDescriptorSets2 cmd_bind_sets2 = nullptr;
    PFN_vkCmdUpdateBuffer cmd_update_buf = nullptr;
    PFN_vkCmdFillBuffer cmd_fill = nullptr;
    PFN_vkCmdClearColorImage cmd_clear_color = nullptr;
    PFN_vkCmdClearAttachments cmd_clear_att = nullptr;
    PFN_vkCmdSetCullMode cmd_cull = nullptr;
    PFN_vkCmdSetFrontFace cmd_front = nullptr;
    PFN_vkCmdSetPrimitiveTopology cmd_topo = nullptr;
    PFN_vkCmdSetDepthTestEnable cmd_depth_test = nullptr;
    PFN_vkCmdSetDepthWriteEnable cmd_depth_write = nullptr;
    PFN_vkCmdSetDepthCompareOp cmd_depth_cmp = nullptr;
    PFN_vkCmdSetRasterizerDiscardEnable cmd_rast_discard = nullptr;
    PFN_vkCmdSetPrimitiveRestartEnable cmd_restart = nullptr;
    PFN_vkCmdSetDepthBiasEnable cmd_dbias_en = nullptr;
    PFN_vkCmdSetStencilTestEnable cmd_stencil_test = nullptr;
    PFN_vkCmdSetStencilOp cmd_stencil_op = nullptr;
    PFN_vkCmdSetBlendConstants cmd_blend_const = nullptr;
    PFN_vkCmdSetDepthBias cmd_depth_bias = nullptr;
    PFN_vkCmdSetColorBlendEnableEXT cmd_blend_en = nullptr;
    PFN_vkCmdSetColorBlendEquationEXT cmd_blend_eq = nullptr;
    PFN_vkCmdSetColorWriteMaskEXT cmd_write_mask = nullptr;
  };

  struct ImgRect {
    uint32_t mip, layer;
    int32_t x0, y0, x1, y1;
    uint8_t own;
  };
  struct ImgSub {  // 影像的一個子範圍（3D 影像的「片」是深度）
    uint64_t img;
    uint32_t mip, nm, base, n;
  };
  struct SetImg {  // descriptor set 裡值得記的影像：取樣的 color attachment（認並排 RT）、compute 會寫的 storage image
    uint32_t key;
    bool storage;
    ImgSub sub;
    bool dep = false;  // 深度格式的 attachment（set_each_img 不回報；給 §EP-SKIP 的讀取偵測，viple_layer_ep.inc）
  };
  struct Img {
    VkImage b = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, depth = 1;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;      // 錄製當下
    VkImageLayout sub_layout = VK_IMAGE_LAYOUT_UNDEFINED;  // 已送出的工作做完之後（擷取用；DXVK 送 present 時另一條執行緒可能已在錄下一幀）
    bool dirty = false;       // 左右半各在一張卡，A 上還沒有完整右半
    bool a_complete = false;  // 右半已貼回 A；再取樣時只在 A 做，不要用 B 的半張蓋掉
    bool proxy = false;
    VkDeviceMemory mem_a = VK_NULL_HANDLE;
    VkDeviceMemory mem_b = VK_NULL_HANDLE;
    uint32_t mips = 1, layers = 1;
    bool own_known = false;       // false：眼睛 RT 用預設的左右分界，其他影像兩邊都有
    std::vector<ImgRect> rects;   // 只有一張卡的內容是對的區塊（見 viple_layer_img.inc）
    uint32_t rect_lim = 256;      // 超過就合併一次
    uint8_t mp_tag = 0;           // 多 pass 立體：0 未知、1 左眼的貼圖、2 右眼的貼圖、3 兩眼共用、4 兩眼並排在同一張（見 viple_layer_mp.inc）
    uint8_t mp_lmask = 0;         // 這張貼圖被複製到 XR swapchain 的哪幾層（bit0＝第 0 層、bit1＝第 1 層）
    uint8_t mp_emask = 0;         // 每眼一個 XR swapchain（§VR-DUALGPU-WIN）：這張貼圖被複製進哪幾眼的 swapchain（bit0 左、bit1 右）
    uint8_t samples = 1;
    uint8_t mp_e1 = 0, mp_e2 = 0, mp_pend = 0;  // 多 pass 立體：這張（MSAA）貼圖最近兩次被 resolve 到哪一眼、這一次用它時猜的眼別
    uint16_t mp_conf = 0;                      // 連續猜對幾次
    uint8_t mvs_eye = 0;                       // 一次畫兩眼：0 未知、1 眼睛陣列（第 0 層左眼、第 1 層右眼，每張卡只有自己那一層是對的）、2 不可分（見 viple_layer_mvx.inc）
    uint8_t mvs_emask = 0;                     // 每眼一個 XR swapchain：這張 2 層陣列的第 k 層已複製進第 k 眼的 swapchain（bit0 第 0 層→左、bit1 第 1 層→右）
    uint8_t mvs_rlayer = 0;                    // 單層的中間貼圖：最近一次是從 mvs_rsrc 的第幾層 resolve 來的
    uint64_t mvs_rsrc = 0;                     // 單層的中間貼圖：最近一次 resolve 的 2 層來源（0＝不是；OpenComposite 收到 MSAA 陣列時先 resolve 再複製）
    uint64_t mvs_dpend_f = 0;                         // 第一次記待定的幀（待定太久保守標壞）
    uint8_t mvs_dpend = 0;                            // 被附件還沒認定的 pass 取樣：待定（不標壞），眼睛陣列集合穩定後再判斷
    uint8_t mvs_dep = 0, mvs_dbad = 0, mvs_dseen = 0;  // 2 層深度陣列只被分眼的繪圖取樣：1＝由取樣規則記成眼睛陣列；mvs_dbad＝看過非分眼的用途；mvs_dseen＝被分眼繪圖取樣過的不同幀數（見 viple_layer_mvx.inc）
    uint64_t mvs_dlast = 0;                           // 最近一次算進 mvs_dseen 的幀＋1
    uint64_t mvs_fwd_src = 0;                         // 由深度取樣正向規則記成眼睛陣列時，來源深度影像的 key（被撤回時連帶撤回深度）
    uint8_t vs = 0;                            // 第二張卡的顯存節省（viple_layer_vsave.inc）：0 一般、1 B 上延後（還沒配置，b 先是空的）、2 延後之後已配置
    bool vs_spec = false, vs_need = false;     // 當成旁觀鏡頭（只在第一張卡畫）；B 後來要用到它（改回兩張卡都畫）
    bool b_old = false;                        // B 上的內容是空的或舊的：最近一次寫入只在第一張卡做（只記單層影像；viple_layer_xfb.inc）
    uint32_t vs_kb = 0;                        // 延後的那塊在 B 上的大小（KB，統計用）
    uint32_t ep_w = 0;                         // §EP-SKIP：B 上目前的內容是哪一個候選繪圖層寫的（EpFr id；0＝不追蹤，見 viple_layer_ep.inc）
    bool eye_scratch = false;                  // §SBS-CS-SPLIT：左右串寫在同一區的暫存圖（本卡自用、不同步）
    uint64_t cs_writer_pipe = 0;               // §SBS-CS-SPLIT：最近寫入這張暫存圖的 compute pipeline
    bool ext = false;                          // §DUAL-SHARED：綁的是從別的裝置匯入的記憶體，內容由 viple_layer_shared.inc 從 A 補給 B
    bool shr_data = false, shr_lay = false;    // §DUAL-SHARED：B 那一份有真的內容；至少轉過 layout（可能只清成透明黑）
    bool shr_own = false;                      // §DUAL-SHARED：這個裝置自己寫過它，B 有照做（可能只是一部分）
    uint64_t shr_wf = 0, shr_wns = 0, shr_f = 0, shr_ns = 0, shr_rf = 0;  // §DUAL-SHARED：自己最近整張寫它的幀＋1 與時間、最近一次補的幀＋1 與時間、最近一次讀的幀＋1
  };
  struct View {
    VkImageView b = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkImageUsageFlags usage = 0;  // 影像的 usage（認出 color attachment 用，免得再查一次表）
    uint32_t mip = 0, nm = 1, base = 0, n = 1;
    bool ext = false;  // Img::ext
    ImgSub ref() const { return {K(image), mip, nm, base, n}; }
  };
  struct RpRec;
  struct Fb {
    VkFramebuffer b = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, layers = 1;
    std::vector<uint64_t> imgs;
    std::vector<uint64_t> views;  // 應用程式給的 view，照附件順序（只有 State::nvk_log 的裝置才填）
    VkFramebufferCreateFlags flags = 0;
  };
  struct VsView {  // B 上延後建立的 view（影像還沒配置記憶體）
    uint64_t key = 0;
    VkImageViewCreateInfo ci {};
    VkImageViewUsageCreateInfo usage {};
    bool has_usage = false;
  };
  struct VsLazy {  // B 上延後配置的影像：B 的影像已建、記憶體與 view 等第一次要用才配（viple_layer_vsave.inc）
    VkImage b = VK_NULL_HANDLE;
    uint64_t mem = 0;  // 應用程式綁的那塊記憶體（A）
    VkDeviceSize off = 0, size = 0;
    uint32_t type = 0;  // B 的記憶體型別
    bool bound = false;
    std::vector<VsView> views;
    uint8_t clr = 0;  // 還沒配置時應用程式對整張影像做過的 clear（最後一次）：0 沒有、1 color、2 depth／stencil；配置時補做
    VkClearColorValue cc {};
    VkClearDepthStencilValue cds {};
  };
  struct Mem {
    VkDeviceMemory b = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void *ptr_a = nullptr;
    void *ptr_b = nullptr;
    void *shadow = nullptr;  // OUT=local：給應用程式的 CPU 影子（第 1b 階段：Map 時從 A 初始化、只送 CPU 改過的範圍、GPU 寫入讀回影子）
    void *last = nullptr;    // 第 1b 階段：上次送進 A／B 的內容（比對 CPU 改過的範圍）
    uint64_t key = 0;        // 應用程式的 VkDeviceMemory
    VkDeviceSize size_a = 0; // 應用程式配置的大小（B 那塊可能比較大）
    bool cached = false;
    bool wp = false;         // 影子有髒頁追蹤（見 viple_layer_dirty.inc）
    VkDeviceSize map_off = 0, map_size = 0;
    bool host = false, coherent = false, mapped = false;
    bool ext = false;        // §DUAL-SHARED：從別的裝置匯入的
    int pin = 0;             // 有執行緒正在抄這塊、途中會放掉鎖：不可以釋放
    uint32_t type_b = UINT32_MAX;  // B 那塊的記憶體型別（綁定前核對用，viple_layer_nvk.inc）
    bool b_small_bar = false;      // §DUAL-REBAR：這塊計入 B 的小 BAR heap 用量（釋放時要減回去）
    bool local_a = false, local_b = false;  // §UPLOAD-STAT：A／B 目標記憶體是不是 device-local
    bool dedicated = false;        // §DUAL-READBACK：dedicated allocation，不能建立別名 buffer 綁上去
    uint32_t type_a = UINT32_MAX;  // §DUAL-READBACK：A 的 memoryTypeIndex（建立別名 buffer 前核對 memoryTypeBits）
    VkBuffer alias_a = VK_NULL_HANDLE, alias_b = VK_NULL_HANDLE;  // §DUAL-READBACK：找不到應用程式 buffer 時整塊記憶體的別名來源
  };
  // DXVK 一幀會對同一條 CB begin 好幾次；3 槽在影子沒被送出時會用完。
  constexpr int kShadowRing = 8;

  struct QActive {
    VkQueryPool qp;
    uint32_t q;
    VkQueryControlFlags fl;
    int slot;  // 第二張卡上目前這一段用的格子；-1＝沒在算
  };
  struct QOp {
    uint8_t kind;  // 0 重設、1 第二張卡的一段結果、2 結果拷進 buffer
    uint64_t pool;
    uint32_t first, n;
    int slot;
    uint64_t mem;
    VkDeviceSize off, stride;
    VkQueryResultFlags fl;
  };
  struct BindRec {  // 還沒送進某張卡的狀態：descriptor set 綁定、pipeline 綁定、push constant
    uint8_t kind;  // 0 set、1 pipeline、2 push constant
    bool v2;
    uint8_t need;  // 1＝第一張卡還沒送、2＝第二張卡還沒送
    uint32_t vs_seq;  // 綁的時候是這條 command buffer 的第幾層繪圖（viple_layer_vsave.inc：分辨「這一層自己綁的」和前面留下來的）
    VkPipelineBindPoint bp;
    VkShaderStageFlags stages;
    VkPipelineLayout layout;
    uint32_t first, n, nd;  // push constant：offset、size
    union {
      struct {
        VkDescriptorSet sets[8];
        uint32_t dyn[16];
      };
      VkPipeline pipe;
      uint8_t data[128];
    };
  };
  struct Cb {
    BindRec binds[16];         // 還沒送的狀態；bord＝先後順序
    uint8_t bord[16] {};
    uint8_t nbind = 0;
    uint8_t bneed = 0;
    int8_t side_c = -1;  // 這次 viewport／scissor 落在哪一邊（-1＝還沒算）
    int8_t mp_side = 2;  // 多 pass 立體：這一層繪圖送哪張卡（0 第一張、1 第二張、2 兩張）
    bool mp_eye_side = false;  // 這一層的單卡 mp_side 是因逐眼分類決定的（非旁觀鏡頭、前置跳過等非眼別原因）
    uint32_t vs_seq = 0;  // 第幾層繪圖（每次 BeginRendering 加一；viple_layer_vsave.inc）
    uint32_t vs_taint = 0;  // §DUAL-TAINT：這條 command buffer 讓 B 用到沒有內容的影像（原因位元，見 viple_layer_vsave.inc）
    int8_t mp_tag = 0;   // 這一層繪圖屬於哪一眼（1 左、2 右、0 都不是或還不能確定）；只記錄模式也會算
    uint32_t ep_cur = 0;  // §EP-SKIP：目前這一層是哪個候選繪圖層（EpFr id；0＝不是候選或在繪圖層外；0xffffffff＝B 不畫這一層）
    bool ep_skip = false; // §EP-SKIP：這一層是另一眼的前置繪圖層、B 跳過
    std::vector<uint64_t> ep_h;  // §EP-SKIP：這條 command buffer 裡 B 畫過的繪圖層的 attachment 雜湊（算「第幾次出現」）
    viple_dual_inter::Ctx ei;  // §EYE-INTER：目前這一層（viple_layer_inter.inc）
    uint8_t ei_dirty = 0;      // §EYE-INTER：下一筆 draw 要進 ei_draw。bit0 綁的 set 或 pipeline 有變動、bit1 附件的舊內容還沒算讀到
    bool ei_qon = false;       // §EYE-INTER：probe 的覆蓋率 query 進行中
    int16_t ei_q = -1;         // §EYE-INTER：這一層拿到的 query 格（-1＝沒有）
    uint8_t ei_dbounds = 0;    // §EYE-INTER：vkCmdSetDepthBoundsTestEnable（0 沒設過、1 關、2 開）
    uint64_t ei_want = 0;      // §EYE-INTER：蓋滿的話應該通過幾個樣本（0＝附件尺寸不一樣或沒有滿版，不能量）
    uint32_t ei_w = 0, ei_h = 0;  // §EYE-INTER：那些附件的尺寸
    uint8_t ei_outs = 0;       // §EYE-INTER：這一層有哪幾張顏色附件
    bool ei_con = false;       // §EYE-INTER 切斷：ei_cut 的 query 進行中
    viple_dual_inter::CutSlots::Ref ei_cut;  // §EYE-INTER 切斷：這一層拿到的 query 格
    std::vector<viple_dual_inter::CutSlots::Ref> ei_cuts;  // §EYE-INTER 切斷：這條 command buffer 量了哪幾格
    uint64_t ei_fr = 0;        // §EYE-INTER 切斷：這條 command buffer 錄完了第幾幀（0＝不是一幀的結尾）
    std::shared_ptr<RpRec> rp_rec[2];  // VIPLE_MIRROR_RPTIME：A／B 逐 pass 計時錄製紀錄
    std::vector<uint64_t> rp_hashes;   // VIPLE_MIRROR_RPTIME：本 CB 出現過的 pass 鍵雜湊（算第幾次出現）
    uint8_t mp_sc_mask = 0;  // 這條 command buffer 把畫面複製進 XR swapchain 的哪幾層
    uint32_t mp_draws = 0;
    uint32_t mvs_pf = 0;  // 偵查：目前綁的 graphics pipeline 的旗標（viple_layer_mvs.inc）
    uint32_t draw_inst = 0;  // §SBS-ISR：這一筆直接繪製的 instance 數（間接繪製＝0，看不到）
    uint32_t draw_vtx = 0;   // §EYE-INTER：同一筆的頂點或索引數（draw_inst＝0 時沒有意義；只給診斷用）
    uint64_t nvk_rp = 0, nvk_fb = 0;  // 原生 Vulkan 引擎（viple_layer_nvk.inc）：目前的傳統 render pass 與 framebuffer；0＝不在裡面
    uint8_t nvk_rp_sc = 0, nvk_sc = 0;  // 目前這一層／整條 command buffer 畫到 XR swapchain 的哪幾層
    bool nvk_sec = false;      // 次級：錄製開始時用繼承的 render pass／framebuffer 判斷過眼別
    uint8_t nvk_one = 0;       // 次級裡有只畫一眼的 draw：bit0／bit1 第一／第二張卡用了單眼版 pipeline、bit2 整筆只送一張卡
    uint32_t nvk_nexec = 0;    // 這次錄製的內容被執行過幾次
    // §DUAL-VERIFY（viple_layer_verify.inc）
    bool pv_a = false;    // 開始錄的時候正在核對：整條的右眼第一張卡也畫（等於單條的 VERIFY=A；第二張卡照常）
    bool pv_old = false;  // 裡面有右眼只給第二張卡的工作（切換前錄的次級 command buffer、compute）：這一幀不能比
    uint32_t pv_n = 0;    // 開發用注入：右眼的第幾筆 draw
    // 一次畫兩眼的分眼（viple_layer_mvx.inc）
    bool mvs_split = false;   // 這一層繪圖是「兩眼一起畫進眼睛陣列」：每張卡只留自己那一眼
    bool mvs_tgt = false;     // 這一層繪圖的目標是眼睛陣列（整張或單層）：它取樣的 2 層陣列也算眼睛陣列
    bool mvs_shape = false;   // 這一層繪圖長得像可分眼的立體繪圖（instancing 或 multiview、附件整張 2 層），不論這一刻第二張卡能不能畫
    bool mvs_undec = false;   // 這一層繪圖有 2 層 color 附件還沒認定是不是眼睛陣列（深度取樣先記待定）
    bool mvs_all_full = false;  // 這一層繪圖的所有附件 view 都覆蓋整張 2 層影像
    uint64_t mvs_ak[2] {};    // 這一層繪圖前兩個 2 層附件的 key（log 與深度正向傳遞用）
    uint8_t mvs_vma = 0, mvs_vmb = 0;  // multiview：這一層繪圖在第一張／第二張卡用的 viewMask（0＝照原樣）
    uint8_t mvs_pk = 0;       // 目前綁的 pipeline 的單眼版種類：0 沒有、1 instancing（改寫過的 vertex shader）、2 multiview（單眼 viewMask）
    uint8_t mvs_want = 0, mvs_bound = 0;  // bit0 第一張卡、bit1 第二張卡：要用／已經綁了單眼版
    VkPipeline mvs_pa = VK_NULL_HANDLE, mvs_pb = VK_NULL_HANDLE;  // 單眼版（第一張卡留左眼、第二張卡留右眼）
    uint64_t mp_sc = 0;
    uint64_t mp_sc_e[2] {};  // 每眼一個 XR swapchain（§VR-DUALGPU-WIN）：這條 command buffer 複製進的左／右眼 swapchain 影像
    bool rp_proxy = false;
    struct S1RtStat *rp_stat = nullptr;  // 這一層繪圖的統計；第一次 draw 才查
    VkCommandBuffer app = VK_NULL_HANDLE;  // 應用程式的那一條
    VkCommandBuffer b = VK_NULL_HANDLE;  // 正在錄的那條影子；左眼不錄，維持空
    VkCommandBuffer ring[kShadowRing] {};
    VkFence ring_fence[kShadowRing] {};
    uint8_t ring_st[kShadowRing] {};    // 0 可重用、1 錄製中、2 已封存待送、3 已停等下一幀左眼、4 在 GPU B 上執行
    uint8_t ring_fresh[kShadowRing] {}; // 1：配置後還沒 begin 過
    int ring_n = 0;
    int cur = -1;
    int sent_slot = -1;                 // 這次錄製的內容上一次送進 B 用的影子槽（應用程式不重錄再送一次時拿來補送）
    uint8_t ring_ref[kShadowRing] {};   // 影子槽還有幾筆提交在 B 上
    uint32_t pool_fam = 0;
    bool b_recording = false;
    int eye = -2;
    uint64_t tick = 0;
    uint32_t vrs_layer = 0;  // §ASYM-VRS-GAZE：這一幀選的密度附件層（BeginCB 在幀開頭寫一次）
    uint8_t vrs_level = 0;   // VIPLE_MIRROR_ASYM_VRS=auto：這一幀的省工級數（0～3；BeginCB 在幀開頭寫一次）
    bool has_draw = false;
    VkImage color = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;
    int closed_eye = -2;
    uint64_t closed_tick = 0;
    bool closed_draw = false;
    VkQueryPool closed_q = VK_NULL_HANDLE;
    VkViewport vps[8] {};
    VkRect2D scissors[8] {};
    uint32_t nvp = 0, nsc = 0;
    uint32_t render_w = 0, render_h = 0;
    VkImage split_color = VK_NULL_HANDLE;
    VkImageLayout split_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool split_need = false;
    // 這條 CB 實際畫過的 color。讀回若在別條 CB，要等 DXVK 先把這條送出。
    uint64_t drawn_img[4] {};
    int n_drawn = 0;
    int skip_rp = 0;  // B 上 begin 失敗、還沒對上的 end 次數
    // B8e：這條 CB 在 GPU B 上的狀態是否完整。只要有一個 handle 沒鏡像到 B，
    // 之後就不在 B 上錄 draw——B 拿到空 pipeline／缺 descriptor 會讓整張卡 lost，
    // 而 lost 會被 DXVK 當成應用程式自己的裝置死掉，遊戲就永遠停在黑畫面。
    bool b_ok = true;
    // 第五輪：中途切斷後要在新的 command buffer 重播這一層 dynamic rendering。
    VkCommandBufferUsageFlags begin_flags = 0;
    bool inside_rp = false;
    bool b_rp = false;
    // transform feedback（viple_layer_xfb.inc）
    struct XfbBuf {
      VkBuffer buf;
      VkDeviceSize off, size;
    };
    XfbBuf xfb_bufs[4] {};         // 目前綁著的輸出 buffer（End 時登記 GPU 寫入）
    uint8_t xfb_bad = 0;           // 位元 i：第 i 個輸出 buffer 沒能在第二張卡綁好；0x80：整個綁定做不到
    bool xfb_on = false;           // 應用程式的 transform feedback 進行中（q_active 多加了一）
    bool xfb_b = false;            // 第二張卡也 begin 了，End 要對上
    bool xfb_rp = false;           // 第二張卡這一層原本沒 begin，現在開著代用繪圖層
    int xfb_skip = 0;              // 開代用層之前的 skip_rp
    uint8_t xfb_sets = 255;        // 目前的 pipeline 用到幾個 set（代用層只看這幾個）
    const char *xfb_miss = nullptr;  // 進行中發現第二張卡的輸出會不一樣；熱路徑不能停分眼，留到 End
    uint32_t rp_draws = 0;
    VkRenderingFlags rp_flags = 0;
    VkRect2D rp_area {};
    uint32_t rp_layers = 1;
    uint32_t rp_view_mask = 0;
    VkRenderingAttachmentInfo rp_col[4] {};
    uint32_t rp_ncol = 0;
    uint32_t rp_ncol_all = 0;  // 這一層繪圖原本的 color 附件數（rp_ncol 最多只記 4）
    VkRenderingAttachmentInfo rp_depth {};
    VkRenderingAttachmentInfo rp_stencil {};
    bool rp_has_depth = false;
    bool rp_has_stencil = false;
    int q_active = 0;                          // 正在進行、只能在第一張卡算的 query（管線統計等；期間的 draw 兩張卡都畫整張）
    std::vector<QActive> aq;                   // 正在進行的 occlusion query（見 viple_layer_query.inc）
    std::vector<QOp> qops;                     // 這條 command buffer 對 query 的重設、寫入、拷貝，送出時依序套用
    bool q_sent = false;
    bool clip_dirty = false, sc_wc = false;    // query 期間夾過 scissor，下一次 draw 要還原；應用程式用哪一種函式設 scissor
    bool rp_eye = false;                       // 這一層繪圖的目標是眼睛 RT
    bool old_split = false;                    // §DUAL-BFAIL：開始錄的時候還在分眼（第一張卡那一份可能只有左眼）
    bool is_secondary = false;                 // 次級 command buffer（不參與逐幀 compute 分眼學習／改寫）
    bool cs_gsets_dirty = false;               // 圖形 descriptor set／push descriptor 異動，待 draw 檢查是否讀到暫存圖或監看 buffer
    std::vector<ImgSub> att_pend;              // 這一層繪圖要寫、目前不是預設屬主的影像
    int32_t att_last[6] {};                    // 上一次 draw 記過的範圍（同一塊不用再記）
    struct ResPend {
      uint64_t src, dst;
      VkImageAspectFlags asp;
    };
    std::vector<ResPend> res_pend;             // 這一層結束時要做的 resolve（影像屬主用）
    std::vector<ImgSub> push_stor;             // push descriptor 裡的 storage image
    VkPipeline cs_pipe = VK_NULL_HANDLE;       // compute 綁定點目前的 pipeline
    VkDescriptorSet csets[8] {};               // compute 綁定點上每個 set 編號目前綁的 set
    std::vector<std::pair<uint64_t, int>> exec;  // 這條裡面執行過的次級 command buffer（應用程式 CB, 影子槽）
    std::vector<uint64_t> push_imgs;           // push descriptor 目前取樣的影像
    std::vector<std::pair<uint64_t, uint8_t>> shr_rd;  // §DUAL-SHARED：B 會讀、會寫的匯入影像與旗標 kShr*（到下一次 Begin 才清，不重錄再送也要補）
    VkDescriptorSet gsets[8] {};               // 圖形綁定點上每個 set 編號目前綁的 set
    std::vector<std::pair<uint64_t, VkImageLayout>> lays;  // 這條執行完各影像的 layout（送出時才套用）
    bool has_pipe = false;
    VkPipeline cur_pipe = VK_NULL_HANDLE;
    VkPipelineBindPoint cur_pipe_bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
    bool has_sets = false;
    bool sets2 = false;
    VkPipelineBindPoint set_bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
    VkPipelineLayout set_layout = VK_NULL_HANDLE;
    uint32_t set_first = 0;
    VkDescriptorSet cur_sets[8] {};
    uint32_t nsets = 0;
    uint32_t cur_dyn[16] {};
    uint32_t ndyn = 0;
    bool has_push = false;
    VkPipelineLayout push_layout = VK_NULL_HANDLE;
    VkShaderStageFlags push_stages = 0;
    uint32_t push_off = 0, push_sz = 0;
    uint8_t push_bytes[128] {};
    bool has_vb = false;
    uint32_t vb_first = 0, vb_n = 0;
    VkBuffer vb_buf[8] {};
    VkDeviceSize vb_off[8] {};
    bool has_ib = false;
    VkBuffer ib_buf = VK_NULL_HANDLE;
    VkDeviceSize ib_off = 0;
    VkIndexType ib_type = VK_INDEX_TYPE_UINT16;
    bool has_cull = false;
    VkCullModeFlags cull = 0;
    bool has_front = false;
    VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    bool has_topo = false;
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool has_dtest = false;
    VkBool32 dtest = VK_FALSE;
    bool has_dwrite = false;
    VkBool32 dwrite = VK_FALSE;
    bool has_dcmp = false;
    VkCompareOp dcmp = VK_COMPARE_OP_LESS;
    bool has_rast = false;
    VkBool32 rast_discard = VK_FALSE;
    bool has_restart = false;
    VkBool32 restart = VK_FALSE;
    bool has_dbias_en = false;
    VkBool32 dbias_en = VK_FALSE;
    bool has_stencil = false;
    VkBool32 stencil_en = VK_FALSE;
    bool has_blend_c = false;
    float blend_c[4] {};
    bool has_dbias = false;
    float dbias_cf = 0, dbias_cl = 0, dbias_sl = 0;
    bool has_blend_en = false;
    uint32_t blend_en_first = 0, blend_en_n = 0;
    VkBool32 blend_en[8] {};
    bool has_blend_eq = false;
    uint32_t blend_eq_first = 0, blend_eq_n = 0;
    VkColorBlendEquationEXT blend_eq[8] {};
    bool has_wmask = false;
    uint32_t wmask_first = 0, wmask_n = 0;
    VkColorComponentFlags wmask[8] {};
    bool has_stencil_op = false;
    VkStencilFaceFlags stencil_face = 0;
    VkStencilOp stencil_fail = VK_STENCIL_OP_KEEP, stencil_pass = VK_STENCIL_OP_KEEP, stencil_dfail = VK_STENCIL_OP_KEEP;
    VkCompareOp stencil_cmp = VK_COMPARE_OP_ALWAYS;
  };
  struct Fen {
    VkFence b = VK_NULL_HANDLE;
    int route = 0;
    int eye = -2;
    uint64_t tick = 0;
    bool join = false;  // 右眼已延後：這個 fence 要等兩張卡上「已送出」的工作都結束
    bool wait_b = false;  // §REVIEW-1215 R031：route == 2 的 B 影子（b_wait）也要做完，才算這個 fence 完成
    VkFence b_wait = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t nsignal = 0;
    VkSemaphore signals[4] {};
    std::vector<std::shared_ptr<RpRec>> rp_a;
  };
  struct Qp {
    VkQueryPool b = VK_NULL_HANDLE;
    int route = 0;
    VkQueryType type = VK_QUERY_TYPE_MAX_ENUM;
    std::vector<std::vector<int>> slots;  // 每個 query 在第二張卡上用掉的格子（結果要全部加起來）
  };

  // 應用程式對某個 set 的一次寫入，接在 pool 的 arena 裡：DescRaw 之後是 descriptor 的內容
  struct DescRaw {
    uint32_t binding, elem, count, words;
    VkDescriptorType type;
    uint32_t pad;
  };
  struct DslX {  // 應用程式的 descriptor set layout：兩張卡各一個、每種 descriptor 幾個
    VkDescriptorSetLayout a = VK_NULL_HANDLE, b = VK_NULL_HANDLE;
    uint32_t n = 0;
    struct {
      int t;
      uint32_t c;
    } cnt[12] {};
    std::vector<uint32_t> pre_img;  // 光柵化之前的 stage 看得到的影像 binding（transform feedback 的輸出會受它影響）
    bool ubind = false;             // updateAfterBind／variable descriptor count：綁定之後還會被改寫，錄製當下掃到的內容不算數（§EYE-INTER compute）
  };
  struct DPoolX;
  struct Arena {  // 只增不減的陣列（不清零、不建構），重設時 n 歸零
    uint64_t *p = nullptr;
    uint32_t n = 0, cap = 0;
    uint64_t *take(uint32_t k) {
      if (n + k > cap) {
        cap = std::max(cap * 2, std::max(n + k, 4096u));
        p = (uint64_t *) realloc(p, (size_t) cap * 8);
      }
      uint64_t *r = p + n;
      n += k;
      return r;
    }
  };
  struct alignas(64) SetRec {  // 應用程式手上的 VkDescriptorSet 就是它的位址
    VkDescriptorSet a = VK_NULL_HANDLE;  // 第一張卡上的 set；還沒用到就不建
    VkDescriptorSet *b = nullptr;        // 第二張卡上的 set 放在這一格（由錄製第二張卡的執行緒填，見 viple_layer_bq.inc）
    DslX *dsl = nullptr;
    DPoolX *px = nullptr;
    std::vector<SetImg> *imgs = nullptr;  // 即時更新時記的影像
    uint32_t head = 0;         // arena 裡最後一段寫入的位置＋1
    uint32_t at[2] {0, 0};     // 兩張卡各自寫到哪一段
    uint32_t gen = 0;          // 最早一段還沒寫的內容是什麼時候給的（用來判斷之後有沒有物件被銷毀）
    bool used = false;         // 綁進過第二張卡的 command buffer
    bool full = true;          // arena 裡有這個 set 的全部內容（可以從頭重建一個）
    uint8_t vs_phn = 0;        // 編給 B 時放了空 descriptor 代替的影像（B 上還沒配置、當時不是 B 要畫）；之後 B 真的要畫時改回兩張卡都畫
    uint64_t vs_ph[4] {};
    std::vector<std::pair<uint32_t, uint64_t>> *shr = nullptr;  // §DUAL-SHARED：哪一格（binding×4096＋elem）是匯入影像
    std::vector<uint32_t> *vs_php = nullptr;  // B 那一份現在是空 descriptor、而且光柵化之前的 stage 看得到的格子（binding×4096＋elem）；改寫成有內容的就拿掉
  };
  struct BPool {  // 第二張卡上的 descriptor pool 與它的 set 的格子；整組換掉、等第二張卡做完再重設
    VkDescriptorPool p = VK_NULL_HANDLE;
    const VkDescriptorPoolCreateInfo *ci = nullptr;
    uint64_t id = 0;  // 應用程式的哪一個 pool（DPoolX 會重用）
    std::vector<VkDescriptorPool> over;
    std::vector<VkDescriptorSet *> ch;
    uint32_t n = 0;
    VkDescriptorSet *take() {
      if (n == ch.size() * 256) ch.push_back(new VkDescriptorSet[256]);
      VkDescriptorSet *r = ch[n >> 8] + (n & 255);
      n++;
      return r;
    }
    ~BPool() {
      for (auto c : ch) delete[] c;
    }
  };
  struct DPoolX {
    VkDescriptorPool a = VK_NULL_HANDLE;
    BPool *b = nullptr;
    uint64_t id = 0;
    VkDescriptorPoolCreateInfo ci {};
    std::vector<VkDescriptorPoolSize> sz;
    std::vector<BPool *> spare;
    std::vector<VkDescriptorPool> over;
    Arena arena;  // 這個 pool 的 set 還沒做的寫入；每段開頭一個字：前一段的位置<<32 | 這段的字數
    std::vector<SetRec *> chunks;  // 每塊 256 個
    std::vector<SetRec *> freel;
    uint32_t n = 0;
    int64_t left_sets = 0, left[12] {};
    bool plain = true, eager = false, used = false, used_a = false;
    void refill() {
      left_sets = ci.maxSets;
      for (auto &x : left) x = 0;
      for (auto &s : sz) {
        if ((uint32_t) s.type <= 10) left[(uint32_t) s.type] += s.descriptorCount;
        else if (s.type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) left[11] += s.descriptorCount;
      }
    }
    void recycle() {
      spare.clear(), over.clear(), chunks.clear(), freel.clear();
      arena.n = n = 0;
      a = VK_NULL_HANDLE;
      b = nullptr;
    }
  };
  struct CsBufSlot {  // compute shader 在 SPIR-V 裡會寫的 SB／STB 位置（viple_layer_cs.inc）
    uint8_t set = 0;
    uint32_t binding = 0;
  };
  struct CsModInfo {  // compute shader module 從 SPIR-V 解析出的資訊（viple_layer_cs.inc）
    uint32_t lx = 0, ly = 0;
    uint32_t set_mask = 0;
    uint32_t wbuf_set_mask = 0;
    bool mod_ok = false;
    bool has_wbuf = false;
    std::vector<CsBufSlot> wbuf_slots;
    viple_dual_inter::CsIo csio;  // §EYE-INTER compute 節點的 SPIR-V 統計（viple_layer_inter_cs.h）
  };
  struct CsPipe {  // compute pipeline 的分眼證據（viple_layer_cs.inc）
    uint32_t lx = 0, ly = 0;      // 一個 group 的大小；0＝不知道
    uint32_t set_mask = 0;
    uint32_t wbuf_set_mask = 0;
    bool mod_ok = false;
    bool has_wbuf = false;
    std::vector<CsBufSlot> wbuf_slots;
    viple_dual_inter::CsIo csio;
  };
#include "viple_layer_dev.inc"

  // State::nvk_n 的格子（viple_layer_nvk.inc 的 stat 行）
  enum { kNvkRp, kNvkScRp, kNvkSubmit, kNvkScSubmit, kNvkDup, kNvkSecondary, kNvkSecNullFb, kNvkQuery, kNvkNoB, kNvkMultiSub, kNvkViewMask, kNvkHostImport, kNvkSecOne, kNvkSecBad, kNvkSecWait, kNvkStats };

  struct State : DevState {
    DevMu mu;
    // §DUAL-NVK：原生 Vulkan 引擎（viple_layer_nvk.inc）。DXVK 裝置兩個都是 false，所有新路徑都要先看它們
    bool nvk = false;         // 用傳統 render pass 的路分眼（VIPLE_MIRROR_MP_ENGINE 指定的引擎）；成立時 nvk_log 一定也成立
    bool nvk_log = false;     // 只印診斷、不改行為
    bool nvk_give = false;    // 第二張卡接不上，下一次送出時放棄分眼
    std::string nvk_give_why;
    uint32_t nvk_give_reason = 0;
    struct NvkSub {
      std::vector<uint32_t> col, res;
      uint32_t dep = VK_ATTACHMENT_UNUSED, dres = VK_ATTACHMENT_UNUSED, view_mask = 0;  // dres＝深度 resolve 的目標
      bool dep_ro = false;  // 深度只拿來測試、不寫
    };
    struct NvkRp {  // 應用程式的 VkRenderPass 建立時的內容
      std::vector<NvkSub> sub;
      std::vector<VkImageLayout> init, fin;
      std::vector<uint8_t> load, store;
      std::vector<VkFormat> fmt;
      uint32_t any_vm = 0;
    };
    std::unordered_map<uint64_t, NvkRp> nvk_rp;
    std::atomic<uint64_t> nvk_n[kNvkStats] {};
    uint64_t nvk_ns = 0, nvk_tick = 0;
    // 次級 command buffer 能不能分眼（規則見 viple_layer_nvk.inc）；都拿著 mu 才讀寫
    bool nvk_sec_reuse = false;  // 看過同一次錄製被執行兩次
    bool nvk_sec_q = false;      // 看過次級在主 command buffer 的 query 期間執行
    bool nvk_sec_off = false;    // 錄製時與執行時的決定一再不符：次級不再分眼
    uint32_t nvk_sec_once = 0;   // 沒標 ONE_TIME_SUBMIT 的次級裡，錄一次、執行一次的次數
    uint32_t nvk_sec_bad = 0;    // 這個視窗裡不符的幀數
    uint64_t nvk_sec_bad_from = 0, nvk_sec_bad_tick = 0;
    bool bda = false;         // 這個裝置開了 buffer device address（含位址擷取重播）
    int devno = 0;            // 這個行程的第幾個 VkDevice
    std::string engine;       // 建這個 instance 的程式自報的引擎名稱（DXVK、vkd3d…）
    bool split_off = false;   // 碰到鏡像不了的功能：這個裝置停用分眼，之後全部只走 A
    std::string split_off_why;
    // §VR-DUALGPU B5：停分眼之後右眼的擷取環也搬到第一張卡（兩條 VXR1 連線都從第一張卡送，畫面不斷）
    bool cap_eye1_on_a = false;
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
    PFN_vkLayerCreateDevice layer_create = nullptr;
    PFN_vkLayerDestroyDevice layer_destroy = nullptr;
    bool logged_ext = false;
    bool creating_b = false;
    bool b_failed = false;
    // §DUAL-BFAIL 第二張卡中途壞掉（viple_layer_bfail.inc）。b_failed 另外也代表「這個裝置沒有建過第二張卡」，所以分開記
    std::atomic<int> b_fault {0};  // BFault；只會往上升，立的時候不必拿 g.mu
    bool b_fault_done = false;     // 已經轉成停分眼
    bool b_gone = false;           // 已切斷：g.B 的驅動函式都換成空的，它的物件留到行程結束
    std::mutex b_fault_mu;         // 保護下面兩個
    char b_fault_why[96] {};
    uint32_t b_fault_rsn = 0;
    uint32_t b_refused = 0;        // 立旗標之後還想送給 B、被 b_submit2 擋下的筆數（拿著 g.mu）
    VkSemaphore b_inject_sem = VK_NULL_HANDLE;  // 開發用注入 bhang：永遠不觸發
    int app_devices = 0;

    VkPhysicalDevice phys_a = VK_NULL_HANDLE, phys_b = VK_NULL_HANDLE;
    VkDevice dev_a = VK_NULL_HANDLE, dev_b = VK_NULL_HANDLE, dev_app = VK_NULL_HANDLE, disp_dev = VK_NULL_HANDLE;
    VkQueue queue_b = VK_NULL_HANDLE;
    uint32_t qfam_a = 0, qfam_b = 0, qcount = 1;
    std::vector<float> qprio {1.f};
    // DXVK 同時有 graphics 與 transfer。影子 command buffer 必須送回同一個 family，
    // 送到 g.queue_b（永遠是 graphics）會讓驅動在 vkQueueSubmit2 裡空指標 + 0x124。
    struct QFamReq {
      uint32_t fam = 0;
      uint32_t count = 1;
      std::vector<float> prio;
    };
    std::vector<QFamReq> qreqs;
    struct SavedQ {
      VkQueue q = VK_NULL_HANDLE;
      uint32_t fam = 0;
      uint32_t idx = 0;
      VkDeviceQueueCreateFlags flags = 0;
    };
    std::vector<SavedQ> app_queues;
    std::unordered_map<uint64_t, uint32_t> qfam_of;
    std::unordered_map<uint64_t, uint32_t> cpool_fam;
    // A（應用程式）family → B（第二張卡）family。兩張同型號通常同號；
    // 若不同號就依 queueFlags 對應，不能一律把非 0 號 family 原樣帶到 B。
    std::vector<VkQueueFamilyProperties> qprops_a, qprops_b;
    std::unordered_map<uint32_t, uint32_t> fam_b_of_a;
    std::vector<std::string> exts;
    std::vector<const char *> ext_ptrs;
    VkPhysicalDeviceFeatures features {};
    bool has_features = false;
    VkPhysicalDeviceMemoryProperties mem_a {}, mem_b {};
    // §DUAL-REBAR：B 在小 BAR heap 上已配置的總量（含尚未釋放完的），以及改放系統記憶體的統計
    std::atomic<uint64_t> b_bar_used {0};
    std::atomic<uint64_t> b_sysmem_n {0};
    std::atomic<uint64_t> b_sysmem_bytes {0};
    // §DUAL-VRAM-RESERVE：B 顯存滿時，純 DEVICE_LOCAL 改放系統記憶體的累計統計
    std::atomic<uint64_t> b_spill_n {0};
    std::atomic<uint64_t> b_spill_bytes {0};
    // §DUAL-VRAM-RESERVE：在 B 上預先佔住一塊 device-local 記憶體，配擷取環／縮放暫存圖前才放掉（皆在 g.mu 鎖內存取）
    uint32_t own_hold_take_logs = 0;
    uint32_t own_hold_fail_logs = 0;
    uint32_t own_hold_rel_logs = 0;
    float period_a = 1.f, period_b = 1.f;
    char name_a[128] {}, name_b[128] {};
    uint8_t uuid_a[16] {}, uuid_b[16] {};
    Disp A, B, Br;            // Br＝第二張卡真正的驅動函式（B 的命令函式可能換成編進佇列的版本，見 viple_layer_bq.inc）
    struct Bq *bq = nullptr;
    bool bq_on = false, bq_tried = false;
    std::unordered_map<uint64_t, CsModInfo> cs_mod;  // shader module → local size／descriptor 資訊
    std::unordered_map<uint64_t, CsPipe> cs_pipes;
    uint64_t cs_n[3] {0, 0, 0};  // dispatch：只在第一張卡、只在第二張卡、兩張都做
    std::atomic<uint64_t> bq_end {0}, bq_err {0};
    std::atomic<bool> bq_bad {false};  // 第二張卡連 descriptor set 都配不出來：之後的 draw 全部跳過（不可以讓 GPU 讀空的 descriptor）

    HMap buffers, shaders, samplers, dsls, playouts, rps, pipes, cpools, queues;
    std::unordered_map<uint64_t, Img> images;
    std::atomic<int> shr_n {0};  // §DUAL-SHARED：目前有幾張匯入影像；0＝所有掛點直接跳過（viple_layer_shared.inc）
    struct ShrDev *shr = nullptr;
    // §DUAL-VERIFY（viple_layer_verify.inc）：pv_on＝現在開始錄的 command buffer 第一張卡也畫右眼；pv_dirty＝上一次擷取之後送出過切換前錄的。拿著 mu 才讀寫
    struct PvDev *pv = nullptr;
    bool pv_on = false, pv_dirty = false;
    struct QdDev *qd = nullptr;  // §DUAL-QUAD 平面層（viple_layer_quad.inc）；遊戲交過平面層才建。拿著 mu 才讀寫
    std::unordered_map<uint64_t, VsLazy> vs_lazy;  // 應用程式的影像 → B 上延後配置的資料
    HMapT<View> views;
    HMapT<DslX *> dslx;        // 應用程式的 descriptor set layout
    std::atomic<uint64_t> dslx_gen {1};  // layout／pool 有增減：各執行緒記著的指標作廢
    std::vector<SetRec *> set_chunks;    // 回收的 SetRec 陣列
    std::vector<DPoolX *> dead_px;
    HMap dead_objs[4];                   // 應用程式銷毀過、還沒被重用的 handle（buffer、image view、sampler、buffer view）
    std::atomic<uint64_t> obj_gen {1};
    uint64_t dpool_over = 0, desc_dead = 0, dpool_eager = 0, set_fresh = 0;
    HMapT<DPoolX *> dpool_x;
    uint64_t dpool_new = 0;
    std::atomic<uint64_t> cb_gen {1};
    std::vector<VkDescriptorSetLayout> dead_dsls_a;
    std::vector<VkDescriptorSetLayout> dead_dsls;  // 應用程式已銷毀、第二張卡上還可能要拿來配置 set 的 layout
    std::unordered_map<uint64_t, Fb> fbs;
    std::unordered_map<uint64_t, Mem> mems;
    std::unordered_map<uint64_t, Cb> cbs;
    std::unordered_map<uint64_t, Fen> fences;
    std::unordered_map<uint64_t, Qp> qps;
    std::unordered_map<std::string, uint64_t> hits, missed, unknown;

    VipleEyeState *eye = nullptr;
    uint64_t submits_a = 0, submits_b = 0, submits_both = 0, present_calls = 0;
    uint64_t b_bad_n = 0, b_lost_n = 0, b_skip_n = 0;
    VkDevice split_dev_a = VK_NULL_HANDLE;  // B8e：split_pool_a／cb／fence 屬於哪個裝置  // B8e：B 狀態缺塊、B 等待失敗（不傳回應用程式）
    uint64_t query_from_b = 0;
    uint64_t copy_bytes = 0, copy_ops = 0;
    uint64_t stat_tick = 0, stat_cpu = 0, stat_copy = 0, init_cpu = 0;
    std::vector<double> cpu_ms, copy_bytes_f;
    bool dumped = false;

    int cap_sock = -1;
    // 第 1 階段 vxr1x2：cap_sock＝左眼（GPU A）的 VXR1 連線、cap_sock2＝右眼（GPU B）；slot 要兩條都 ack 才空出來
    int cap_sock2 = -1;
    bool proto_x2 = false;
    uint8_t ack_mask[3] {0, 0, 0};
    bool cap_ready = false, cap_failed = false, cap_closed = false;
    uint32_t cap_w = 0, cap_h = 0;
    uint32_t cap_ring_fails = 0;
    uint64_t cap_ring_fail_t0 = 0, cap_ring_retry_at = 0;
    bool pre_ring_b = false;  ///< §DUAL-RING-EARLY：這個裝置在第二張卡先建好了兩種格式的擷取影像
    VkFormat cap_fmt = VK_FORMAT_UNDEFINED;
    std::unordered_map<uint32_t, VkFormatFeatureFlags> cap_fmt_feats[2];  // 快取兩張卡各格式的 optimalTilingFeatures
    VkImage cap_img[2][3] {};
    VkDeviceMemory cap_mem[2][3] {};
    VkDeviceSize cap_size[2][3] {};
    VkImageLayout cap_layout[2][3] {};
    // BlitScale 來源為 sRGB 時的暫存圖（每眼一張，尺寸與通道順序對齊擷取環，不匯出）
    struct ScaleTmp {
      VkImage img = VK_NULL_HANDLE;
      VkDeviceMemory mem = VK_NULL_HANDLE;
      uint32_t w = 0, h = 0;
      VkFormat fmt = VK_FORMAT_UNDEFINED;
      bool on_b = false;
    } cap_scale_tmp[2];
    int slot_state[3] {0, 0, 0};  // 0 空、1 已佔、2 已送等 ack
    struct CapFrame {
      uint64_t tick = 0;
      uint32_t slot = 0;
      bool live = false;
      bool skip = false;
      bool left_done = false;
      bool right_done = false;
      bool sent = false;
      bool left_copied = false;   // 左眼這條 CB 真的錄進擷取拷貝
      bool right_copied = false;
      uint64_t ei_fr = 0, ei_seq = 0;  // §EYE-INTER 切斷：這是第幾幀（那邊的編號）、送到第幾筆為止
      int64_t t_sub[2] {};
      int64_t t_app = 0;    // 這一幀的繪圖送出去的時刻（診斷用）
      int64_t t_claim = 0;  // 佔到擷取槽、送出拷貝的時刻（接收端用來算槽被佔住多久）
      uint64_t diag_claim = 0;   // 佔到擷取槽時刻（不改動 t_claim 原語意）
      uint64_t diag_sub_a = 0;   // 左眼（A）送進佇列時刻
      uint64_t diag_park_b = 0;  // 右眼（B）停進 g.park 時刻（僅 legacy eye 路徑）
      uint64_t diag_sub_b = 0;   // 右眼（B）送進佇列時刻
      uint64_t diag_done_a = 0;  // 左眼（A）fence 看到完成時刻
      uint64_t diag_done_b = 0;  // 右眼（B）fence 看到完成時刻
    };
    CapFrame capq[8] {};
    uint64_t cap_sent = 0, cap_drops = 0;
    uint64_t cap_drop_tick = 0, cap_drop_first = 0, cap_drop_last = 0;
    uint32_t cap_epoch = 1;
    // 診斷：負載不對稱時擷取會在中途停住。這些計數用來分清是 ack 沒進來，還是完成旗標對不上。
    uint64_t cap_ack_n = 0, cap_ack_bad = 0, cap_recv_other = 0;
    uint64_t cap_mark_miss[2] {};
    uint64_t cap_drop_busy = 0, cap_drop_full = 0, cap_orphan = 0;
    int cap_last_errno = 0;
    // 左眼這幀佔槽失敗後，右眼不能在左眼等待期間（ack 正好回來）再佔同一個 tick。
    // 否則 CapFrame 只有右眼完成旗標，左眼的 mark 已經錯過，slot 會永遠停在狀態 1。
    uint64_t cap_fail_tick = 0;

    // 右眼延後一批。fly 是已經在 GPU B 上跑的那一批（與當前左眼重疊）。
    struct Held {
      bool valid = false;
      VkCommandBuffer app = VK_NULL_HANDLE;
      int slot = -1;
      VkCommandBuffer bcb = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      uint64_t tick = 0;
      VkQueryPool q_b = VK_NULL_HANDLE;
      VkQueue queue_b = VK_NULL_HANDLE;  // 這批右眼在 B 上對應 family 的 queue
      uint64_t t_submit_b = 0;
      uint64_t t_submit_a = 0;
      uint64_t t_park = 0;
      std::vector<std::shared_ptr<RpRec>> rp_b;
    };
    Held park, fly;
    viple_dual_timing::Accumulator timing;
    uint64_t timing_win_ns = 0;
    bool timing_path_logged = false;
    int timing_slow_logged = 0;  // 這個視窗已經印了幾行「第二張卡單張特別久」
    const char *timing_cap_path = "unknown";
    const char *timing_b_hook = "none";
    const char *timing_b_wait = "none";
    bool timing_join_seen = false;
    int timing_route_seen = -1;
    VkQueue queue_a = VK_NULL_HANDLE;
    VkQueryPool q_a = VK_NULL_HANDLE;
    bool b_query_ready = false;
    bool pair_open = false;
    uint64_t pair_t0 = 0;
    uint64_t submits_defer = 0, overlap_n = 0, b_running_n = 0, b_done_early_n = 0;
    uint64_t skip_b_begin = 0, record_b_begin = 0;
    uint64_t frame_t0 = 0;
    std::vector<double> frame_ms, join_ms, copy_wait_ms, gpu_frame_ms, gap_us, gpu_eye_ms[2];
    bool vary = false;
    uint32_t vary_lo = 64, vary_hi = 640, load_l = 64, load_r = 640, rng = 1;
    uint64_t vary_sec = 0, vary_n = 0;
    bool vary_inited = false;
    bool split_inited = false;
    bool split_viewport = false;
    bool split_eye = false;
    // 第 1 階段 VIPLE_MIRROR_OUT=local：不貼回，各卡就地擷取自己那一半（見 viple_layer_s1.inc）
    bool out_local = false;
    int verify = 0;  // VIPLE_MIRROR_VERIFY：1=A（A 畫整張、B 只畫右半）、2=B（B 畫整張、A 只畫左半）
    uint32_t eye_rt_w = 0, eye_rt_h = 0;
    VkImage present_src = VK_NULL_HANDLE;
    uint64_t xgpu_bytes = 0, a_map_read_bytes = 0, host_write_a = 0, host_write_b = 0, b_lag_max = 0;      // 第 1 階段：VIPLE_MIRROR_SPLIT=eye＝B7 之前的 eye_state 分眼（合成程式 OpenXR 路徑），要建 GPU B
    bool dxvk_ep_logged = false;
    uint64_t split_l = 0, split_r = 0, split_both = 0, split_composite = 0;
    std::vector<std::vector<uint8_t>> feat_nodes;
    void *feat_head = nullptr;
    bool feat_has_features2 = false;
    bool feat_captured = false;
    int feat_skipped = 0;
    VkCommandPool split_pool_a = VK_NULL_HANDLE, split_pool_b = VK_NULL_HANDLE;
    VkCommandBuffer split_cb_a = VK_NULL_HANDLE, split_cb_b = VK_NULL_HANDLE;
    VkFence split_fence_a = VK_NULL_HANDLE, split_fence_b = VK_NULL_HANDLE;
    VkBuffer split_buf_a = VK_NULL_HANDLE, split_buf_b = VK_NULL_HANDLE;
    VkDeviceMemory split_mem_a = VK_NULL_HANDLE, split_mem_b = VK_NULL_HANDLE;
    void *split_ptr_a = nullptr, *split_ptr_b = nullptr;
    VkDeviceSize split_cap = 0;
    std::vector<uint64_t> dirty_ids;
    uint64_t split_mid = 0, split_aonly = 0, present_blit_n = 0;
    bool spec_maint1 = false, spec_disabled = false, spec_log_on = false, spec_log_off = false;
    uint64_t spec_skip = 0;
    bool splitting = false;
    uint64_t last_present_ns = 0;
    std::vector<double> present_ms;
    struct SwapInf {
      struct PendingRel {
        uint32_t idx = 0;
        VkFence fen = VK_NULL_HANDLE;
        VkSemaphore sem = VK_NULL_HANDLE;  // 有 present fence 時串兩筆空提交用（§SPECTATOR-THROTTLE）
      };
      VkFormat format = VK_FORMAT_UNDEFINED;
      uint32_t w = 0, h = 0, layers = 1;
      VkImageUsageFlags usage = 0;
      bool mut = false;  // 代理影像也要能建不同格式的 view（VK_KHR_swapchain_mutable_format；只有 State::nvk 的裝置才設）
      std::vector<VkFormat> mut_fmts;
      std::vector<VkImage> real, proxy;
      std::vector<VkImageLayout> real_layout;
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer cb = VK_NULL_HANDLE;
      VkSemaphore sem = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      bool fence_pending = false;
      bool live = false;
      bool passthrough = false;
      bool is_xr_eye = false;
      uint64_t spec_next_ns = 0;
      uint64_t spec_real_id = 0, spec_skip_id = 0;  // present ID：最後一個真的 present／最大的被略過（§SPECTATOR-THROTTLE）
      std::deque<PendingRel> pending_rel;
      std::vector<VkFence> free_fences;
      std::vector<VkSemaphore> free_sems;
    };
    std::unordered_map<uint64_t, SwapInf> swaps;
  };

  State g_none;                        // 不屬於任何裝置時用（instance 層級的呼叫）
  thread_local State *t_dev = &g_none;  // 這條執行緒目前在處理哪個裝置
#define g (*t_dev)
#include "viple_layer_reg.inc"
  /// §DUAL-BFAIL：給沒有 t_dev 的背景執行緒看（State 從不釋放）
  inline bool st_b_dead(const State *st) { return b_fault_dead((BFault) st->b_fault.load(std::memory_order_acquire)); }
  thread_local bool t_creating_b = false;

  // 擷取環的第 e 眼在不在第二張卡上：平常右眼（e＝1）在第二張卡；§VR-DUALGPU B5 停分眼之後兩眼都在第一張卡
  inline bool cap_on_b(int e) { return e == 1 && !g.cap_eye1_on_a; }

  // 第 1b 階段（viple_layer_s1b.inc，檔尾才引入）的前置宣告
  bool s1b_map(VkDevice dev, VkDeviceMemory h, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags fl, void **pp, VkResult *res);
  bool s1b_unmap(Mem &m);
  void s1b_free_mem(VkDeviceMemory h, Mem &m);
  void s1b_reset_dev();
  void s1b_dump_caps(const char *stats_path);
  void img_note_copy(VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, VkOffset3D s0, VkOffset3D s1, VkOffset3D d0, VkOffset3D d1);
  void img_note_copy_ext(VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, VkOffset3D so, VkOffset3D dof, VkExtent3D e);
  void img_note_b2i(VkImage dst, const VkImageSubresourceLayers &ds, VkOffset3D o, VkExtent3D e);
  void img_cleared(VkImage img, uint32_t n, const VkImageSubresourceRange *r);
  int img_note_dispatch(Cb *c, int eye = 2, int kind = 0, uint32_t gx = 0, uint32_t gy = 0, uint32_t gz = 0);
  void img_note_att(Cb *c, VkImageView v, bool clear, const VkRect2D &a);
  void img_note_resolve(Cb *c, const VkRenderingAttachmentInfo &a, VkImageAspectFlags asp);
  void img_apply_resolves(Cb *c);
  void s2b_cb_drop(Cb *c);
  void s2b_rp_begin(Cb *c);
  void s2b_rp_end(Cb *c);
  void s2b_enable_hqr(VkDeviceCreateInfo &ci, VkPhysicalDeviceHostQueryResetFeatures &f);
  void s2b_release(Qp &q, uint32_t first, uint32_t n);
  VkResult s2b_get_query(std::unique_lock<DevMu> &lk, VkDevice dev, VkQueryPool qp, uint32_t first, uint32_t count, VkDeviceSize sz, void *data, VkDeviceSize stride, VkQueryResultFlags fl, TwQuery *twq = nullptr);
  void s1b_drain_b();
  void s1b_run_dead();
  void s1b_flush_all_frees();
  void s1b_defer(std::function<void()> f);
  void slow_free_post(std::function<void()> f);
  void slow_free_flush(int timeout_ms);
  void wd_register();    // §DUAL-WD（viple_layer_wd.inc）
  void wd_unregister();
  std::string vs_taint_names(uint32_t t);  // §DUAL-TAINT（viple_layer_vsave.inc）
  bool vs_taint_drop_on();
  void slow_munmap(void *p, size_t n);
  void slow_free_pause(int us);
  std::string wall_hms();
  void s1b_wait_seen();
  void s1b_forget_mem(VkDeviceMemory h);
  void s1b_note_bind(VkBuffer b, VkDeviceMemory m, VkDeviceSize off);
  void s1b_note_buf(VkBuffer b, VkDeviceSize sz, VkBufferUsageFlags use);
  void s1b_forget_buf(VkBuffer b);
  void s1b_forget_cbs(uint32_t n, const VkCommandBuffer *cbs);
  void s1b_free_slot(Cb *c, VkCommandBuffer app);
  void s1b_cb_reset(VkCommandBuffer cb);
  void exec_unref(Cb &c);
  void xfb_ctr_reset(VkBuffer buf, VkDeviceSize off, VkDeviceSize sz);
  void xfb_stats(double df);
  void xfb_note_pipe(VkPipeline p, const VkGraphicsPipelineCreateInfo &ci);
  void xfb_note_rp(const VkRenderingInfo *info, bool on_b);
  void xfb_note_xfer(VkImage src, VkImage dst, bool on_b);
  void xfb_note_clear(VkImage img, uint32_t n, const VkImageSubresourceRange *r);
  const char *xfb_set_bad(SetRec &s, uint32_t *n_rt);
  bool vs_aonly(const Img &im);
  void s1b_add(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize sz, uint8_t owner);
  void s1b_note_copy_buf(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *r);
  void s1b_note_copy_buf2(VkCommandBuffer cb, const VkCopyBufferInfo2 *info);
  void s1b_note_i2b(VkCommandBuffer cb, VkImage src, VkBuffer dst, uint32_t n, const VkBufferImageCopy *r);
  void s1b_note_i2b2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *info);
  void s1b_after_fences(uint32_t n, const VkFence *fs, bool all_ok);
  void s1b_drain_all(std::unique_lock<DevMu> *lk);
  void s1b_note_empty(VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence);
  void s1b_queue_done(VkQueue queue, uint64_t upto);
  uint64_t s1b_queue_last(VkQueue queue);
  VkResult s1b_submit2(std::unique_lock<DevMu> &lk, VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence);

  // 有些 hook 不持有 g.mu 就會記次數（vkWaitForFences 等），計數表自己一把鎖
  std::mutex g_cnt_mu;
  std::vector<const char *> &hit_names() {
    static auto *v = new std::vector<const char *>;
    return *v;
  }
  int hit_reg(const char *n) {
    std::lock_guard lk(g_cnt_mu);
    hit_names().push_back(n);
    return (int) hit_names().size() - 1;
  }
  // 每個呼叫點第一次執行時領一個編號，之後只加一個計數（不用原子加法，多執行緒同時加會少算幾次；每幀幾千次呼叫，不可以每次拿全域鎖查字串）
#define hit(n)                                          \
  do {                                                  \
    static const int _hid = hit_reg(n);                 \
    if (_hid < kHitMax) g.hit_n[_hid].store(g.hit_n[_hid].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); \
  } while (0)

  void miss(const char *n) {
    std::lock_guard lk(g_cnt_mu);
    g.missed[n]++;
  }

#include "viple_layer_own.inc"
#if defined(_WIN32)
#include "viple_layer_win32.inc"  // 髒頁追蹤（寫入監看）與取樣的 Windows 版
#else
#include "viple_layer_dirty.inc"
#include "viple_layer_prof.inc"
#endif
#include "viple_layer_bq.inc"

  // §UPLOAD-PAR：第二張卡 CPU→映射的上傳輔助執行緒（全行程一條；第一次真的要排才建）
  viple_dual_upload::UploadWorker &upload_worker() {
    // 故意不釋放：行程結束時執行緒可能已經被系統結束，解構子等它會卡住（Windows 卸載 DLL 時還拿著 loader lock）
    static viple_dual_upload::UploadWorker *w = new viple_dual_upload::UploadWorker;
    return *w;
  }
  bool upload_par_on() {
    static const bool on = [] {
      const char *e = vcfg("VIPLE_MIRROR_UPLOAD_PAR");
      return !(e && e[0] == '0');
    }();
    return on;
  }
  bool prescan_on() {
    static const bool on = [] {
      const char *e = vcfg("VIPLE_MIRROR_PRESCAN");
      return !(e && e[0] == '0');
    }();
    return on;
  }
  bool wc_read_on() {
    static const bool on = [] {
      const char *e = vcfg("VIPLE_MIRROR_WC_READ");
      return !(e && e[0] == '0');
    }();
    return on;
  }
  void upload_wait_all() { upload_worker().wait_all(); }
  void upload_wait_key(const void *key) { if (key) upload_worker().wait_key(key); }
  void upload_wait_range(const void *key, uint64_t lo, uint64_t hi) { if (key && lo < hi) upload_worker().wait_range(key, lo, hi); }

  // B8e：B 的鏡像狀態缺一塊就不要在 B 上畫。記錄一次就夠，不要每幀洗版。
  void b_state_bad(Cb *c, const char *why) {
    if (!c || !c->b_ok) return;
    c->b_ok = false;
    g.b_bad_n++;
    if (g.b_bad_n <= 8) logfmt("GPU B 狀態不完整（%s），這條 CB 之後的 draw 不在 B 上錄", why);
  }

  void add_cpu(uint64_t ns) {
    if (g.stat_tick == 0) g.init_cpu += ns;
    else g.stat_cpu += ns;
  }

  void note_tick(uint64_t tick) {
    if (tick == 0 || tick == g.stat_tick) return;
    if (g.stat_tick != 0) {
      keep_recent(g.cpu_ms, (double) g.stat_cpu / 1e6);
      keep_recent(g.copy_bytes_f, (double) g.stat_copy);
    }
    g.stat_tick = tick;
    g.stat_cpu = 0;
    g.stat_copy = 0;
  }

  void map_eye() {
    if (g.eye) return;
    // Linux：$XDG_RUNTIME_DIR/viple-vr/eye_state；Windows：先問同一個行程裡的 runtime，沒有才開檔（vos::eye_state_map）
    const char *how = "";
    void *p = vos::eye_state_map(sizeof(VipleEyeState), &how);
    if (!p) return;
    auto *e = (VipleEyeState *) p;
    if (e->magic != kVipleEyeMagic) {
      vos::eye_state_unmap(p, sizeof(VipleEyeState));
      return;
    }
    g.eye = e;
    logfmt("已映射 eye_state（active_eye + frame_tick）%s", how);
  }

  int read_eye() {
    map_eye();
    if (!g.eye) return -2;
    return __atomic_load_n(&g.eye->active_eye, __ATOMIC_ACQUIRE);
  }

  uint64_t read_tick() {
    map_eye();
    if (!g.eye) return 0;
    return __atomic_load_n(&g.eye->frame_tick, __ATOMIC_ACQUIRE);
  }

  template <class T>
  T tr_u(const HMap &m, T h, const char *what) {
    if (!h) return h;
    auto it = m.find(K(h));
    if (it == m.end() || it->second == 0) {
      miss(what);
      return (T) 0;
    }
    return as_h<T>(it->second);
  }

  void load_disp(Disp &d, PFN_vkGetDeviceProcAddr gdpa, VkDevice dev) {
    if (!gdpa || !dev) return;
    d.gdpa = gdpa;
#define L(field, name) d.field = (decltype(d.field)) gdpa(dev, name)
    L(destroy_device, "vkDestroyDevice");
    L(device_wait, "vkDeviceWaitIdle");
    L(get_queue, "vkGetDeviceQueue");
    L(get_queue2, "vkGetDeviceQueue2");
    L(queue_submit, "vkQueueSubmit");
    L(queue_wait, "vkQueueWaitIdle");
    L(create_buffer, "vkCreateBuffer");
    L(destroy_buffer, "vkDestroyBuffer");
    L(create_image, "vkCreateImage");
    L(destroy_image, "vkDestroyImage");
    L(create_view, "vkCreateImageView");
    L(destroy_view, "vkDestroyImageView");
    L(create_sampler, "vkCreateSampler");
    L(destroy_sampler, "vkDestroySampler");
    L(create_shader, "vkCreateShaderModule");
    L(destroy_shader, "vkDestroyShaderModule");
    L(create_dsl, "vkCreateDescriptorSetLayout");
    L(destroy_dsl, "vkDestroyDescriptorSetLayout");
    L(create_dpool, "vkCreateDescriptorPool");
    L(destroy_dpool, "vkDestroyDescriptorPool");
    L(alloc_sets, "vkAllocateDescriptorSets");
    L(free_sets, "vkFreeDescriptorSets");
    L(update_sets, "vkUpdateDescriptorSets");
    L(create_playout, "vkCreatePipelineLayout");
    L(destroy_playout, "vkDestroyPipelineLayout");
    L(create_rp, "vkCreateRenderPass");
    L(destroy_rp, "vkDestroyRenderPass");
    L(create_fb, "vkCreateFramebuffer");
    L(destroy_fb, "vkDestroyFramebuffer");
    L(create_gp, "vkCreateGraphicsPipelines");
    L(create_cp, "vkCreateComputePipelines");
    L(destroy_pipe, "vkDestroyPipeline");
    L(create_cpool, "vkCreateCommandPool");
    L(destroy_cpool, "vkDestroyCommandPool");
    L(alloc_cb, "vkAllocateCommandBuffers");
    L(free_cb, "vkFreeCommandBuffers");
    L(create_fence, "vkCreateFence");
    L(destroy_fence, "vkDestroyFence");
    L(reset_fences, "vkResetFences");
    L(wait_fences, "vkWaitForFences");
    L(fence_status, "vkGetFenceStatus");
    L(create_qp, "vkCreateQueryPool");
    L(destroy_qp, "vkDestroyQueryPool");
    L(get_query, "vkGetQueryPoolResults");
    L(alloc_mem, "vkAllocateMemory");
    L(free_mem, "vkFreeMemory");
    L(map_mem, "vkMapMemory");
    L(unmap_mem, "vkUnmapMemory");
    L(flush_mem, "vkFlushMappedMemoryRanges");
    L(inval_mem, "vkInvalidateMappedMemoryRanges");
    L(bind_buf, "vkBindBufferMemory");
    L(bind_img, "vkBindImageMemory");
    L(buf_req, "vkGetBufferMemoryRequirements");
    L(img_req, "vkGetImageMemoryRequirements");
    L(begin_cb, "vkBeginCommandBuffer");
    L(end_cb, "vkEndCommandBuffer");
    L(reset_cb, "vkResetCommandBuffer");
    L(cmd_barrier, "vkCmdPipelineBarrier");
    L(cmd_copy_buf, "vkCmdCopyBuffer");
    L(cmd_copy_img, "vkCmdCopyImage");
    L(cmd_blit, "vkCmdBlitImage");
    L(cmd_b2i, "vkCmdCopyBufferToImage");
    L(cmd_i2b, "vkCmdCopyImageToBuffer");
    L(cmd_begin_rp, "vkCmdBeginRenderPass");
    L(cmd_end_rp, "vkCmdEndRenderPass");
    L(cmd_bind_pipe, "vkCmdBindPipeline");
    L(cmd_bind_sets, "vkCmdBindDescriptorSets");
    L(cmd_push, "vkCmdPushConstants");
    L(cmd_vp, "vkCmdSetViewport");
    L(cmd_scissor, "vkCmdSetScissor");
    L(cmd_draw, "vkCmdDraw");
    L(cmd_draw_idx, "vkCmdDrawIndexed");
    L(cmd_dispatch, "vkCmdDispatch");
    L(cmd_bind_vb, "vkCmdBindVertexBuffers");
    L(cmd_bind_ib, "vkCmdBindIndexBuffer");
    L(cmd_reset_q, "vkCmdResetQueryPool");
    L(cmd_ts, "vkCmdWriteTimestamp");
    L(get_fd, "vkGetMemoryFdKHR");
    L(present, "vkQueuePresentKHR");
    L(create_swap, "vkCreateSwapchainKHR");
    L(destroy_swap, "vkDestroySwapchainKHR");
    L(get_swap_imgs, "vkGetSwapchainImagesKHR");
    L(release_swap, "vkReleaseSwapchainImagesEXT");
    L(acquire_next, "vkAcquireNextImageKHR");
    L(acquire_next2, "vkAcquireNextImage2KHR");
    L(create_sem, "vkCreateSemaphore");
    L(destroy_sem, "vkDestroySemaphore");
#define L2(field, a, b) do { d.field = (decltype(d.field)) gdpa(dev, a); if (!d.field) d.field = (decltype(d.field)) gdpa(dev, b); } while (0)
    L2(queue_submit2, "vkQueueSubmit2", "vkQueueSubmit2KHR");
    L2(cmd_barrier2, "vkCmdPipelineBarrier2", "vkCmdPipelineBarrier2KHR");
    L2(cmd_begin_rendering, "vkCmdBeginRendering", "vkCmdBeginRenderingKHR");
    L2(cmd_end_rendering, "vkCmdEndRendering", "vkCmdEndRenderingKHR");
    L2(cmd_copy_buf2, "vkCmdCopyBuffer2", "vkCmdCopyBuffer2KHR");
    L2(cmd_copy_img2, "vkCmdCopyImage2", "vkCmdCopyImage2KHR");
    L2(cmd_b2i2, "vkCmdCopyBufferToImage2", "vkCmdCopyBufferToImage2KHR");
    L2(cmd_i2b2, "vkCmdCopyImageToBuffer2", "vkCmdCopyImageToBuffer2KHR");
    L2(cmd_blit2, "vkCmdBlitImage2", "vkCmdBlitImage2KHR");
    L2(cmd_vp_count, "vkCmdSetViewportWithCount", "vkCmdSetViewportWithCountEXT");
    L2(cmd_sc_count, "vkCmdSetScissorWithCount", "vkCmdSetScissorWithCountEXT");
    L2(cmd_bind_sets2, "vkCmdBindDescriptorSets2", "vkCmdBindDescriptorSets2KHR");
    L2(cmd_cull, "vkCmdSetCullMode", "vkCmdSetCullModeEXT");
    L2(cmd_front, "vkCmdSetFrontFace", "vkCmdSetFrontFaceEXT");
    L2(cmd_topo, "vkCmdSetPrimitiveTopology", "vkCmdSetPrimitiveTopologyEXT");
    L2(cmd_depth_test, "vkCmdSetDepthTestEnable", "vkCmdSetDepthTestEnableEXT");
    L2(cmd_depth_write, "vkCmdSetDepthWriteEnable", "vkCmdSetDepthWriteEnableEXT");
    L2(cmd_depth_cmp, "vkCmdSetDepthCompareOp", "vkCmdSetDepthCompareOpEXT");
    L2(cmd_rast_discard, "vkCmdSetRasterizerDiscardEnable", "vkCmdSetRasterizerDiscardEnableEXT");
    L2(cmd_restart, "vkCmdSetPrimitiveRestartEnable", "vkCmdSetPrimitiveRestartEnableEXT");
    L2(cmd_dbias_en, "vkCmdSetDepthBiasEnable", "vkCmdSetDepthBiasEnableEXT");
    L2(cmd_stencil_test, "vkCmdSetStencilTestEnable", "vkCmdSetStencilTestEnableEXT");
#undef L2
    L(cmd_update_buf, "vkCmdUpdateBuffer");
    L(cmd_fill, "vkCmdFillBuffer");
    L(cmd_clear_color, "vkCmdClearColorImage");
    L(cmd_clear_att, "vkCmdClearAttachments");
    L(cmd_stencil_op, "vkCmdSetStencilOp");
    L(cmd_blend_const, "vkCmdSetBlendConstants");
    L(cmd_depth_bias, "vkCmdSetDepthBias");
    L(cmd_blend_en, "vkCmdSetColorBlendEnableEXT");
    L(cmd_blend_eq, "vkCmdSetColorBlendEquationEXT");
    L(cmd_write_mask, "vkCmdSetColorWriteMaskEXT");
#undef L
  }

  uint32_t pick_type(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkMemoryPropertyFlags need) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && mp.memoryTypes[i].propertyFlags == need) return i;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & need) == need) return i;
    return UINT32_MAX;
  }

  VkMemoryPropertyFlags type_flags(const VkPhysicalDeviceMemoryProperties &mp, uint32_t idx) {
    if (idx >= mp.memoryTypeCount) return 0;
    return mp.memoryTypes[idx].propertyFlags;
  }

  // §DUAL-REBAR：安全扣除小 BAR heap 用量，避免任何異常順序造成無號整數下溢
  void b_bar_sub(State *st, VkDeviceSize n) {
    uint64_t cur = st->b_bar_used.load(std::memory_order_relaxed);
    while (cur > 0) {
      const uint64_t next = cur > n ? (cur - n) : 0;
      if (st->b_bar_used.compare_exchange_weak(cur, next, std::memory_order_relaxed, std::memory_order_relaxed)) break;
    }
  }

  // 開發測試用開關 VIPLE_TEST_B_BAR_MB=<n>：把 B 的小 BAR heap 當成只有 n MB，方便在沒有 ReBAR 的測試機驗證換型別路徑
  VkDeviceSize b_bar_cap_override() {
    static const VkDeviceSize cap = []() -> VkDeviceSize {
      const char *e = vcfg("VIPLE_TEST_B_BAR_MB");
      if (!e || !e[0]) return (VkDeviceSize) 0;
      char *end = nullptr;
      const long long mb = std::strtoll(e, &end, 10);
      if (end == e || mb <= 0) return (VkDeviceSize) 0;
      logfmt("test hook VIPLE_TEST_B_BAR_MB=%lld enabled: treating second GPU small BAR heap as %lld MB", mb, mb);
      return (VkDeviceSize) mb * 1024ull * 1024ull;
    }();
    return cap;
  }

  void seen_dev(VkDevice d) {
    if (d && !g.dev_app) {
      g.dev_app = d;
      if (g.dev_a && d != g.dev_a) logf("應用程式後續呼叫的 VkDevice 與 CreateDevice 回傳的不同（loader 包裝）。A 的主動呼叫改用這個 handle");
    }
  }

  VkDevice devA() { return g.dev_app ? g.dev_app : g.dev_a; }

  void ensure_b();
  void bind_b_queues();
  void note_app_queue(VkQueue q, uint32_t fam, uint32_t idx, VkDeviceQueueCreateFlags flags);
  void map_app_queue_b(VkQueue q, uint32_t fam, uint32_t idx, VkDeviceQueueCreateFlags flags);
  VkQueue a_queue_for_fam(uint32_t fam, VkQueue fallback);
  VkQueue b_queue_for_fam(uint32_t fam, uint32_t idx);
  void dump_stats();
  void init_split();
  void boost_b_extensions();
  void resolve_b_entrypoints();
  void capture_device_features(const void *pnext);
  size_t feat_struct_size(VkStructureType t);
  void *filter_pipe_pnext(const void *pnext, std::vector<std::vector<uint8_t>> &store);
  // 異色瞳不對稱：弱卡那隻眼只降周邊的著色密度（viple_layer_vrs.inc）
  bool vrs_ok();
  // 弱卡的多重取樣上限（VIPLE_MIRROR_ASYM_MSAA）：第二張卡的影像、pipeline、動態倍數一律過這個，三者才一致
  void asym_ms_init();
  uint32_t asym_ms_cap();
  VkSampleCountFlagBits asym_ms(VkSampleCountFlagBits n);
  struct AsymStage {  // pipeline 的階段直接帶著 SPIR-V 時，改寫後的那一份（活到建完 pipeline）
    std::vector<uint32_t> code;
    VkShaderModuleCreateInfo ci {};
  };
  void asym_stage(VkPipelineShaderStageCreateInfo &s, std::vector<std::unique_ptr<AsymStage>> &store);
  VkResult asym_module(const VkShaderModuleCreateInfo *ci, VkShaderModule *out);
  void asym_module_gone(uint64_t b);
  void vrs_enable_b(VkDeviceCreateInfo &ci, VkPhysicalDeviceFragmentShadingRateFeaturesKHR &f);
  void vrs_pipe(VkGraphicsPipelineCreateInfo &bi, std::vector<std::vector<uint8_t>> &store);
  void vrs_frame_begin(Cb *c);
  void vrs_asym_note_done(uint64_t tick, int eye, uint64_t t);  // 擷取背景執行緒回報某張卡某一幀完成（拿著 g.mu）
  void vrs_attach(Cb *c, const VkRenderingInfo *info, VkRenderingInfo &bi, VkRenderingFragmentShadingRateAttachmentInfoKHR &fsr);
  void vrs_flush(VkQueue queue, VkQueue qb);
  void vrs_stats(double df);
  int draw_side(Cb *c);
  void note_desc_images(const VkWriteDescriptorSet &w);
  void bind_flush(Cb *c, bool a, bool b);
  VkDescriptorSet set_b_of(VkDescriptorSet x);
  void bpool_free(BPool *b);
  void spirv_cs_info(const uint32_t *w, size_t n, CsModInfo &out);
  void cs_note_pipe(VkPipeline p, const VkComputePipelineCreateInfo &ci);
  int cs_dispatch_route(Cb *c, uint8_t kind, uint32_t gx, uint32_t gy, uint32_t gz, bool *from_cs_split);
  void cs_split_end_frame();
  void cs_split_on_eye_rp();
  void cs_split_destroy();
  void cs_check_gfx_reads(Cb *c);
  void cs_revoke_scratch_img(uint64_t key, Img &im, const char *why);
  void cs_mark_scratch_img(Img &im, uint64_t pipe);
  void cs_scratch_gone(Img &im);
  void cs_note_bv(uint64_t bv, const VkBufferViewCreateInfo *ci);
  void cs_forget_bv(uint64_t bv);
  void cs_note_desc_bufs(const VkWriteDescriptorSet &w);
  void cs_settle_bufs(SetRec &r);
  void cs_forget_set_bufs(const SetRec *r);
  void cs_copy_set_bufs(const SetRec *src, const SetRec *dst, uint32_t k0, uint32_t d0, uint32_t count);
  void set_each_img(VkDescriptorSet s, const std::function<void(bool, const ImgSub &)> &fn);
  void obj_new(int kind, uint64_t h);
  void obj_dead(int kind, uint64_t h);
  VKAPI_ATTR VkResult VKAPI_CALL CreateDSL(VkDevice dev, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *ac, VkDescriptorSetLayout *out);
  VKAPI_ATTR void VKAPI_CALL DestroyDSL(VkDevice dev, VkDescriptorSetLayout h, const VkAllocationCallbacks *ac);
  VKAPI_ATTR void VKAPI_CALL CmdBindSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info);
  VKAPI_ATTR void VKAPI_CALL CmdBindSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet *sets, uint32_t nd, const uint32_t *dyn);
  void note_img_layout(VkImage img, VkImageLayout layout);
  void mark_dirty_img(VkImage img);
  void mark_complete_img(VkImage img);
  void note_clear_img(VkImage img);
  bool bound_samples(const Cb *c, bool want_dirty, bool want_complete);
  bool image_is_dirty(VkImage img);
  void split_prepare_read(std::unique_lock<DevMu> &lk, Cb *c, VkCommandBuffer app, VkImage extra);
  void align_read_layout(VkCommandBuffer cb, VkImage img, VkImageLayout want);
  void prepare_transfer_read(VkCommandBuffer cb, VkImage img, VkImageLayout *layout);
  void note_present_interval();
  VkResult present_proxy(std::unique_lock<DevMu> &lk, VkQueue queue, const VkPresentInfoKHR *pi);
  void spec_destroy_all();
  bool s1_draw_flags(Cb *c, bool *to_a, bool *to_b);
  void s1_note_present_src(VkImage src, VkImage dst);
  void s1_capture_present(std::unique_lock<DevMu> &lk, VkQueue queue);
  std::vector<std::string> s1_stats_lines();
  uint64_t split_wait_ns();

  // ---------------------------------------------------------------- 多 pass 立體（viple_layer_mp.inc）
  struct MpGlobal {
    int mode = -1;  // 0 關、1 分眼、2 只記錄
    bool prop = false, ring_made = false;
    uint32_t ring_rebuilds = 0;  // XR swapchain 換尺寸／格式時重建擷取環的次數（無永久上限，受冷卻時間節流）
    uint64_t last_rebuild_ns = 0;
    uint32_t pend_w = 0, pend_h = 0;
    VkFormat pend_fmt = VK_FORMAT_UNDEFINED;
    uint32_t pend_stable = 0;
    uint64_t last_pend_tick = ~0ull;
    MpScaleLog scale_log;
    uint64_t skip_frames = 0, skip_log_ns = 0;
    uint64_t scale_tmp_log_ns = 0;
    uint32_t scale_tmp_fails = 0;  // §DUAL-BFAIL-RING：第二張卡的縮放暫存圖連續配不到幾次、從哪時開始（配到就歸零）
    uint64_t scale_tmp_fail_t0 = 0;
    uint32_t ring_fails = 0;
    uint64_t ring_fail_t0 = 0, ring_retry_at = 0;
    // §DUAL-RING-EARLY：換尺寸時新的擷取影像配不出來幾次、多久之後再試（配到就歸零）；rebuild_pre＝新的已經建好、等舊環放掉
    uint32_t rebuild_fails = 0;
    uint64_t rebuild_block_until = 0;
    bool rebuild_pre = false;
    std::atomic<bool> sbs {false};  // 這款遊戲把兩眼並排畫在同一張貼圖（見 mp_sbs_set）：畫進「眼睛 RT 尺寸」的繪圖層改照 viewport 在左半或右半分眼
    uint64_t log_from = 0, log_n = 0;
    std::atomic<uint64_t> frame {0};  // 兩眼都複製進 XR swapchain 的次數
    uint32_t seq = 0, tag_logs = 0;
    // §SBS-ISR 診斷（SBS xfer／SBS-ISR clip）的限流計數：並排尺寸換了（mp_sbs_set）就歸零重印。
    // Moss II 開場先有 3 秒 4320x2160 的並排貼圖、之後才換成 3975x1988，固定只印前 8 筆會全花在開場
    std::atomic<uint32_t> sbs_xfer_logs {0}, sbs_isr_logs {0};
    uint64_t n_side[3] {}, s_side[3] {};
    std::atomic<uint64_t> n_side_eye {0}, n_side_noneye {0};  // 只送一張卡的 draw：因逐眼路由／因非眼別原因（旁觀、前置跳過、退單卡等）
    uint64_t s_side_eye = 0, s_side_noneye = 0;
    std::atomic<uint64_t> n_side_half {0};  // §SBS-ISR：兩張卡都錄、各用 scissor 夾成自己那一眼的 draw
    uint64_t s_side_half = 0;
    std::atomic<uint64_t> n_cs_half {0};    // §SBS-CS-SPLIT：只送給負責那眼的 compute dispatch
    uint64_t s_cs_half = 0;
    uint64_t n_eye[3] {}, s_eye[3] {};  // 依這一層繪圖屬於哪一眼算的 draw 數（左、右、其他）
    uint64_t mispredicts = 0, predicts = 0, trusted = 0;
    uint32_t trust_at = 10;
    int verify = 0;  // 1＝第一張卡兩眼都畫、2＝第二張卡兩眼都畫（同一幀逐像素核對用）
    uint64_t caps = 0, connects = 0, disconnects = 0, connect_fails = 0, last_tick = ~0ull;
    uint64_t reconnect_at = 0, stat_ns = 0, stat_frame = 0;
    MpCapResetKind cap_reset_kind = MpCapResetKind::Disconnect;  // 這次的重置是計畫內重建還是真的斷線
    uint32_t connect_attempts = 0;  ///< 這次重置以來連過幾次（連不上時用來決定要不要沿用 0.5 秒）
    uint64_t pend_sc = 0;
    uint64_t pend_eye_sc[2] {};  // 每眼一個 XR swapchain 時，左／右眼各自的 swapchain 影像（兩個都有才走這條；否則照 pend_sc 的兩層）
    uint8_t pend_mask = 0;
    std::atomic<bool> cap_broken {false};
    // §DUAL-TAINT：擷取時「B 這一幀用到沒同步的內容」的統計
    uint32_t taint_carry = 0, taint_logs = 0, taint_run = 0;  // taint_run：連續不送了幾幀
    uint64_t taint_n = 0, taint_drop = 0;
    // 12-16：不送的比例上限。這個機制是替「偶發的一兩幀」設計的；某款遊戲穩定地一直踩到（判斷有誤、或它本來就這樣畫）時，
    // 繼續丟只會讓送出幀率掉一截。每 kTaintWin 張擷取幀算一次，連續兩段都不送超過 kTaintWinMax 張才整場改成只記 log
    //（開場與換場景時短暫連續踩到是正常的，只看一段會把之後的保護也關掉）。
    uint32_t taint_win_frames = 0, taint_win_drops = 0, taint_bad_wins = 0;
    bool taint_off = false;
    // §DUAL-BFAIL
    std::atomic<int> inject {0};  // 開發用注入正在作用的種類（DevFault；0＝沒有）
    SplitStopGate stop_gate;      // 停分眼之後，第一張卡完整畫過一幀兩眼才送
    bool frame_old = false;       // 這一幀送出過停分眼之前開始錄的 command buffer（拿著 g.mu 才讀寫）
    // §DUAL-VERIFY：server 要求立刻核對一次（LayerCmd::VerifyNow 的序號；0＝沒有）。核對那邊讀了要清掉
    std::atomic<uint32_t> verify_req {0};
    uint32_t pv_win_frames = 0;  // 這個 MP-STAT 視窗裡有幾幀在核對
    viple_dual_thread_wait::Table::Snapshot tw_prev {};  // §THREAD-WAIT：上一個 MP-STAT 視窗的快照（持有 g_mp 的那把鎖才讀寫）
    bool tw_prev_valid = false;
  };
  MpGlobal g_mp;
#include "viple_layer_capture_status.inc"  // §VR-CAP-WAIT：第 N 幀左右兩張卡的擷取完成狀態
  // §DUAL-TAINT（2026-12-14）：B 這一幀讀到沒有內容的影像（延後配置、旁觀鏡頭改回、clear 沒補到…）。
  // command buffer 帶著原因位元，送出時（s1b_submit2）收進 g_vs_taint_sub，擷取（mp_present）時取走；
  // 不知道是哪條 command buffer 的放 g_vs_taint_glob（這一次與下一次擷取都算）。
  std::atomic<uint32_t> g_vs_taint_sub {0}, g_vs_taint_glob {0};
  int mp_mode();
  bool mp_is_sc(uint64_t key);
  void mp_note_xfer(Cb *c, VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, VkOffset3D src_off, uint32_t w, uint32_t h, const char *kind);
  void mp_begin_rp(Cb *c, const VkRenderingInfo *info);
  void mp_end_rp(Cb *c);
  void mp_present(std::unique_lock<DevMu> &lk, VkQueue queue, uint64_t sc, const uint64_t eye_sc[2]);
  // §DUAL-VERIFY（viple_layer_verify.inc）
  std::atomic<int> g_pv_fault {0};  // 開發用注入：0 沒有、1 badeye、2 stale
  bool pv_fault_hit(Cb *c);
  void pv_frame();
  void pv_frame_taint();
  void pv_capture(VkQueue queue, const Img *ims, const uint64_t *key, const uint32_t *layer, const VkImageLayout *lays, const int32_t *sx, const int32_t *sy, uint32_t w, uint32_t h);
  void pv_stop();
  void pv_drop(bool on_b, VkDevice dev);
  void pv_free();

  // ---------------------------------------------------------------- 一次繪製畫兩眼的偵查（viple_layer_mvs.inc，只記錄）
  struct MvsGlobal {
    static constexpr int kN = 18;
    int on = -1;
    std::mutex mu;
    std::unordered_map<uint64_t, uint32_t> mod, pipe;  // shader module／pipeline → 旗標
    std::unordered_map<uint64_t, bool> dump_seen;
    std::string dump_dir;
    uint32_t dumped = 0, dumped_plain = 0, pipe_logs = 0;
    uint64_t n_mod = 0, n_mod_layer = 0, n_mod_view = 0, n_pipe = 0, n_pipe_layer = 0, n_pipe_view = 0, n_pipe_lib = 0;
    std::atomic<uint64_t> c[kN] {};
    std::atomic<uint64_t> stat_ns {0};
    uint64_t stat_frame = 0, stat_present = 0;
    // 分眼（viple_layer_mvx.inc）
    int split = -1;  // 1＝一次畫兩眼的 draw 也分眼
    struct EyePipe {
      VkPipeline a = VK_NULL_HANDLE, b = VK_NULL_HANDLE;
      uint8_t kind = 0;
    };
    std::unordered_map<uint64_t, EyePipe> eye_pipe;                // 應用程式的 pipeline → 單眼版
    std::unordered_map<uint64_t, std::vector<uint32_t>> mod_code;  // 寫 gl_Layer 的 vertex shader module → SPIR-V（建單眼版時改寫）
    std::atomic<uint32_t> n_eye_pipe {0};
    std::atomic<bool> mv_ok {true};
    std::atomic<uint64_t> learn_until {600};
    uint64_t n_rw_ok = 0, n_rw_fail = 0, n_pk_inst = 0, n_pk_mv = 0, n_pk_fail = 0, n_arr = 0, n_arr_bad = 0, n_dep = 0, mark_logs = 0, rw_logs = 0;
    static constexpr uint64_t kDepPendMax = 300;   // 深度取樣待定超過 300 幀仍未認定就保守標壞
    static constexpr uint64_t kDepStable = 30;     // 眼睛陣列集合連續 30 幀沒變動才算穩定
    std::atomic<uint64_t> last_mark_f {0}, n_dep_bad {0};  // 眼睛陣列最近一次認定的幀；深度候選被標壞的數量
    std::atomic<int> n_depc {0};              // 目前存活的 2 層深度陣列（深度候選）數；0 時每筆 draw 的深度取樣檢查直接略過
    std::atomic<uint64_t> n_dep_rev {0}, dep_logs {0};  // 被非分眼用途撤回的深度眼睛陣列數；非分眼取樣的 log 次數
    static constexpr int kS = 10;
    std::atomic<uint64_t> s[kS] {};  // 0 分眼的立體 RP、1 沒分的立體 RP、2 分眼的 draw、3 立體 RP 裡沒有單眼版的 draw、4 逐層 RP 左、5 逐層 RP 右、6 multiview 不合的 draw、7 query 期間不分的 draw、8 因不可分附件沒分的立體 RP
    uint64_t sp_frame = 0;
    std::string eyedump_dir;
    uint64_t eyedump_from = 0, eyedump_n = 0;
  };
  MvsGlobal g_mvs;
  struct MvsAt {  // 一層繪圖的一個附件（mp_begin_rp 與 mvs_rp_decide 共用）
    uint64_t key;
    Img *im;
    bool resolve, depth;
    uint32_t base, n;
    int of;  // resolve：是哪一個 attachment 的 resolve 目標
  };
  bool mvs_need();
  VkPipeline mvs_pipe_for(Cb *c, const BindRec &r, bool on_b);
  void mvs_note_xfer(uint64_t skey, Img &src, uint64_t dkey, Img &dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, bool dst_is_sc);
  void mvs_note_resolve(VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds);
  void mvs_split_stats(double frames);
  void mvs_bind(Cb *c, VkPipeline pipe);
  void mvs_pipe_eye(VkDevice dev_a, VkPipeline app, const VkGraphicsPipelineCreateInfo &ci, const VkGraphicsPipelineCreateInfo *bi, uint32_t pf, int64_t rp_vm = -1);
  void mvs_pipe_gone(VkDevice dev_a, VkPipeline app);
  bool mvs_draw_state(Cb *c);
  void mvs_depth_draw(Cb *c);
  void mvs_dep_compute(Cb *c);
  void mvs_dep_img_use(VkImage img, const char *why);
  void mvs_rp_decide(Cb *c, const VkRenderingInfo *info, MvsAt *at, int n);
  void mvs_eyedump(VkQueue queue, const Img &im, uint64_t sc, VkImageLayout lay);
  bool mvs_on();
  void mvs_mod_new(uint64_t key, const uint32_t *w, size_t n);
  uint32_t mvs_pipe_flags(VkPipeline p);
  uint32_t mvs_pipe_new_f(uint64_t key, const VkGraphicsPipelineCreateInfo &ci);
  void mvs_draw(Cb *c, uint32_t inst, uint32_t first_inst, int kind);
  void mvs_rp(Cb *c, const VkRenderingInfo *info);

  // ---------------------------------------------------------------- 第二張卡的顯存節省（viple_layer_vsave.inc）
  struct GenTx;
  bool vs_defer_alloc(uint64_t img_key, VkDeviceSize sz, uint32_t ty);
  bool vs_no_replay();
  bool vs_bda_ignore();
  void vs_note_bind(uint64_t img_key, uint64_t mem_key, VkDeviceSize off);
  bool vs_view_defer(uint64_t view_key, const VkImageViewCreateInfo *ci);
  void vs_view_gone(uint64_t view_key, uint64_t img_key);
  void vs_image_gone(uint64_t img_key, Img &im);
  bool vs_materialize(uint64_t key, const char *why);
  bool vs_xfer(Cb *c, VkImage src, VkImage dst, VkImageLayout dst_layout, const char *why);
  bool vs_clear(VkImage img, const VkClearColorValue *cc, const VkClearDepthStencilValue *cds);
  bool vs_bar_skip(VkImage img);
  VkImage vs_gen_img(GenTx &t, VkImage x);
  VkImageView vs_gen_view(VkImageView x);
  void vs_gen_skip(const char *name);
  void vs_desc_seg(SetRec &r, const uint64_t *A, uint32_t sg);
  void vs_bind_ctx(Cb *c, const BindRec *r);
  bool vs_ph_ctx();
  void vs_taint_xfb(Cb *c);
  void vs_ph_hit(SetRec &r);
  void vs_settle_mark(bool on, bool used);
  bool vs_rp(Cb *c, const VkRenderingInfo *info);
  void vs_rp_need(Cb *c, const VkRenderingInfo *info);
  void vs_stats();
  void vs_forget_instance(VkInstance inst);
  // §DUAL-SHARED 從別的裝置匯入的影像（viple_layer_shared.inc）
  inline bool shr_any() { return g.shr_n.load(std::memory_order_relaxed) > 0; }
  void shr_bind_img(uint64_t key, Img &im);
  void shr_image_gone();
  void shr_note(Cb *c, uint64_t key, uint8_t fl);
  void shr_note_xfer(Cb *c, VkImage src, VkImage dst);
  void shr_note_push(Cb *c);
  void shr_note_rp(Cb *c, const VkRenderingInfo *info);
  void shr_desc_seg(SetRec &r, const uint64_t *A, uint32_t sg, bool fresh);
  // §DUAL-QUAD 平面層（viple_layer_quad.inc）
  void qd_release();
  void qd_release_old();
  bool qd_hold(uint64_t tick, uint32_t slot, VkQueue queue);
  void qd_image_gone(uint64_t key);
  void qd_drop(bool on_b, VkDevice dev);
  void qd_free();
  void shr_desc_now(uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *cp);
  void shr_bind(Cb *c, const BindRec &r);
  uint32_t shr_sync(VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, bool wait_first);
  void shr_orphan();
  void shr_destroy();
  // §EP-SKIP 另一眼的前置繪圖層不在 B 畫（viple_layer_ep.inc）
  bool ep_rp(Cb *c, const VkRenderingInfo *info, bool vs_skip);
  void ep_end_rp(Cb *c);
  void ep_bind(Cb *c, const BindRec &r);
  void ep_push(Cb *c);
  void ep_xfer(Cb *c, VkImage src, VkImage dst);
  void ep_clear(Cb *c, VkImage img, uint32_t n, const VkImageSubresourceRange *ranges);
  void ep_gen_img(VkImage x);
  void ep_image_gone(Img &im);
  void ep_cb_close(Cb *c, bool ended);
  void ep_disable(const char *why);
  void ep_legacy_rp(Cb *c);
  // §EYE-INTER 中間貼圖往回推是哪一眼（viple_layer_inter.inc）
  void ei_rp(Cb *c, const VkRenderingInfo *info);
  void ei_end_rp(Cb *c);
  void ei_b_fail(Cb *c);
  void ei_draw(Cb *c);
  int ei_dispatch(Cb *c, uint32_t mask, int kind, uint32_t gx, uint32_t gy, uint32_t gz, int cs_eye);
  void ei_other(Cb *c, VkImage x, uint16_t why);
  void ei_gen_img(VkImage x);
  void ei_legacy_rp(Cb *c, const Fb *fb);
  void ei_xfer(Cb *c, VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, uint32_t w, uint32_t h);
  void ei_clear(VkImage img, uint32_t n, const VkImageSubresourceRange *ranges);
  void ei_clear_att(Cb *c, uint32_t na, const VkClearAttachment *atts, uint32_t nr, const VkClearRect *rects);
  void ei_barrier(VkImage img, const VkImageSubresourceRange &r);
  void ei_cov_end(Cb *c);
  void ei_cut_end(Cb *c);
  int ei_cfg();
  void ei_note_module(uint64_t key, const uint32_t *code, size_t words);
  void ei_note_pipe(VkPipeline p, const VkGraphicsPipelineCreateInfo &ci);
  void ei_image_gone(uint64_t key);
  void ei_stop(const char *why);
  void ei_device_gone();
  void ei_stats(double df);
  void ei_cut_sent(Cb *c, uint64_t seq, bool b);
  void ei_cut_lost(uint64_t seq, bool b);
  void ei_cut_poll();
  bool ei_send_ok(State::CapFrame *f);
  // 切斷（VIPLE_MIRROR_INTER=2）的 query 與計數。內層鎖保護；fr 只在送出那邊用（外層鎖）
  struct EiCut {
    viple_dual_inter::CutSlots slots;
    VkQueryPool pool[2] {};  // 第一張卡、第二張卡
    bool failed = false, used = false;
    uint64_t fr = UINT64_MAX;  // 正在送的這一幀是第幾幀（UINT64_MAX＝錄它的時候沒在追蹤，兩張卡都畫了）
    uint64_t cur = UINT64_MAX, cur_seq = 0;  // 剛湊齊兩眼的那一幀、它的最後一筆送出
    uint32_t late = 0;  // 連續幾對要送的時候還沒核對完
    uint64_t held = 0;  // 擋下幾對
    int logs = 0;
  };
  extern EiCut g_eiq;
  extern thread_local int t_ei_hold;
  struct EiGenHold {  // 產生的 resolve 包裝：影像由 ei_xfer 處理
    EiGenHold() { t_ei_hold++; }
    ~EiGenHold() { t_ei_hold--; }
  };
  // §DUAL-NVK 原生 Vulkan 引擎的分眼（viple_layer_nvk.inc）。只在 g.nvk_log／g.nvk 成立時呼叫
  void nvk_stat(int i, uint64_t n);
  void nvk_give_up(const char *why, uint32_t reason = (uint32_t) viple_vr_ipc::DegradeReason::Unsupported);
  bool nvk_b_dead();
  // §DUAL-BFAIL 第二張卡中途壞掉（viple_layer_bfail.inc）
  BFault b_fault_now();
  bool b_dead();
  bool b_unused();
  bool b_fault_info(char (&why)[96], uint32_t *reason);
  bool b_inject_alloc();
  void b_inject_release();
  void b_fault_raise(BFault k, const char *where, int vr);
  void b_fault_raise_result(const char *where, VkResult r);
  VkResult b_wait_fence(VkFence f, VkFence fa, const std::atomic<bool> *a_flag = nullptr, bool judge = true);
  VkResult b_submit2(VkQueue qb, const VkSubmitInfo2 &si, VkFence fence, bool app);
  void b_cut();
  void b_fault_service();
  // §DUAL-VRAM-RESERVE：B 顯存滿改放系統記憶體的統計與 log
  void b_note_spill(VkDeviceSize sz) {
    const uint64_t k = g.b_spill_n.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t tot = g.b_spill_bytes.fetch_add(sz, std::memory_order_relaxed) + sz;
    if (k <= 8 || (k % 64) == 0)
      logfmt("[VIPLE-DUAL-SPILL] second GPU is full: %.1f MB block placed in system memory (total %.1f MB in %llu blocks)",
        (double) sz / 1048576.0, (double) tot / 1048576.0, (unsigned long long) k);
  }
  // §DUAL-VRAM-RESERVE：開發用覆寫 VIPLE_MIRROR_VRAM_HOLD_MB（0＝不佔位；未設或負數回 -1）
  int64_t own_hold_override_mb() {
    static const int64_t ov = []() -> int64_t {
      const char *e = vcfg("VIPLE_MIRROR_VRAM_HOLD_MB");
      if (!e || !e[0]) return -1;
      char *end = nullptr;
      const long long mb = std::strtoll(e, &end, 10);
      if (end == e || mb < 0) return -1;
      logfmt("[VIPLE-DUAL-HOLD] override VIPLE_MIRROR_VRAM_HOLD_MB=%lld MB", mb);
      return mb;
    }();
    return ov;
  }
  uint64_t own_hold_initial_mb() {
    const int64_t ov = own_hold_override_mb();
    if (ov >= 0) return (uint64_t) ov;
    const VkDeviceSize b_heap = viple_dual_memtype::largest_local_heap(g.mem_b);
    constexpr VkDeviceSize kGiB = 1024ull * 1024ull * 1024ull;
    if (b_heap >= 4 * kGiB) return 192;
    if (b_heap >= 2 * kGiB) return 96;
    return 0;
  }
  /// §DUAL-RING-EARLY：第二張卡的擷取影像已經先建好的裝置，開場的佔位只要建完擷取環之後的量（64 MB，留給縮放暫存圖）：
  /// 192 MB 是替擷取環留的，環已經在了
  uint64_t own_hold_start_mb() {
    const uint64_t mb = own_hold_initial_mb();
    return (g.pre_ring_b && mb > 64 && own_hold_override_mb() < 0) ? 64 : mb;
  }
  // 佔位整個行程只有一份（g_own_hold.mu 保護；它是葉鎖，拿著它不可以再拿 layer 其他的鎖）。Unity 遊戲常在同一個行程建
  // 兩個都帶第二張卡的裝置，其中一個不繪圖、活到場次結束：每個裝置各佔一份的話，不繪圖的那一份整場不會放掉，
  // 預留的 512 MB 就少了 192 MB（2026-12-20 審查；Tiny Flock、Dance Dash、Sword Trip、Toy Trains 的 log 都是兩個裝置）。
  // 誰先建好誰佔。要配擷取環／縮放暫存圖的裝置不管是誰佔的都放得掉（兩個裝置在同一張卡上，放掉的空間誰都用得到），
  // 配完由它自己佔回 64 MB。
  struct OwnHold {
    std::mutex mu;
    State *owner = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize bytes = 0;
    PFN_vkFreeMemory free_mem = nullptr;
    // 佔位的那個裝置自己收場（銷毀、停分眼）把佔位放掉了：同一個行程裡還在用第二張卡的裝置看到就補佔一份
    //（own_hold_retake_if_vacated）。不補的話，從這時到它建好擷取環為止整個行程沒有佔位
    std::atomic<bool> vacated {false};
  };
  OwnHold g_own_hold;
  // 以下佔位函式呼叫時都必須已拿著自己那個裝置的鎖（g.mu）
  void own_hold_take(uint64_t mb) {
    if (mb == 0 || !g.dev_b || g.split_off || g.b_failed || b_unused()) return;
    Disp &d = own_disp(true);
    if (!d.alloc_mem) return;
    const uint32_t ty = pick_type(g.mem_b, 0xFFFFFFFFu, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ty == UINT32_MAX || viple_dual_memtype::small_bar_type(g.mem_b, ty)) return;
    VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = (VkDeviceSize) mb * 1024ull * 1024ull;
    ai.memoryTypeIndex = ty;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = VK_SUCCESS;
    {
      std::lock_guard hl(g_own_hold.mu);
      if (g_own_hold.mem) return;  // 行程裡已經有一份（自己的或別的裝置的）
      r = d.alloc_mem(g.dev_b, &ai, nullptr, &mem);
      if (r == VK_SUCCESS && mem) {
        g_own_hold.owner = &g;
        g_own_hold.dev = g.dev_b;
        g_own_hold.mem = mem;
        g_own_hold.bytes = ai.allocationSize;
        g_own_hold.free_mem = d.free_mem;
      }
    }
    if (r == VK_SUCCESS && mem) {
      if (g.own_hold_take_logs++ < 16)
        logfmt("[VIPLE-DUAL-HOLD] second GPU: holding %llu MB for the capture images", (unsigned long long) mb);
    } else if (g.own_hold_fail_logs++ < 8) {
      logfmt("[VIPLE-DUAL-HOLD] second GPU: could not hold %llu MB (VkResult %d), continuing without it", (unsigned long long) mb, (int) r);
    }
  }
  /// @param any_owner 別的裝置佔的也放掉（要配擷取環／縮放暫存圖時用）；其餘的收場只放自己佔的
  void own_hold_forget();
  void own_hold_release(const char *why, VkDevice db_override = VK_NULL_HANDLE, bool any_owner = false) {
    // 自己的第二張卡卡住或已經切斷：不對同一張實體卡叫驅動，也不等別的裝置可能卡在釋放裡的那把鎖
    //（own_hold_forget 用 try_lock 就是為了不等；收場路徑上緊接著還會走到這裡，這裡等了一樣會卡住）
    if (g.b_gone || b_dead()) {
      own_hold_forget();
      return;
    }
    VkDeviceSize bytes = 0;
    bool other = false;
    {
      std::lock_guard hl(g_own_hold.mu);
      if (!g_own_hold.mem) return;
      other = g_own_hold.owner != &g;
      if (other) {
        // 佔的那個裝置的第二張卡卡住或遺失過：不可以再對它叫驅動（會卡住），留給它自己的收場丟掉
        if (!any_owner || !g_own_hold.owner || st_b_dead(g_own_hold.owner)) return;
        // 在鎖裡釋放：佔的那個裝置要銷毀時也得先進這把鎖，不會在我們叫驅動的中途把裝置關掉
        if (g_own_hold.dev && g_own_hold.free_mem) g_own_hold.free_mem(g_own_hold.dev, g_own_hold.mem, nullptr);
      } else {
        const VkDevice dev = db_override ? db_override : g.dev_b;
        if (dev && !g.b_gone) {
          Disp &d = own_disp(true);
          // 必須同步釋放，緊接著要配的擷取環／縮放暫存圖才用得到這塊空間
          if (d.free_mem) d.free_mem(dev, g_own_hold.mem, nullptr);
        }
      }
      bytes = g_own_hold.bytes;
      g_own_hold.owner = nullptr;
      g_own_hold.dev = VK_NULL_HANDLE;
      g_own_hold.mem = VK_NULL_HANDLE;
      g_own_hold.bytes = 0;
      g_own_hold.free_mem = nullptr;
      // 收場的釋放（不是為了配擷取環：那一種配完自己會佔回去）：留記號給同行程的其他裝置補佔
      if (!any_owner) g_own_hold.vacated.store(true, std::memory_order_relaxed);
    }
    if (g.own_hold_rel_logs++ < 8)
      logfmt("[VIPLE-DUAL-HOLD] released %llu MB (%s%s)", (unsigned long long) (bytes >> 20), why ? why : "", other ? ", held by another device of this process" : "");
  }
  /// 第二張卡切斷或遺失之後：自己佔的那一份不可以再對驅動釋放，只把紀錄丟掉（物件留到行程結束）。
  /// 用 try_lock：別的裝置剛好卡在對這張卡的釋放裡時不等它（等了遊戲會卡在結束的地方），紀錄留著也只是之後不再佔位
  void own_hold_forget() {
    std::unique_lock hl(g_own_hold.mu, std::try_to_lock);
    if (!hl.owns_lock() || g_own_hold.owner != &g) return;
    g_own_hold.owner = nullptr;
    g_own_hold.dev = VK_NULL_HANDLE;
    g_own_hold.mem = VK_NULL_HANDLE;
    g_own_hold.bytes = 0;
    g_own_hold.free_mem = nullptr;
  }
  void own_hold_refill() {
    if (!g.dev_b || g.split_off || g.b_failed || b_unused()) return;
    const uint64_t init_mb = own_hold_initial_mb();
    if (init_mb == 0) return;
    own_hold_take(init_mb < 64 ? init_mb : 64);
  }
  /// 佔位的裝置自己收場放掉之後，由還在用第二張卡的裝置補佔（AllocMem 每次進來看一眼；平常只是一次原子讀取）。
  /// 正在收場的那個裝置自己不會補（第二張卡已清掉、停了分眼或壞了）
  void own_hold_retake_if_vacated() {
    if (!g_own_hold.vacated.load(std::memory_order_relaxed)) return;
    if (!g.dev_b || g.split_off || g.b_failed || g.b_gone || b_unused() || b_dead()) return;
    if (!g_own_hold.vacated.exchange(false, std::memory_order_relaxed)) return;
    // 擷取環已經建好的話只留 64 MB（跟建完環之後佔回去的一樣多），還沒建就照開場的量
    if (g_mp.ring_made || g.cap_ready) own_hold_refill();
    else own_hold_take(own_hold_start_mb());
  }
  bool mp_dev_fault(bool capture);
  std::string vs_budget_text();  // viple_layer_vsave.inc：兩張卡目前的用量與預算（log 用）
  void nvk_enable_sync2(VkDeviceCreateInfo &ci, VkPhysicalDeviceSynchronization2Features &f);
  void nvk_log_exts();
  void nvk_log_pipe(const void *pnext);
  void nvk_log_alloc(const VkMemoryAllocateInfo *ci);
  void nvk_req(bool image, uint64_t key, VkMemoryRequirements *req);
  VkDeviceSize nvk_ded_size_a(VkDevice dev, const VkMemoryAllocateInfo *ci);
  bool nvk_bind_ok(bool image, uint64_t key, const Mem *m, VkDeviceSize off);
  VKAPI_ATTR void VKAPI_CALL ImgReq2(VkDevice dev, const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *req);
  VKAPI_ATTR void VKAPI_CALL BufReq2(VkDevice dev, const VkBufferMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *req);
  void nvk_note_rp(uint64_t key, const VkRenderPassCreateInfo *ci);
  void nvk_note_rp2(uint64_t key, const VkRenderPassCreateInfo2 *ci);
  int64_t nvk_pipe_vm(const VkGraphicsPipelineCreateInfo &ci);
  void nvk_rp_begin(Cb *c, const VkRenderPassBeginInfo *bi, VkSubpassContents contents);
  void nvk_rp_no_b(Cb *c, bool dead);
  void nvk_rp_end(Cb *c);
  void nvk_unsplit(Cb *c);
  void nvk_note_old(Cb *c, const VkRect2D &area, bool on_b);
  void nvk_sec_begin(Cb *c, const VkCommandBufferBeginInfo *bi);
  bool nvk_sec_idle(const Cb *s, int slot);
  void nvk_exec_sec(Cb *c, Cb *s, bool b_run);
  void nvk_on_submit(std::unique_lock<DevMu> &lk, uint32_t n, const VkSubmitInfo2 *si);
  VkImageLayout nvk_src_layout(const Img &im);
  void ep_stats(double df);
  // 逐 pass GPU 計時（viple_layer_rptime.inc）
  bool rptime_cfg();
  void rptime_reset_cb(Cb *c);
  void rptime_end_cb(Cb *c);
  void rptime_rp_begin(Cb *c, const VkRenderingInfo *info, bool to_a, bool to_b);
  void rptime_rp_begin_legacy(Cb *c, const VkRenderPassBeginInfo *bi, bool to_a, bool to_b);
  void rptime_rp_end(Cb *c, int side);
  void rptime_note_draw(Cb *c, bool to_a, bool to_b, bool isr_clip);
  void rptime_on_bind_compute(Cb *c, VkPipeline pipe);
  void rptime_flush_disp(Cb *c, int side);
  void rptime_disp_pre(Cb *c, int side, VkPipeline pipe, uint8_t rp_side, uint32_t gx, uint32_t gy, uint32_t gz);
  uint64_t rptime_copy_key(Cb *c, uint64_t src_key, uint64_t dst_key, uint8_t op_tag);
  void rptime_copy_begin(Cb *c, int side, uint64_t key, uint32_t w, uint32_t h, uint32_t layers, uint32_t count, uint8_t rp_side);
  void rptime_copy_end(Cb *c, int side);
  void rptime_exec_cmds(Cb *c, uint32_t n, const VkCommandBuffer *cbs);
  void rptime_collect_cb(Cb *c, int side, std::vector<std::shared_ptr<RpRec>> &out);
  void rptime_enqueue_done(int side, uint64_t frame, std::vector<std::shared_ptr<RpRec>> &recs);
  void rptime_poll(bool force_print = false);
  void rptime_destroy_dev(int side);

  // ---------------------------------------------------------------- 擷取環

  void drain_acks_x2() {
    for (int e = 0; e < 2; e++) {
      int fd = e == 0 ? g.cap_sock : g.cap_sock2;
      if (fd < 0) continue;
      for (;;) {
        viple_xr::AckMsg a {};
        ssize_t n = vos::conn_recv_nb(fd, &a, sizeof a);
        if (n == (ssize_t) sizeof a) {
          if (a.slot < 3 && a.epoch == g.cap_epoch) {
            g.ack_mask[a.slot] |= (uint8_t) (1u << e);
            if (g.ack_mask[a.slot] == 3) {
              g.slot_state[a.slot] = 0;
              g.ack_mask[a.slot] = 0;
              g.cap_ack_n++;
            }
          } else g.cap_ack_bad++;
          continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        g.cap_recv_other++;
        g.cap_last_errno = n < 0 ? errno : 0;
        g_mp.cap_broken.store(true);  // 接收端關了連線（client 斷線時 server 會拆掉 socket）：多 pass 模式會重連
        if (g.cap_recv_other <= 8) logfmt("擷取 recv 異常 eye=%d n=%zd errno=%d", e, n, n < 0 ? errno : 0);
        break;
      }
    }
  }

  void drain_acks() {
    if (g.proto_x2) {
      drain_acks_x2();
      return;
    }
    if (g.cap_sock < 0) return;
    for (;;) {
      viple_dual::AckMsg a {};
      ssize_t n = vos::conn_recv_nb(g.cap_sock, &a, sizeof a);
      if (n == (ssize_t) sizeof a) {
        if (a.slot < 3 && a.epoch == g.cap_epoch) {
          g.slot_state[a.slot] = 0;
          g.cap_ack_n++;
        } else g.cap_ack_bad++;
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      g.cap_recv_other++;
      g.cap_last_errno = n < 0 ? errno : 0;
      if (g.cap_recv_other <= 8)
        logfmt("擷取 recv 異常 n=%zd errno=%d（%s）", n, n < 0 ? errno : 0, n < 0 ? strerror(errno) : "長度不符");
      break;
    }
  }

  int cap_live_n() {
    int n = 0;
    for (auto &c : g.capq)
      if (c.live) n++;
    return n;
  }

  void cap_heartbeat(const char *why) {
    uint64_t oldest = 0;
    int pend_l = 0, pend_r = 0;
    for (auto &c : g.capq) {
      if (!c.live) continue;
      if (oldest == 0 || c.tick < oldest) oldest = c.tick;
      if (c.left_done && !c.right_done) pend_r++;
      if (c.right_done && !c.left_done) pend_l++;
    }
    logfmt("擷取 %s sent=%llu drops=%llu ack=%llu missL=%llu missR=%llu slot=%d,%d,%d live=%d oldest=%llu 等右=%d 等左=%d busy_drop=%llu full_drop=%llu recv_bad=%llu errno=%d",
      why, (unsigned long long) g.cap_sent, (unsigned long long) g.cap_drops, (unsigned long long) g.cap_ack_n,
      (unsigned long long) g.cap_mark_miss[0], (unsigned long long) g.cap_mark_miss[1],
      g.slot_state[0], g.slot_state[1], g.slot_state[2], cap_live_n(), (unsigned long long) oldest, pend_r, pend_l,
      (unsigned long long) g.cap_drop_busy, (unsigned long long) g.cap_drop_full, (unsigned long long) g.cap_recv_other, g.cap_last_errno);
  }

  State::CapFrame *cap_find(uint64_t tick) {
    for (auto &f : g.capq)
      if (f.live && f.tick == tick) return &f;
    return nullptr;
  }

  // 同一幀只計一次掉幀。左右眼各呼叫一次 cap_claim，第二次會看到同一個 tick。
  void note_cap_drop(uint64_t tick) {
    if (tick != 0 && tick == g.cap_drop_tick) return;
    g.cap_drop_tick = tick;
    if (g.cap_drop_first == 0) g.cap_drop_first = tick;
    g.cap_drop_last = tick;
    g.cap_drops++;
    if (cap_status_enabled()) cap_status_note_drop(tick);  // §VR-CAP-WAIT：被丟掉的幀沒有 fence，runtime 不可以等
  }

  // 右眼的拷貝比左眼晚一幀才在 GPU 上執行。CapFrame 只在「還沒送出」時佔名額；
  // 送出後影像槽改等 ack（slot_state==2），這一筆立刻還給 capq。
  // 跳過的幀不留在 capq，否則 8 格會被 skip 填滿，之後就算 ack 回來也無法再佔槽。
  State::CapFrame *cap_claim(uint64_t tick) {
    if (State::CapFrame *old = cap_find(tick)) return old;
    drain_acks();
    // 同一幀左眼已經失敗。即使剛才 drain 把 slot 騰出來，也不准右眼補佔。
    if (tick != 0 && tick == g.cap_fail_tick) {
      note_cap_drop(tick);
      return nullptr;
    }
    State::CapFrame *f = nullptr;
    for (auto &c : g.capq)
      if (!c.live) {
        f = &c;
        break;
      }
    if (!f) {
      for (auto &c : g.capq)
        if (!c.live || c.sent || c.skip) {
          c.live = false;
          if (!f) f = &c;
        }
    }
    if (!f) {
      g.cap_drop_full++;
      g.cap_fail_tick = tick;
      if (g.cap_drop_full <= 4 || g.cap_drop_full % 500 == 0) cap_heartbeat("capq滿");
      note_cap_drop(tick);
      return nullptr;
    }
    uint32_t s = (uint32_t) (tick % 3);
    if (g.slot_state[s] == 1) {
      // 上一輪佔了這個 slot 但沒送出。還有活著的 CapFrame 就代表拷貝可能還沒結束，不能搶。
      bool held = false;
      for (auto &c : g.capq)
        if (c.live && c.slot == s && c.tick != tick) held = true;
      if (!held) g.slot_state[s] = 0;
    }
    if (g.slot_state[s] != 0) {
      g.cap_drop_busy++;
      g.cap_fail_tick = tick;
      if (g.cap_drop_busy <= 4 || g.cap_drop_busy % 500 == 0) cap_heartbeat("slot忙");
      note_cap_drop(tick);
      return nullptr;
    }
    *f = {};
    f->live = true;
    f->tick = tick;
    f->slot = s;
    f->diag_claim = now_ns();
    g.slot_state[s] = 1;
    return f;
  }

  void timing_on_frame_locked(const State::CapFrame *f);

  void send_cap(State::CapFrame *f) {
    if (!f || f->sent || f->skip || !f->left_done || !f->right_done) return;
    if (!g.cap_ready || g.cap_sock < 0) {
      // 多 pass／一次畫兩眼：連線不在了還拷完的幀要把槽放掉，不然三個槽一下就佔滿、之後每一幀都等不到空槽；有連過就排一次重連
      // §REVIEW-1215 R031：不修——eye 模式（mode 0）照舊不放槽、不排重連；它的連線關了就是收場（見 DevWait），改了會動到收場後的擷取狀態
      if (g_mp.mode == 1) {
        g.slot_state[f->slot] = 0;
        f->skip = true;
        f->live = false;
        note_cap_drop(f->tick);
        if (g.cap_ready) g_mp.cap_broken.store(true);
      }
      return;
    }
    if (!ei_send_ok(f)) {  // §EYE-INTER 切斷：這一對有一筆「當成蓋滿」的 draw 沒有蓋滿或還沒核對完，兩眼都不送
      g.slot_state[f->slot] = 0;
      f->skip = true;
      f->live = false;
      note_cap_drop(f->tick);
      return;
    }
    // §VR-CAP-WAIT：runtime 在 xrWaitFrame 等這格的時間（依 tick 寫在共用狀態）；送 FrameMsg 時從 t_submit 扣回，
    // 讓 server 的自動算圖比例看到「等待＋複製」的成本，不會因為佇列變淺誤以為顯示卡變閒而升階。
    const int64_t cap_wait_ns = cap_status_enabled() ? cap_status_wait_ns(f->tick) : 0;
    if (g.proto_x2) {
      g.ack_mask[f->slot] = 0;
      for (int e = 0; e < 2; e++) {
        viple_xr::FrameMsg xm {};
        xm.tick = f->tick;
        xm.epoch = g.cap_epoch;
        xm.slot = f->slot;
        xm.t_submit_ns = viple_xr::capture_wait_adjusted_submit_ns(f->t_claim ? f->t_claim : f->t_sub[e], cap_wait_ns);
        xm.t_ready_ns = f->t_sub[e];  // OUT=local：t_sub 記的是這一眼的 fence 第一次看到完成的時刻
        int fd = e == 0 ? g.cap_sock : g.cap_sock2;
        if (vos::conn_send(fd, &xm, sizeof xm) != (ssize_t) sizeof xm) {
          // 左眼已送、右眼失敗時這一格兩邊都不會 ack 齊：當成丟掉，接收端配不到對就不編
          g.slot_state[f->slot] = 0;
          f->skip = true;
          f->live = false;
          note_cap_drop(f->tick);
          logfmt("送 VXR1 FrameMsg 失敗 eye=%d errno=%d", e, errno);
          g_mp.cap_broken.store(true);
          return;
        }
      }
      g.slot_state[f->slot] = 2;
      f->sent = true;
      f->live = false;
      g.cap_sent++;
      timing_on_frame_locked(f);
      if (g.cap_sent % 500 == 0) cap_heartbeat("送出");
      return;
    }
    viple_dual::FrameMsg fm {};
    fm.tick = f->tick;
    fm.epoch = g.cap_epoch;
    fm.slot = f->slot;
    // §DUAL-SWAP-EYES：VXR2 的位置就是眼別，t_submit_ns 照 send_init 的 wire 順序放（對調時互換）；不對調與原來相同
    fm.t_submit_ns[vswap::wire_index(0, swap_eyes_on_cached())] = viple_xr::capture_wait_adjusted_submit_ns(f->t_sub[0], cap_wait_ns);
    fm.t_submit_ns[vswap::wire_index(1, swap_eyes_on_cached())] = viple_xr::capture_wait_adjusted_submit_ns(f->t_sub[1], cap_wait_ns);
    int64_t ready = (int64_t) now_ns();
    fm.t_ready_ns[0] = fm.t_ready_ns[1] = ready;
    if (vos::conn_send(g.cap_sock, &fm, sizeof fm) != (ssize_t) sizeof fm) {
      g.slot_state[f->slot] = 0;
      f->skip = true;
      f->live = false;
      note_cap_drop(f->tick);
      logf("送 FrameMsg 失敗");
      return;
    }
    g.slot_state[f->slot] = 2;
    f->sent = true;
    f->live = false;
    g.cap_sent++;
    timing_on_frame_locked(f);
    if (g.cap_sent % 500 == 0) cap_heartbeat("送出");
  }

  void mark_eye_done(uint64_t tick, int eye, int64_t t_sub) {
    State::CapFrame *f = cap_find(tick);
    if (!f || f->skip) {
      if (tick && eye >= 0 && eye <= 1) {
        g.cap_mark_miss[eye]++;
        if (g.cap_mark_miss[eye] <= 6) logfmt("擷取 mark 找不到 tick=%llu eye=%d live=%d", (unsigned long long) tick, eye, cap_live_n());
      }
      return;
    }
    if (std::strcmp(g.timing_cap_path, "unknown") == 0) g.timing_cap_path = "eye_legacy";
    if (eye == 0) {
      f->left_done = true;
      if (!f->diag_done_a) f->diag_done_a = now_ns();
    }
    if (eye == 1) {
      f->right_done = true;
      if (!f->diag_done_b) f->diag_done_b = now_ns();
      // 右眼完成時，左眼的等待早就返回了。沒錄到左眼拷貝的幀不能再佔著 slot。
      if (!f->left_done && !f->left_copied) {
        g.cap_orphan++;
        if (g.cap_orphan <= 4) logfmt("擷取放掉只有右眼的 tick=%llu slot=%u", (unsigned long long) f->tick, f->slot);
        g.slot_state[f->slot] = 0;
        f->skip = true;
        f->live = false;
        note_cap_drop(f->tick);
        return;
      }
      if (!f->left_done && f->left_copied) f->left_done = true;
    }
    if (t_sub && eye >= 0 && eye <= 1 && f->t_sub[eye] == 0) f->t_sub[eye] = t_sub;
    send_cap(f);
  }

  struct ExportImgFail {
    const char *step = "";
    VkResult res = VK_SUCCESS;
    VkDeviceSize bytes = 0;
  };

  bool make_export_image(bool on_b, uint32_t w, uint32_t h, VkFormat fmt, VkImage *img, VkDeviceMemory *mem, VkDeviceSize *sz, ExportImgFail *fail = nullptr) {
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    const VkPhysicalDeviceMemoryProperties &mp = on_b ? g.mem_b : g.mem_a;
    const VkDeviceSize est = (VkDeviceSize) w * h * 4;
    if (!d.create_image || !d.alloc_mem || !d.bind_img || !d.img_req || !dev) {
      if (fail) *fail = {"missing_fn", VK_ERROR_EXTENSION_NOT_PRESENT, est};
      return false;
    }
    VkExternalMemoryImageCreateInfo emi {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    emi.handleTypes = vos::kExtMemType;  // Linux：OPAQUE_FD；Windows：OPAQUE_WIN32
    VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &emi;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage im = VK_NULL_HANDLE;
    VkResult r = d.create_image(dev, &ici, nullptr, &im);
    if (r != VK_SUCCESS) {
      if (fail) *fail = {"vkCreateImage", r, est};
      return false;
    }
    VkMemoryRequirements req {};
    d.img_req(dev, im, &req);
    uint32_t ty = pick_type(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ty == UINT32_MAX) {
      if (d.destroy_image) d.destroy_image(dev, im, nullptr);
      if (fail) *fail = {"pick_type", VK_ERROR_FEATURE_NOT_PRESENT, req.size};
      return false;
    }
    VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = im;
    VkExportMemoryAllocateInfo ex {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    ex.pNext = &ded;
    ex.handleTypes = vos::kExtMemType;
    VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &ex;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = ty;
    VkDeviceMemory mm = VK_NULL_HANDLE;
    r = d.alloc_mem(dev, &ai, nullptr, &mm);
    if (r != VK_SUCCESS) {
      if (d.destroy_image) d.destroy_image(dev, im, nullptr);
      if (fail) *fail = {"vkAllocateMemory", r, req.size};
      return false;
    }
    r = d.bind_img(dev, im, mm, 0);
    if (r != VK_SUCCESS) {
      if (d.destroy_image) d.destroy_image(dev, im, nullptr);
      if (d.free_mem) d.free_mem(dev, mm, nullptr);
      if (fail) *fail = {"vkBindImageMemory", r, req.size};
      return false;
    }
    *img = im;
    *mem = mm;
    *sz = req.size;
    return true;
  }

  /// 建立 BlitScale sRGB 暫存圖（optimal tiling、TRANSFER_DST｜TRANSFER_SRC，不必匯出）
  bool make_scale_tmp_image(bool on_b, uint32_t w, uint32_t h, VkFormat fmt, VkImage *img, VkDeviceMemory *mem, ExportImgFail *fail = nullptr) {
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    const VkPhysicalDeviceMemoryProperties &mp = on_b ? g.mem_b : g.mem_a;
    const VkDeviceSize est = (VkDeviceSize) w * h * 4;
    if (!d.create_image || !d.alloc_mem || !d.bind_img || !d.img_req || !dev) {
      if (fail) *fail = {"missing_fn", VK_ERROR_EXTENSION_NOT_PRESENT, est};
      return false;
    }
    VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage im = VK_NULL_HANDLE;
    VkResult r = d.create_image(dev, &ici, nullptr, &im);
    if (r != VK_SUCCESS) {
      if (fail) *fail = {"vkCreateImage", r, est};
      return false;
    }
    VkMemoryRequirements req {};
    d.img_req(dev, im, &req);
    uint32_t ty = pick_type(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ty == UINT32_MAX) {
      if (d.destroy_image) d.destroy_image(dev, im, nullptr);
      if (fail) *fail = {"pick_type", VK_ERROR_FEATURE_NOT_PRESENT, req.size};
      return false;
    }
    VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = ty;
    VkDeviceMemory mm = VK_NULL_HANDLE;
    r = d.alloc_mem(dev, &ai, nullptr, &mm);
    if (r != VK_SUCCESS) {
      if (d.destroy_image) d.destroy_image(dev, im, nullptr);
      if (fail) *fail = {"vkAllocateMemory", r, req.size};
      return false;
    }
    r = d.bind_img(dev, im, mm, 0);
    if (r != VK_SUCCESS) {
      if (d.destroy_image) d.destroy_image(dev, im, nullptr);
      if (d.free_mem) d.free_mem(dev, mm, nullptr);
      if (fail) *fail = {"vkBindImageMemory", r, req.size};
      return false;
    }
    *img = im;
    *mem = mm;
    return true;
  }

  /// 釋放單眼的 BlitScale sRGB 暫存圖（依 t.on_b 決定所屬裝置；dev_override 用於關裝置時）
  void drop_scale_tmp_eye(int e, VkDevice dev_override = VK_NULL_HANDLE) {
    State::ScaleTmp &t = g.cap_scale_tmp[e];
    if (t.img || t.mem) {
      Disp &d = own_disp(t.on_b);
      VkDevice dev = dev_override ? dev_override : (t.on_b ? g.dev_b : devA());
      if (dev) {
        if (t.img && d.destroy_image) d.destroy_image(dev, t.img, nullptr);
        if (t.mem && d.free_mem) d.free_mem(dev, t.mem, nullptr);
      }
    }
    t = {};
  }

  /// 釋放兩眼的 BlitScale sRGB 暫存圖
  void drop_scale_tmp() {
    for (int e = 0; e < 2; e++) drop_scale_tmp_eye(e);
  }

  /// 釋放兩張卡上已建立的擷取環影像與記憶體（含部分建立失敗時的清理）
  void drop_cap_ring_slots() {
    drop_scale_tmp();
    for (int e = 0; e < 2; e++) {
      const bool on_b = cap_on_b(e);
      Disp &d = own_disp(on_b);
      VkDevice dev = on_b ? g.dev_b : devA();
      for (int s = 0; s < 3; s++) {
        if (g.cap_img[e][s] && d.destroy_image) d.destroy_image(dev, g.cap_img[e][s], nullptr);
        if (g.cap_mem[e][s]) vos::export_forget(dev, g.cap_mem[e][s]);
        if (g.cap_mem[e][s] && d.free_mem) d.free_mem(dev, g.cap_mem[e][s], nullptr);
        g.cap_img[e][s] = VK_NULL_HANDLE;
        g.cap_mem[e][s] = VK_NULL_HANDLE;
        g.cap_size[e][s] = 0;
        g.cap_layout[e][s] = VK_IMAGE_LAYOUT_UNDEFINED;
      }
    }
  }

  // ── §DUAL-RING-EARLY：擷取影像趁兩張卡還空著先建好 ─────────────────────────────
  // 擷取環的影像要能匯出給 server。遊戲把顯示卡用到超過系統給這個行程的預算之後，一般的記憶體還配得到、能匯出的卻配不到
  //（2026-12-20 host：Assetto Corsa Competizione 在 6 GB 的第二張卡上用到 6.0 GB、預算 5.2 GB；放掉 192 MB 或 1 GB 的佔位結果
  // 都一樣，每秒重試、31 次後改回一張卡）。第一張卡被用滿時也一樣，而且它配不到沒有退路（一直重試、頭盔沒有畫面）。
  // 所以不等第一幀：第二張卡的裝置一建好，就照 server 給的每眼尺寸（VIPLE_MIRROR_EYE_PX）在兩張卡各把兩種環格式的 3 張
  // 都建好放著。建擷取環時尺寸對得上直接拿來用；尺寸不同、新的又配不到時照樣拿來用，每一幀縮放著放進去。
  // 換尺寸重建也改成「新的先建好才放舊的」（mp_ensure_ring）。
  //
  // 登記是整個行程共用的，兩張卡各一份、各一把鎖（都是葉鎖：拿著它不可以再拿 layer 其他的鎖）。分開是為了第二張卡卡住時，
  // 放第一張卡那一份的人不會被它拖住。同一個行程有兩個帶第二張卡的裝置時各建各的；其中一個的擷取環就位之後把所有沒用到的
  // 都放掉——影像屬於建它的那個裝置，別的裝置拿不去用，留著只是佔顯示記憶體。別的裝置的也在鎖裡放：那個裝置要關之前
  // 得先進同一把鎖把自己那一組拿掉，不會在我們叫驅動的中途把裝置關掉。
  struct PreRingSet {
    State *owner = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    PFN_vkDestroyImage destroy_image = nullptr;
    PFN_vkFreeMemory free_mem = nullptr;
    VkImage img[2][3] {};  ///< [0]＝B8G8R8A8_UNORM、[1]＝R8G8B8A8_UNORM（擷取環只會是這兩種，見 mp_capture）
    VkDeviceMemory mem[2][3] {};
    VkDeviceSize size[2][3] {};
    bool have[2] {};
    uint32_t w = 0, h = 0;
  };
  struct PreRings {
    std::mutex mu;
    std::vector<PreRingSet> sets;
  };
  PreRings g_pre_rings[2];  ///< [0]＝第一張卡、[1]＝第二張卡
  inline int pre_ring_idx(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM ? 0 : (f == VK_FORMAT_R8G8B8A8_UNORM ? 1 : -1); }
  inline VkFormat pre_ring_fmt(int i) { return i == 0 ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM; }
  /// 自己的第二張卡還能不能叫驅動（卡住或切斷之後 own_disp(true) 都換成空的了，登記裡留的是真的驅動函式，不可以再叫）
  inline bool pre_ring_b_callable() { return !(g.b_gone || b_dead()); }

  /// 放掉一組。呼叫端拿著那張卡的登記鎖。call_driver＝false：那個裝置的這張卡不可以再叫驅動，只把紀錄丟掉。回位元組數
  VkDeviceSize pre_ring_free_locked(PreRingSet &ps, bool call_driver) {
    VkDeviceSize bytes = 0;
    for (int i = 0; i < 2; i++) {
      if (!ps.have[i]) continue;
      for (int s = 0; s < 3; s++) {
        bytes += ps.size[i][s];
        if (call_driver && ps.dev) {
          if (ps.img[i][s] && ps.destroy_image) ps.destroy_image(ps.dev, ps.img[i][s], nullptr);
          if (ps.mem[i][s] && ps.free_mem) ps.free_mem(ps.dev, ps.mem[i][s], nullptr);
        }
        ps.img[i][s] = VK_NULL_HANDLE, ps.mem[i][s] = VK_NULL_HANDLE, ps.size[i][s] = 0;
      }
      ps.have[i] = false;
    }
    return bytes;
  }

  /// 放掉自己在一張卡上先建好的（關裝置、停分眼、第二張卡壞掉）。dev_override：關裝置時 g.dev_b 已經清掉也照樣放。
  /// 第二張卡卡住或已經切斷時只丟紀錄，而且不等鎖（別的裝置可能正卡在對這張卡的釋放裡，等了遊戲會卡在結束的地方；
  /// 沒拿到鎖就留著，別人看到這個裝置的第二張卡壞了也不會去叫驅動）。第一張卡的一定等到鎖：裝置關掉之後登記裡不可以還有它的東西
  void pre_ring_drop(int gpu, const char *why, VkDevice dev_override = VK_NULL_HANDLE) {
    const bool dead = gpu == 1 && !pre_ring_b_callable();
    VkDeviceSize bytes = 0;
    {
      std::unique_lock pl(g_pre_rings[gpu].mu, std::defer_lock);
      if (dead) {
        if (!pl.try_lock()) return;
      } else pl.lock();
      auto &v = g_pre_rings[gpu].sets;
      for (size_t i = 0; i < v.size(); i++) {
        if (v[i].owner != &g) continue;
        if (dev_override) v[i].dev = dev_override;
        bytes = pre_ring_free_locked(v[i], !dead);
        v.erase(v.begin() + (std::ptrdiff_t) i);
        break;
      }
    }
    if (bytes && why) logfmt("[VIPLE-DUAL-RING] %s GPU: released %.1f MB of capture images made ahead (%s)", gpu ? "second" : "first", (double) bytes / 1048576.0, why);
  }

  /// 在一張卡建一種格式的 3 張、放進自己那一組（尺寸不同的舊組先放掉）。呼叫端拿著自己裝置的鎖。回 false＝配不到
  bool pre_ring_make(int gpu, int idx, uint32_t w, uint32_t h, ExportImgFail *fail) {
    if (idx < 0 || idx > 1 || !g.dev_b || g.split_off || g.b_failed || g.b_gone || b_unused() || b_dead()) return false;
    const bool on_b = gpu == 1;
    Disp &d = own_disp(on_b);
    const VkDevice dev = on_b ? g.dev_b : devA();
    if (!dev) return false;
    {
      std::lock_guard pl(g_pre_rings[gpu].mu);
      for (auto &ps : g_pre_rings[gpu].sets) {
        if (ps.owner != &g) continue;
        if (ps.w != w || ps.h != h) pre_ring_free_locked(ps, true);
        else if (ps.have[idx]) return true;  // 已經有了
      }
    }
    // 叫驅動配置的這一段不拿登記的鎖：別的裝置要放掉它自己那一組時不必等
    VkImage img[3] {};
    VkDeviceMemory mem[3] {};
    VkDeviceSize size[3] {};
    for (int s = 0; s < 3; s++) {
      if (make_export_image(on_b, w, h, pre_ring_fmt(idx), &img[s], &mem[s], &size[s], fail)) continue;
      for (int k = 0; k < s; k++) {
        if (img[k] && d.destroy_image) d.destroy_image(dev, img[k], nullptr);
        if (mem[k] && d.free_mem) d.free_mem(dev, mem[k], nullptr);
      }
      return false;
    }
    std::lock_guard pl(g_pre_rings[gpu].mu);
    PreRingSet *mine = nullptr;
    for (auto &ps : g_pre_rings[gpu].sets)
      if (ps.owner == &g) mine = &ps;
    if (!mine) {
      g_pre_rings[gpu].sets.emplace_back();
      mine = &g_pre_rings[gpu].sets.back();
      mine->owner = &g;
    }
    mine->dev = dev;
    mine->destroy_image = d.destroy_image;
    mine->free_mem = d.free_mem;
    mine->w = w, mine->h = h;
    for (int s = 0; s < 3; s++) mine->img[idx][s] = img[s], mine->mem[idx][s] = mem[s], mine->size[idx][s] = size[s];
    mine->have[idx] = true;
    return true;
  }

  /// 自己在這張卡上有沒有先建好這種格式；有就回它的尺寸
  bool pre_ring_peek(int gpu, VkFormat fmt, uint32_t *w, uint32_t *h) {
    const int idx = pre_ring_idx(fmt);
    if (idx < 0) return false;
    std::lock_guard pl(g_pre_rings[gpu].mu);
    for (auto &ps : g_pre_rings[gpu].sets) {
      if (ps.owner != &g || !ps.have[idx]) continue;
      *w = ps.w, *h = ps.h;
      return true;
    }
    return false;
  }

  /// 把先建好的那一組（尺寸與格式都要相同）交給一眼的擷取環。回 true＝這一眼的三張已就位（g.cap_img[eye]）
  bool pre_ring_adopt(int eye, uint32_t w, uint32_t h, VkFormat fmt) {
    const int idx = pre_ring_idx(fmt);
    const int gpu = cap_on_b(eye) ? 1 : 0;
    if (idx < 0 || (gpu == 1 && !pre_ring_b_callable())) return false;
    std::lock_guard pl(g_pre_rings[gpu].mu);
    for (auto &ps : g_pre_rings[gpu].sets) {
      if (ps.owner != &g) continue;
      if (!ps.have[idx] || ps.w != w || ps.h != h) return false;
      for (int s = 0; s < 3; s++) {
        g.cap_img[eye][s] = ps.img[idx][s], g.cap_mem[eye][s] = ps.mem[idx][s], g.cap_size[eye][s] = ps.size[idx][s];
        g.cap_layout[eye][s] = VK_IMAGE_LAYOUT_UNDEFINED;
        ps.img[idx][s] = VK_NULL_HANDLE, ps.mem[idx][s] = VK_NULL_HANDLE, ps.size[idx][s] = 0;
      }
      ps.have[idx] = false;
      return true;
    }
    return false;
  }

  /// 擷取環就位之後：整個行程先建好而沒用到的都放掉（自己剩下的另一種格式、別的裝置建的）
  void pre_ring_release_all(const char *why) {
    const bool own_b_ok = pre_ring_b_callable();
    VkDeviceSize bytes[2] {};
    for (int gpu = 0; gpu < 2; gpu++) {
      std::lock_guard pl(g_pre_rings[gpu].mu);
      for (auto &ps : g_pre_rings[gpu].sets) {
        bool call = true;
        if (gpu == 1) call = ps.owner == &g ? own_b_ok : (ps.owner && !st_b_dead(ps.owner));
        bytes[gpu] += pre_ring_free_locked(ps, call);
      }
      g_pre_rings[gpu].sets.clear();
    }
    if (bytes[0] || bytes[1])
      logfmt("[VIPLE-DUAL-RING] released the capture images made ahead that were not needed: first GPU %.1f MB, second GPU %.1f MB (%s)",
        (double) bytes[0] / 1048576.0, (double) bytes[1] / 1048576.0, why);
  }

  /// 第二張卡的裝置建好之後叫一次：照 server 給的每眼尺寸在兩張卡各把兩種格式先建好。沒給尺寸（舊的 server、開發時直接掛
  /// layer）或 6 張加佔位放不進預留量就不建，照舊等第一幀。VIPLE_MIRROR_RING_EARLY=0 可以關掉（對照用）。
  /// 回 true＝第二張卡的兩種格式都建好了（開場的佔位可以只留建完擷取環之後的量）
  bool pre_ring_make_at_start() {
    static const bool off = [] {
      const char *e = vcfg("VIPLE_MIRROR_RING_EARLY");
      return e && e[0] == '0';
    }();
    uint32_t w = 0, h = 0;
    if (off || !parse_eye_px(vcfg("VIPLE_MIRROR_EYE_PX"), &w, &h)) return false;
    const VkDeviceSize heap_a = viple_dual_memtype::largest_local_heap(g.mem_a), heap_b = viple_dual_memtype::largest_local_heap(g.mem_b);
    const VkDeviceSize reserve = viple_dual_memtype::own_reserve(heap_a < heap_b ? heap_a : heap_b);
    if (!pre_ring_fits(w, h, (uint64_t) reserve)) {
      logfmt("[VIPLE-DUAL-RING] capture images not made ahead: %ux%u in two formats does not fit in the %.0f MB kept for the layer", w, h, (double) reserve / 1048576.0);
      return false;
    }
    int made[2] {};
    ExportImgFail fail[2] {};
    for (int gpu = 0; gpu < 2; gpu++)
      for (int i = 0; i < 2; i++) made[gpu] += pre_ring_make(gpu, i, w, h, &fail[gpu]) ? 1 : 0;
    VkDeviceSize bytes[2] {};
    for (int gpu = 0; gpu < 2; gpu++) {
      std::lock_guard pl(g_pre_rings[gpu].mu);
      for (auto &ps : g_pre_rings[gpu].sets)
        if (ps.owner == &g)
          for (int i = 0; i < 2; i++)
            for (int s = 0; s < 3; s++) bytes[gpu] += ps.size[i][s];
    }
    logfmt("[VIPLE-DUAL-RING] %ux%u capture images made ahead: first GPU %d of 2 formats (%.1f MB), second GPU %d of 2 formats (%.1f MB)", w, h,
      made[0], (double) bytes[0] / 1048576.0, made[1], (double) bytes[1] / 1048576.0);
    for (int gpu = 0; gpu < 2; gpu++)
      if (made[gpu] < 2)
        logfmt("[VIPLE-DUAL-RING] %s GPU: could not make all of them ahead (%s VkResult %d), the rest will be made at the first frame", gpu ? "second" : "first", fail[gpu].step, (int) fail[gpu].res);
    return made[1] == 2;
  }

  int connect_one(const char *name) {
    // §VR-DUALGPU：server 給了 abstract 擷取名稱（Steam 開的遊戲在容器裡，看不到 server 的 $XDG_RUNTIME_DIR）就直接連它
    const LayerCfg &cfg = layer_cfg();
    if (cfg.ipc && !cfg.capture_name.empty() && std::strcmp(name, viple_xr::kSocketName) == 0) {
      std::string err;
      for (int i = 0; i < 50; i++) {
        int fd = vos::conn_connect_name(cfg.capture_name, &err);
        if (fd >= 0) return fd;
        timespec ts {0, 20 * 1000 * 1000};
        nanosleep(&ts, nullptr);
      }
      logfmt("擷取 socket @%s 連不上（%s），改試路徑式", cfg.capture_name.c_str(), err.c_str());
    }
    for (int i = 0; i < 50; i++) {
      int fd = vos::conn_connect_dir(name);  // 路徑式（Linux）；Windows 是這個登入工作階段預設的擷取 pipe
      if (fd >= 0) return fd;
      timespec ts {0, 20 * 1000 * 1000};
      nanosleep(&ts, nullptr);
    }
    return -1;
  }

  bool connect_recv() {
    if (g.proto_x2) {
      if (g.cap_sock < 0) g.cap_sock = connect_one(viple_xr::kSocketName);
      if (g.cap_sock2 < 0 && g.cap_sock >= 0) g.cap_sock2 = connect_one(viple_xr::kSocketName);
      if (g.cap_sock >= 0 && g.cap_sock2 >= 0) logfmt("vxr1x2：兩條 VXR1 連線 %s 已連上（左＝GPU A、右＝GPU B）", viple_xr::kSocketName);
      return g.cap_sock >= 0 && g.cap_sock2 >= 0;
    }
    for (int i = 0; i < 50 && g.cap_sock < 0; i++) {
      int fd = vos::conn_connect_dir(viple_dual::kSocketName);  // VXR2 只有路徑式（Windows 沒有）
      if (fd >= 0) g.cap_sock = fd;
      else {
        timespec ts {0, 20 * 1000 * 1000};
        nanosleep(&ts, nullptr);
      }
    }
    return g.cap_sock >= 0;
  }

  bool send_init_x2() {
    const bool sw = vswap::enabled((vswap::decision_e) swap_eyes_decision());  // §DUAL-SWAP-EYES：兩邊都確定才對調
    for (int e = 0; e < 2; e++) {
      const bool on_b = cap_on_b(e);  // §VR-DUALGPU B5：停分眼之後右眼也在第一張卡
      Disp &d = on_b ? g.B : g.A;
      VkDevice dev = on_b ? g.dev_b : devA();
      viple_xr::InitMsg msg {};
      msg.magic = viple_xr::kProtoMagic;
      msg.epoch = g.cap_epoch;
      msg.width = g.cap_w;
      msg.height = g.cap_h;
      msg.eye_width = g.cap_w;
      msg.vk_format = (uint32_t) g.cap_fmt;
      msg.pid = (uint32_t) getpid();
      // vr_linux_capture.h 的 pack_reserved(1, PresentLayer, SeparateEyes, right_eye)：version 1、source 1、layout 1、bit16 眼別。
      // §DUAL-SWAP-EYES：標籤依「這一環是使用者的哪隻眼」（對調後第 0 眼是右眼）；連線、uuid 與記憶體仍照第 e 眼（路由不動）
      msg.reserved = 1u | (1u << 8) | (1u << 12) | (vswap::user_right(e, sw) ? (1u << 16) : 0u) | (sw ? (1u << 17) : 0u);  // bit17：這一場對調，主機才知道哪一條是第二張卡
      memcpy(msg.device_uuid, on_b ? g.uuid_b : g.uuid_a, 16);
      vos::Handle fds[3] {};
      int nfds = 0;
      for (int s = 0; s < 3; s++) {
        msg.alloc_size[s] = g.cap_size[e][s];
        // Linux：vkGetMemoryFdKHR 每次一個新的 fd；Windows：vkGetMemoryWin32HandleKHR 的 NT handle，每塊記憶體一個、一直留著（vos::export_mem）
        if (!vos::export_mem(d.gdpa, d.get_fd, dev, g.cap_mem[e][s], &fds[s])) {
          // §REVIEW-1215 R031：前面已匯出的 fd 要在失敗路徑關掉，不然重試時每秒洩漏
          for (int k = 0; k < nfds; k++) vos::handle_after_send(fds[k]);
          logf("vkGetMemoryFdKHR 失敗");
          return false;
        }
        nfds++;
      }
      bool ok = vos::conn_send_handles(e == 0 ? g.cap_sock : g.cap_sock2, &msg, sizeof msg, fds, 3);
      for (vos::Handle fd : fds) vos::handle_after_send(fd);
      if (!ok) return false;
      logfmt("vxr1x2：eye%d InitMsg reserved=0x%x %ux%u fmt=%d", e, msg.reserved, msg.width, msg.height, (int) msg.vk_format);
    }
    return true;
  }

  bool send_init() {
    if (g.proto_x2) return send_init_x2();
    // §DUAL-SWAP-EYES：VXR2 沒有眼別欄位，眼別靠位置（wire 第 0 位＝左眼）。對調時兩眼的 slot 順序跟著對換，
    // FrameMsg 的 t_submit_ns 位置在 send_cap 用同一個 wire_index 對換；不對調時順序與原來逐位元相同
    const bool sw = vswap::enabled((vswap::decision_e) swap_eyes_decision());
    viple_dual::InitMsg msg {};
    msg.magic = viple_dual::kMagic;
    msg.epoch = g.cap_epoch;
    msg.width = g.cap_w;
    msg.height = g.cap_h;
    msg.vk_format = (uint32_t) g.cap_fmt;
    msg.pid = (uint32_t) getpid();
    memcpy(msg.device_uuid[0], sw ? g.uuid_b : g.uuid_a, 16);
    memcpy(msg.device_uuid[1], sw ? g.uuid_a : g.uuid_b, 16);
    vos::Handle fds[6] {};
    int nfds = 0;
    for (int w = 0; w < 2; w++) {
      const int e = sw ? 1 - w : w;  // wire 第 w 位放第 e 眼
      Disp &d = e == 0 ? g.A : g.B;
      VkDevice dev = e == 0 ? devA() : g.dev_b;
      for (int s = 0; s < 3; s++) {
        msg.alloc_size[w][s] = g.cap_size[e][s];
        if (!vos::export_mem(d.gdpa, d.get_fd, dev, g.cap_mem[e][s], &fds[w * 3 + s])) {
          // §REVIEW-1215 R031：部分匯出失敗時關掉前面成功的 fd
          for (int k = 0; k < nfds; k++) vos::handle_after_send(fds[k]);
          logf("vkGetMemoryFdKHR 失敗");
          return false;
        }
        nfds++;
      }
    }
    bool ok = vos::conn_send_handles(g.cap_sock, &msg, sizeof msg, fds, 6);
    for (vos::Handle fd : fds) vos::handle_after_send(fd);
    return ok;
  }

  void ensure_ring(uint32_t w, uint32_t h, VkFormat fmt) {
    if (g.cap_ready || g.cap_failed || !g.dev_b || w == 0 || h == 0) return;
    const uint64_t now = now_ns();
    if (g.cap_ring_retry_at && now < g.cap_ring_retry_at) return;
    if (!connect_recv()) {
      g.cap_failed = true;
      logf("連不上 capture-dual.sock，右眼擷取停用");
      return;
    }
    // §DUAL-VRAM-RESERVE：配擷取環前放掉 B 的佔位記憶體，成功或失敗後都再佔回 64 MB
    own_hold_release("capture ring", VK_NULL_HANDLE, true);
    struct HoldRefill {
      State *st;
      ~HoldRefill() {
        State *prev = t_dev;
        t_dev = st;
        own_hold_refill();
        t_dev = prev;
      }
    } hold_refill {t_dev};
    ExportImgFail fail {};
    const bool pre[2] {pre_ring_adopt(0, w, h, fmt), pre_ring_adopt(1, w, h, fmt)};  // §DUAL-RING-EARLY：兩張卡還空著時先建好的
    for (int e = 0; e < 2; e++) {
      if (pre[e]) continue;
      for (int s = 0; s < 3; s++) {
        g.cap_layout[e][s] = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!make_export_image(e == 1, w, h, fmt, &g.cap_img[e][s], &g.cap_mem[e][s], &g.cap_size[e][s], &fail)) {
          drop_cap_ring_slots();
          if (!g.cap_ring_fail_t0) g.cap_ring_fail_t0 = now;
          g.cap_ring_fails++;
          const uint64_t delay_ns = (now - g.cap_ring_fail_t0 < 60000000000ull) ? 1000000000ull : 5000000000ull;
          g.cap_ring_retry_at = now + delay_ns;
          logfmt("建擷取環失敗（eye=%d %s %ux%u fmt=%d slot=%d %s VkResult=%d size=%llu bytes，第 %u 次，%llu 秒後重試）",
            e, e == 1 ? "GPU-B" : "GPU-A", w, h, (int) fmt, s, fail.step, (int) fail.res, (unsigned long long) fail.bytes,
            g.cap_ring_fails, (unsigned long long) (delay_ns / 1000000000ull));
          return;
        }
      }
    }
    g.cap_w = w;
    g.cap_h = h;
    g.cap_fmt = fmt;
    if (!send_init()) {
      drop_cap_ring_slots();
      g.cap_failed = true;
      logf("送 DualInit 失敗");
      return;
    }
    if (g.cap_ring_fails > 0) {
      logfmt("建擷取環重試成功（重試 %u 次，%ux%u fmt=%d）", g.cap_ring_fails, w, h, (int) fmt);
    }
    g.cap_ring_fails = 0;
    g.cap_ring_fail_t0 = 0;
    g.cap_ring_retry_at = 0;
    g.cap_ready = true;
    logfmt("擷取環 %ux%u fmt=%d 兩卡各 3 張，已送 FD（先建好的：左眼%s、右眼%s）", w, h, (int) fmt, pre[0] ? "用上" : "沒有", pre[1] ? "用上" : "沒有");
    pre_ring_release_all("the capture ring is in place");
  }

  void cmd_barrier_one(bool on_b, VkCommandBuffer cb, VkImage img, VkImageLayout old_l, VkImageLayout new_l, VkAccessFlags src_a, VkAccessFlags dst_a, VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s, bool app_cb = false) {  // app_cb：第二張卡上、應用程式那條 command buffer 的影子
    Disp &d = app_cb ? g.B : own_disp(on_b);
    if (!d.cmd_barrier || !cb || !img) return;
    VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_a;
    b.dstAccessMask = dst_a;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d.cmd_barrier(cb, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
  }

  void append_capture(Cb *c, VkCommandBuffer cbA) {
    init_split();
    // viewport 分眼的畫面留在應用程式那張 RT，不走兩眼擷取環。
    if (g.split_viewport) return;
    if (!c || !c->has_draw || (c->eye != 0 && c->eye != 1) || !c->color) return;
    auto it = g.images.find(K(c->color));
    if (it == g.images.end()) {
      miss("擷取找不到顏色影像");
      return;
    }
    ensure_ring(it->second.w, it->second.h, it->second.format);
    if (!g.cap_ready) return;
    if (c->tick == 0) return;
    State::CapFrame *cf = cap_claim(c->tick);
    if (!cf || cf->skip) return;
    uint32_t s = cf->slot;
    int eye = c->eye;
    bool on_b = eye == 1;
    VkCommandBuffer cb = on_b ? c->b : cbA;
    VkImage src = on_b ? it->second.b : c->color;
    VkImage dst = g.cap_img[eye][s];
    // §REVIEW-1215 SV-R031：不修——下面兩條提前返回發生在 cap_claim 之後，右眼沒有影子 CB 時這一筆 CapFrame 與擷取槽不會被放掉
    // （right_done 永遠不成立；QueueSubmit 把右眼改送 A 的幾個分支也一樣）。只有非正式的 eye 模式走得到（viewport 分眼在開頭就返回）；
    // 在這裡放槽會改擷取槽的狀態轉移（左眼的拷貝可能還沒送出），要在雙卡主機用 eye 模式重現右眼掉影子才驗得了
    if (!cb || !src || !dst) {
      miss("擷取命令缺少 handle");
      return;
    }
    if (on_b && !c->b_recording) return;
    VkImageLayout old = g.cap_layout[eye][s];
    cmd_barrier_one(on_b, cb, src, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    cmd_barrier_one(on_b, cb, dst, old == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    Disp &d = own_disp(on_b);
    VkImageCopy cp {};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {g.cap_w, g.cap_h, 1};
    if (d.cmd_copy_img) d.cmd_copy_img(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    cmd_barrier_one(on_b, cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    g.cap_layout[eye][s] = VK_IMAGE_LAYOUT_GENERAL;
    if (eye == 0) cf->left_copied = true;
    if (eye == 1) cf->right_copied = true;
  }

  // ---------------------------------------------------------------- 記憶體複製

  void destroy_b_objects(VkDevice db);
  void update_sets_b(uint32_t nw, const VkWriteDescriptorSet *writes, uint32_t nc, const VkCopyDescriptorSet *copies);
  VkDescriptorSetLayout make_dsl_b(const VkDescriptorSetLayoutCreateInfo *ci);
  PFN_vkVoidFunction find_dx_hook(const char *name);
  void split_disable(const char *why, uint32_t reason = (uint32_t) viple_vr_ipc::DegradeReason::Unsupported, bool report = true);
  VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2 *si, VkFence fence);
  void gen_destroy_b(VkDevice db);
  // §LOCK-PRESCAN（2026-12-09；Linux 2026-12-29 跟進）：送出時的髒頁掃描（GetWriteWatch／PAGEMAP_SCAN）移到鎖外。
  // 掃描時間跟映射範圍大小成正比（host 實測桌球 240 Hz：每幀 5.5 筆送出、共掃 1.2～1.7 GB、約 3 ms）。以前整段拿著外層鎖，
  // DXVK 的 CS 執行緒要外層鎖的 hook（BeginCB／EndCB／ResetEvent 等）每幀被擋 4.3 ms，xrEndFrame 要等 CS 執行緒做完，
  // 幀率卡在約 150、兩張卡都沒滿。
  // 做法：s1b_submit2 過了 in_submit 之後、開始建這一筆送出的狀態之前，把有髒頁追蹤的映射記憶體釘住、放鎖、掃完、拿回鎖；
  // copy_all_host 抄的時候用掃好的結果。
  //   - 釘住的記憶體不會被釋放（FreeMem 等 pin 歸零），影子不會消失。
  //   - 放鎖期間別的執行緒在鎖裡抄資料（Unmap／Flush／SetEvent／SignalSemaphore）看不到這裡已清掉的頁，
  //     所以 prescan_busy > 0 時它們改成整段比對；這一筆抄完才把 busy 減回去。
  //   - 放鎖期間影子或映射範圍變了：那一塊整段比對（不能再掃，剛清掉的頁會漏掉）。
  //   - 放鎖期間新映射的記憶體不在清單裡，抄的時候照舊在鎖裡掃（它的寫入狀態沒被動過）。
  // Windows 的 GetWriteWatch 與 Linux 的 PAGEMAP_SCAN 共用下面同一套條件與 wp_scan_par。
  struct WpPre {
    Mem *m = nullptr;
    void *shadow = nullptr, *last = nullptr;
    uint64_t lo = 0, hi = 0;
    bool ok = false;
    bool diff_ok = false;  // §DUAL-READBACK 工作 2：blocks 是鎖外比對出來的有效清單
    std::vector<std::pair<uint64_t, uint64_t>> rgs;
    std::vector<uint64_t> blocks;
  };
  struct WpPreSet {
    State *st = nullptr;  // 有釘住東西、加過 busy 才設
    std::vector<WpPre> v;
    WpPre *find(const Mem *m) {
      for (auto &p : v)
        if (p.m == m) return &p;
      return nullptr;
    }
    // 放掉釘選、把自己加的 busy 減回去（只減自己的）。呼叫端拿不拿著鎖都可以：外層鎖可重入
    void finish() {
      if (!st) return;
      HostLock hl(st->mu);
      for (auto &p : v) p.m->pin--;
      v.clear();
      st->prescan_busy.fetch_sub(1, std::memory_order_release);
      st = nullptr;
    }
    ~WpPreSet() { finish(); }
  };
  // 持有外層鎖（深度 1、沒有內層）時呼叫：釘住、放鎖、掃、拿回鎖。條件不符或沒有東西要掃就什麼都不做
  void s1b_prescan(WpPreSet &ps) {
    if (!prescan_on()) return;  // VIPLE_MIRROR_PRESCAN=0：照舊在鎖裡掃（開發對照用）
    if (!g.out_local || g.mu.depth != 1 || g.mu.has_inner) return;
    for (auto &kv : g.mems) {
      Mem &m = kv.second;
      if (!m.mapped || !m.wp || !m.shadow || !m.last || !m.ptr_a || !m.ptr_b || !m.map_size) continue;
      WpPre p;
      p.m = &m;
      p.shadow = m.shadow;
      p.last = m.last;
      p.lo = m.map_off;
      p.hi = std::min<uint64_t>(m.map_off + m.map_size, m.size_a);
      m.pin++;
      ps.v.push_back(std::move(p));
    }
    if (ps.v.empty()) return;
    ps.st = t_dev;
    g.prescan_busy.fetch_add(1, std::memory_order_acq_rel);
    // §SCAN-PAR：每塊切成 32 MB 一段（段界是頁對齊的位移，wp_scan 回報的頁會夾進各段，合起來跟整塊掃一次一樣），
    // 依「每塊的第 0 段、每塊的第 1 段……」交錯排，讓同時在掃的多半是不同的配置。工作陣列每執行緒一份、重用容量
    constexpr uint64_t kChunk = 32ull << 20;
    thread_local std::vector<WpJob> jobs;
    size_t nj = 0;
    uint64_t bytes = 0, maxb = 0;
    for (auto &p : ps.v) bytes += p.hi > p.lo ? p.hi - p.lo : 0, maxb = std::max<uint64_t>(maxb, p.hi > p.lo ? p.hi - p.lo : 0);
    for (uint64_t r = 0;; r++) {
      bool any = false;
      for (size_t i = 0; i < ps.v.size(); i++) {
        const WpPre &p = ps.v[i];
        uint64_t a = r == 0 ? p.lo : std::max<uint64_t>(p.lo, (p.lo / kChunk + r) * kChunk);
        if (r > 0 && a >= p.hi) continue;
        uint64_t b = p.hi > p.lo ? std::min<uint64_t>(p.hi, (p.lo / kChunk + r + 1) * kChunk) : p.hi;  // 空範圍照舊交給 wp_scan 一次
        if (nj == jobs.size()) jobs.emplace_back();
        WpJob &w = jobs[nj++];
        w.base = p.shadow;
        w.lo = a;
        w.hi = b;
        w.tag = i;
        w.ok = false;
        w.rgs.clear();
        w.last = p.last;
        w.snap_mu = &g.rb_snap_mu;
        w.compare = g.cmp_out_on;
        w.blocks.clear();
        w.cmp_bytes = 0;
        any = true;
      }
      if (!any) break;
    }
    const uint64_t t0 = now_ns();
    g.mu.unlock();
    wp_scan_par(jobs.data(), nj);
    g.mu.lock_outer();
    // 合併：同一塊的段在陣列裡照位移遞增出現；任何一段失敗，整塊就當沒掃到（抄的時候整段比對，是超集）
    for (auto &p : ps.v) p.ok = true, p.diff_ok = g.cmp_out_on, p.blocks.clear();
    uint64_t cmp_bytes = 0;
    for (size_t j = 0; j < nj; j++) {
      WpPre &p = ps.v[jobs[j].tag];
      if (!jobs[j].ok) p.ok = false;
      for (auto &rg : jobs[j].rgs) {
        if (!p.rgs.empty() && p.rgs.back().second == rg.first) p.rgs.back().second = rg.second;
        else p.rgs.push_back(rg);
      }
      if (jobs[j].ok && g.cmp_out_on) {
        cmp_bytes += jobs[j].cmp_bytes;
        p.blocks.insert(p.blocks.end(), jobs[j].blocks.begin(), jobs[j].blocks.end());
      }
    }
    g.up.cmp_bytes += cmp_bytes;  // 鎖外比對的位元組也算進 UPLOAD-STAT 的 compare_MB
    for (auto &p : ps.v) {
      if (!p.ok) p.diff_ok = false;
      if (p.diff_ok) {
        std::sort(p.blocks.begin(), p.blocks.end());
        p.blocks.erase(std::unique(p.blocks.begin(), p.blocks.end()), p.blocks.end());
      }
    }
    g.prescan_n++;
    const uint64_t dt = now_ns() - t0;
    g.prescan_ns += dt;
    g.up.scan_ns += dt;  // §UPLOAD-STAT：鎖外掃描也算在上傳掃描時間裡
    g.prescan_mems += ps.v.size();
    g.prescan_bytes += bytes;
    g.prescan_maxb = std::max(g.prescan_maxb, maxb);
  }
  void s1b_copy_mem(Mem &m, WpPre *pre, bool own);
  // pre：這一塊鎖外掃好的結果；own：呼叫端就是做鎖外掃描的那一筆送出（busy 是它自己加的，不必退回整段比對）
  void copy_one_mem(Mem &m, const char *why, WpPre *pre = nullptr, bool own = false) {
    if (!m.mapped || !m.ptr_a || !m.ptr_b || m.map_size == 0) return;
    if (!m.shadow && g.b_gone) return;  // 應用程式直接寫在 A 的映射上，沒有東西要抄
    if (m.shadow && g.out_local) {
      s1b_copy_mem(m, pre, own);  // 第 1b 階段：只送 CPU 改過、而且不是 GPU 正在寫的範圍
      return;
    }
    if (m.shadow) {
      // L2-S：CPU 影子各寫一份進 A 與 B 的映射，不從 A 讀
      memcpy(m.ptr_a, m.shadow, (size_t) m.map_size);
      memcpy(m.ptr_b, m.shadow, (size_t) m.map_size);
      g.host_write_a += m.map_size;
      g.host_write_b += m.map_size;
    } else {
      memcpy(m.ptr_b, m.ptr_a, (size_t) m.map_size);
      g.a_map_read_bytes += m.map_size;
    }
    g.copy_bytes += m.map_size;
    g.stat_copy += m.map_size;
    g.copy_ops++;
    (void) why;
    if (!m.coherent && g.B.flush_mem) {
      upload_wait_all();  // §UPLOAD-PAR：B 的 flush 之前等輔助執行緒寫完
      VkMappedMemoryRange r {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
      r.memory = m.b;
      r.offset = m.map_off;
      r.size = m.map_size;
      g.B.flush_mem(g.dev_b, 1, &r);
    }
  }

  // ps：這一筆送出在鎖外掃好的結果（s1b_prescan；沒有就是 nullptr，跟以前一樣在鎖裡掃）
  void copy_all_host(WpPreSet *ps = nullptr) {
    std::vector<Mem *> v;  // 抄的途中會讓出鎖，別的執行緒可能配置記憶體：先把節點位址列好並釘住
    for (auto &kv : g.mems)
      if (kv.second.mapped) v.push_back(&kv.second), kv.second.pin++;
    for (Mem *m : v) copy_one_mem(*m, "submit", ps ? ps->find(m) : nullptr, ps != nullptr);
    for (Mem *m : v) m->pin--;
  }

  // ---------------------------------------------------------------- GPU B

  void fill_uuid(VkPhysicalDevice phys, uint8_t out[16], float *period, char *name, size_t nname) {
    auto props = (PFN_vkGetPhysicalDeviceProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceProperties");
    auto props2 = (PFN_vkGetPhysicalDeviceProperties2) g.next_gipa(g.instance, "vkGetPhysicalDeviceProperties2");
    if (props) {
      VkPhysicalDeviceProperties p {};
      props(phys, &p);
      if (period) *period = p.limits.timestampPeriod;
      if (name) snprintf(name, nname, "%s", p.deviceName);
    }
    if (props2) {
      VkPhysicalDeviceIDProperties id {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &id;
      props2(phys, &p2);
      memcpy(out, id.deviceUUID, 16);
    }
  }

  static constexpr VkQueueFlags kQFamMask =
    VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT | VK_QUEUE_PROTECTED_BIT;

  bool fam_flags_eq(uint32_t ai, uint32_t bi) {
    if (ai >= g.qprops_a.size() || bi >= g.qprops_b.size()) return false;
    return (g.qprops_a[ai].queueFlags & kQFamMask) == (g.qprops_b[bi].queueFlags & kQFamMask);
  }

  // 依應用程式在 A 上用的 family 找 B 上對應的 family。
  // 先看同號且 flags 一樣（兩張同型號卡通常是這種），再找沒被佔用、flags 一樣的，
  // 最後才接受 B 多帶旗標（例如 B 的 family 同時有 compute/transfer）。
  void build_fam_map() {
    g.fam_b_of_a.clear();
    if (g.qprops_a.empty() || g.qprops_b.empty()) return;
    std::vector<uint8_t> used(g.qprops_b.size(), 0);
    auto take = [&](uint32_t a, uint32_t b) {
      g.fam_b_of_a[a] = b;
      if (b < used.size()) used[b] = 1;
    };
    auto count_ok = [&](uint32_t bi, uint32_t cnt) {
      return bi < g.qprops_b.size() && g.qprops_b[bi].queueCount >= (cnt ? cnt : 1);
    };
    // 圖形 family 一定先對到 B 的圖形 family（g.qfam_b 已在 CreateDevice 選好）。
    if (g.qfam_b < g.qprops_b.size()) take(g.qfam_a, g.qfam_b);
    for (auto &r : g.qreqs) {
      if (g.fam_b_of_a.count(r.fam)) continue;
      uint32_t want = r.fam < g.qprops_a.size() ? g.qprops_a[r.fam].queueFlags : 0;
      int pick = -1;
      if (r.fam < g.qprops_b.size() && !used[r.fam] && fam_flags_eq(r.fam, r.fam) && count_ok(r.fam, r.count)) pick = (int) r.fam;
      if (pick < 0)
        for (uint32_t i = 0; i < g.qprops_b.size(); i++)
          if (!used[i] && fam_flags_eq(r.fam, i) && count_ok(i, r.count)) { pick = (int) i; break; }
      if (pick < 0)
        for (uint32_t i = 0; i < g.qprops_b.size(); i++)
          if (!used[i] && ((g.qprops_b[i].queueFlags & want) == want) && count_ok(i, r.count)) { pick = (int) i; break; }
      if (pick >= 0) {
        take(r.fam, (uint32_t) pick);
        logfmt("queue family 對應 A=%u(flags=0x%x,n=%u) → B=%u(flags=0x%x,n=%u)", r.fam, (unsigned) want, r.count, (unsigned) pick,
          (unsigned) g.qprops_b[pick].queueFlags, (unsigned) g.qprops_b[pick].queueCount);
      } else {
        logfmt("警告：GPU B 找不到對應 A family %u(flags=0x%x,n=%u) 的 queue family", r.fam, (unsigned) want, r.count);
      }
    }
    // 應用程式之後才拿、不在 CreateDevice 清單裡的 family：同號且 flags 一樣就沿用。
    for (uint32_t a = 0; a < g.qprops_a.size(); a++) {
      if (g.fam_b_of_a.count(a)) continue;
      if (a < g.qprops_b.size() && !used[a] && fam_flags_eq(a, a)) take(a, a);
    }
  }

  uint32_t map_fam_b(uint32_t a) {
    auto it = g.fam_b_of_a.find(a);
    if (it != g.fam_b_of_a.end()) return it->second;
    if (a == g.qfam_a && g.qfam_b < (g.qprops_b.empty() ? UINT32_MAX : (uint32_t) g.qprops_b.size())) return g.qfam_b;
    if (g.qprops_b.empty() || g.qprops_a.empty()) return a == g.qfam_a ? g.qfam_b : a;
    if (a < g.qprops_b.size() && fam_flags_eq(a, a)) return a;
    for (uint32_t i = 0; i < g.qprops_b.size(); i++)
      if (fam_flags_eq(a, i)) return i;
    return a;
  }

  uint32_t fam_of_queue(VkQueue q, uint32_t fallback) {
    auto it = g.qfam_of.find(K(q));
    return it == g.qfam_of.end() ? fallback : it->second;
  }

  uint32_t idx_of_queue(VkQueue q) {
    for (auto &aq : g.app_queues)
      if (aq.q == q) return aq.idx;
    return 0;
  }

  // 在 A 上依 family 找應用程式已拿到的 queue；沒有就向下一層要 idx 0。
  VkQueue a_queue_for_fam(uint32_t fam, VkQueue fallback) {
    if (fam == g.qfam_a && fallback) return fallback;
    for (auto &aq : g.app_queues)
      if (aq.fam == fam) return aq.q;
    VkQueue q = VK_NULL_HANDLE;
    if (g.A.get_queue && g.dev_a) g.A.get_queue(g.dev_a, fam, 0, &q);
    if (q) note_app_queue(q, fam, 0, 0);
    return q ? q : fallback;
  }

  // 在 B 上依 A 的 family 找對應 queue；沒有就回空，呼叫端改成只送 A。
  VkQueue b_queue_for_fam(uint32_t fam, uint32_t idx) {
    if (!g.dev_b || !g.B.get_queue) return VK_NULL_HANDLE;
    uint32_t famb = map_fam_b(fam);
    uint32_t bidx = idx;
    if (famb < g.qprops_b.size() && bidx >= g.qprops_b[famb].queueCount) bidx = 0;
    VkQueue qb = VK_NULL_HANDLE;
    if (g.B.get_queue2) {
      VkDeviceQueueInfo2 qi {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2};
      qi.queueFamilyIndex = famb;
      qi.queueIndex = bidx;
      g.B.get_queue2(g.dev_b, &qi, &qb);
    }
    if (!qb) g.B.get_queue(g.dev_b, famb, bidx, &qb);
    if (qb && famb == g.qfam_b && bidx == 0) g.queue_b = qb;
    return qb;
  }

  void load_a_disp(VkDevice dev) {
    if (!g.next_gdpa || !dev) return;
    if (g.disp_dev == dev && g.A.get_queue && g.A.create_buffer) return;
    load_disp(g.A, g.next_gdpa, dev);
    g.disp_dev = dev;
  }

  void bind_b_queues() {
    if (!g.dev_b || !g.B.get_queue) return;
    for (auto &aq : g.app_queues) {
      if (!aq.q) continue;
      uint32_t famb = map_fam_b(aq.fam);
      uint32_t idx = aq.idx;
      if (famb < g.qprops_b.size() && idx >= g.qprops_b[famb].queueCount) {
        logfmt("GPU B family %u 只有 %u 條 queue，app idx %u 改用 0", famb, (unsigned) g.qprops_b[famb].queueCount, idx);
        idx = 0;
      }
      VkQueue qb = VK_NULL_HANDLE;
      if (g.B.get_queue2 && aq.flags) {
        VkDeviceQueueInfo2 qi {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2};
        qi.flags = aq.flags;
        qi.queueFamilyIndex = famb;
        qi.queueIndex = idx;
        g.B.get_queue2(g.dev_b, &qi, &qb);
      }
      if (!qb && g.B.get_queue) g.B.get_queue(g.dev_b, famb, idx, &qb);
      if (!qb) {
        logfmt("GPU B 拿不到 queue family %u idx %u", famb, idx);
        continue;
      }
      g.queues[K(aq.q)] = K(qb);
      g.qfam_of[K(aq.q)] = aq.fam;
      if (famb == g.qfam_b && idx == 0) g.queue_b = qb;
      if (!g.queue_a) g.queue_a = aq.q;
      logfmt("queue 對應 app=%p fam=%u idx=%u → B=%p fam=%u idx=%u", (void *) aq.q, aq.fam, aq.idx, (void *) qb, famb, idx);
    }
  }

  void ensure_b() {
    B8eTrace _t8e(18, "ensure_b");
    init_split();
    if (!g.split_viewport && !g.split_eye) {
      if (g.dev_a) load_a_disp(g.dev_a);
      return;
    }
    if (g.dev_b || g.b_failed || g.creating_b) return;
    // 第一張卡的函式表一定要先載好：下面任何一條「不建第二張卡」返回之後，hook 都靠 g.A 往下呼叫，表是空的就一律回
    // VK_ERROR_INITIALIZATION_FAILED。原本要等應用程式第一次 vkGetDeviceQueue 才會補載，而 Steam 疊加層在 vkCreateDevice 裡就先建自己的
    // sampler／layout，失敗後它存的下一層 vkCreateSwapchainKHR 是空的，遊戲建視窗 swapchain 時當掉（12-16 的 Little Nightmares VR）
    if (g.dev_a) load_a_disp(g.dev_a);
    // 多 pass 立體：只有遊戲的繪圖裝置（DXVK）要第二張卡。xrizer 為了問 runtime 而開的暫時裝置開完就關，
    // 在遊戲裝置已經在第二張卡上錄製的同時開關另一個第二張卡的裝置，啟動時會卡死在驅動裡。
    const char *mp_eng = vcfg("VIPLE_MIRROR_MP_ENGINE");  // 測試程式用：另外指定一個要建第二張卡的 engine 名稱
    if (mp_mode() && g.engine != "DXVK" && !(mp_eng && g.engine == mp_eng)) {
      g.b_failed = true;
      logfmt("裝置 #%d：不是遊戲的繪圖裝置（engine='%s'），不建 GPU B、單卡直通", g.devno, g.engine.c_str());
      note_dual_abandon(g.devno, g.engine.c_str(), "engine not supported");  // §DUAL-ABANDON：runtime 來問狀態時再判斷要不要放棄分眼
      return;
    }
    if (!g.layer_create || !g.phys_b || !g.instance) {
      g.b_failed = true;
      logf("無法建 GPU B：沒有 pfnLayerCreateDevice 或第二張卡");
      note_dual_abandon(g.devno, g.engine.c_str(), "no layer device factory or second GPU");  // §DUAL-ABANDON
      return;
    }
    g.creating_b = true;
    t_creating_b = true;
    g_dual_b_begun.store(true, std::memory_order_release);  // §DUAL-ABANDON：這個行程有裝置要第二張卡，之後別的裝置直通不算放棄分眼
    logfmt("裝置 #%d：GPU B 開始建立", g.devno);
    float prio = g.qprio.empty() ? 1.f : g.qprio[0];
    if (g.qprio.empty()) g.qprio.push_back(prio);
    std::vector<VkDeviceQueueCreateInfo> qinfos;
    if (g.qreqs.empty()) {
      VkDeviceQueueCreateInfo q {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      q.queueFamilyIndex = g.qfam_b;
      q.queueCount = g.qcount ? g.qcount : 1;
      q.pQueuePriorities = g.qprio.data();
      qinfos.push_back(q);
    } else {
      uint32_t nfam = 0;
      auto qf = g.next_gipa ? (PFN_vkGetPhysicalDeviceQueueFamilyProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceQueueFamilyProperties") : nullptr;
      if (qf && g.phys_b) qf(g.phys_b, &nfam, nullptr);
      for (auto &r : g.qreqs) {
        uint32_t fam = map_fam_b(r.fam);
        if (nfam && fam >= nfam) {
          logfmt("GPU B 沒有 queue family %u（A family %u），略過", fam, r.fam);
          continue;
        }
        bool dup = false;
        for (auto &e : qinfos)
          if (e.queueFamilyIndex == fam) dup = true;
        if (dup) continue;
        if (r.prio.empty()) r.prio.push_back(1.f);
        VkDeviceQueueCreateInfo q {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueFamilyIndex = fam;
        q.queueCount = r.count ? r.count : 1;
        if (fam < g.qprops_b.size() && q.queueCount > g.qprops_b[fam].queueCount) {
          logfmt("GPU B family %u 只支援 %u 條 queue，app 要 %u，降成 %u", fam, (unsigned) g.qprops_b[fam].queueCount, q.queueCount,
            (unsigned) g.qprops_b[fam].queueCount);
          q.queueCount = g.qprops_b[fam].queueCount;
        }
        if (q.queueCount == 0) continue;
        if (r.prio.size() < q.queueCount) r.prio.resize(q.queueCount, r.prio[0]);
        q.pQueuePriorities = r.prio.data();
        qinfos.push_back(q);
      }
    }
    if (qinfos.empty()) {
      VkDeviceQueueCreateInfo q {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      q.queueFamilyIndex = g.qfam_b;
      q.queueCount = 1;
      q.pQueuePriorities = g.qprio.data();
      qinfos.push_back(q);
    }
    VkDeviceCreateInfo ci {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    ci.queueCreateInfoCount = (uint32_t) qinfos.size();
    ci.pQueueCreateInfos = qinfos.data();
    // DXVK 走 Vulkan 1.3 核心名，不一定開 VK_KHR_synchronization2。驅動若還用擴充名才交出進入點，這裡補上。
    boost_b_extensions();
    ci.enabledExtensionCount = (uint32_t) g.ext_ptrs.size();
    ci.ppEnabledExtensionNames = g.ext_ptrs.empty() ? nullptr : g.ext_ptrs.data();
    if (g.feat_head) ci.pNext = g.feat_head;
    VkPhysicalDeviceHostQueryResetFeatures hqr {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES};
    s2b_enable_hqr(ci, hqr);
    VkPhysicalDeviceSynchronization2Features sync2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    if (g.nvk) nvk_enable_sync2(ci, sync2);
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsrf {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    asym_ms_init();  // 要在第二張卡的第一張影像與 pipeline 之前
    vrs_enable_b(ci, fsrf);  // VIPLE_MIRROR_ASYM_VRS 關（預設）時什麼都不做
    if (g.has_features && !g.feat_has_features2) ci.pEnabledFeatures = &g.features;
    logfmt("pfnLayerCreateDevice GPU B『%s』 qfam=%u 功能鏈節點=%zu（不在 vkCreateDevice 裡、不銷毀）", g.name_b, g.qfam_b, g.feat_nodes.size());
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VkResult r = g.layer_create(g.instance, g.phys_b, &ci, nullptr, &dev, VK_LAYER_VIPLE_dualgpuGetInstanceProcAddr, &gdpa);
    g.creating_b = false;
    t_creating_b = false;
    if (r != VK_SUCCESS || !dev || !gdpa) {
      g.b_failed = true;
      logfmt("GPU B 建立失敗 VkResult=%d", (int) r);
      // vkCreateDevice 時已經回報「分眼成立」：第二張卡其實建不起來，改回報不分眼，runtime（xrCreateSession 時問）才會自己擷取，
      // 不然兩邊都不擷取、server 收不到畫面（§VR-DUALGPU-WIN：Windows 上第二張卡是別家的內顯時遇到，擴充不齊 → -7）
      set_dual_state(viple_vr_ipc::LayerState::DualDeclined, "second GPU device creation failed");
      if (g.nvk) nvk_report_declined((uint32_t) viple_vr_ipc::DegradeReason::Unsupported, "native Vulkan: second GPU device creation failed");
      return;
    }
    g.dev_b = dev;
    g.B.gdpa = gdpa;
    load_disp(g.B, gdpa, dev);
    load_disp(g.A, g.next_gdpa, g.dev_a);
    bind_b_queues();
    auto memp = (PFN_vkGetPhysicalDeviceMemoryProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceMemoryProperties");
    if (memp) {
      memp(g.phys_a, &g.mem_a);
      memp(g.phys_b, &g.mem_b);
      const VkDeviceSize vis_a = viple_dual_memtype::cpu_visible_vram(g.mem_a);
      const VkDeviceSize tot_a = viple_dual_memtype::largest_local_heap(g.mem_a);
      const VkDeviceSize vis_b = viple_dual_memtype::cpu_visible_vram(g.mem_b);
      const VkDeviceSize tot_b = viple_dual_memtype::largest_local_heap(g.mem_b);
      logfmt("[VIPLE-DUAL-BAR] CPU-visible video memory: first GPU %llu MB of %llu MB (resizable BAR %s), second GPU %llu MB of %llu MB (resizable BAR %s)",
        (unsigned long long) (vis_a >> 20), (unsigned long long) (tot_a >> 20), (tot_a > 0 && vis_a >= tot_a) ? "on" : "off",
        (unsigned long long) (vis_b >> 20), (unsigned long long) (tot_b >> 20), (tot_b > 0 && vis_b >= tot_b) ? "on" : "off");
      g.pre_ring_b = pre_ring_make_at_start();  // §DUAL-RING-EARLY
      own_hold_take(own_hold_start_mb());
    }
    if (g.B.get_queue) {
      VkQueue qq = VK_NULL_HANDLE;
      g.B.get_queue(g.dev_b, g.qfam_b, 0, &qq);
      if (qq) g.queue_b = qq;
    }
    // B 的 gdpa 對 vkQueueSubmit2 等 1.3 核心進入點可能回空。先補上，錄製影子 CB 才有函式可叫。
    resolve_b_entrypoints();
    logfmt("GPU B 裝置已留著 periodA=%.3f periodB=%.3f get_fd=%d submit2=%d begin=%d", g.period_a, g.period_b, g.B.get_fd ? 1 : 0,
      g.B.queue_submit2 ? 1 : 0, g.B.cmd_begin_rendering ? 1 : 0);
    if (g.nvk) {
      g_nvk_b.store(true, std::memory_order_release);
      if (!g.B.queue_submit2) nvk_give_up("second GPU has no vkQueueSubmit2");  // 送 B 只走它，沒有的話第二張卡永遠收不到工作
    }
  }

  // ---------------------------------------------------------------- 統計

  double pct_of(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t) (p * (double) (v.size() - 1) + 0.5);
    if (i >= v.size()) i = v.size() - 1;
    return v[i];
  }

  double avg_of(const std::vector<double> &v) {
    if (v.empty()) return 0;
    double s = 0;
    for (double x : v) s += x;
    return s / (double) v.size();
  }

  void dump_stats() {
    if (g.stat_tick != 0) {
      keep_recent(g.cpu_ms, (double) g.stat_cpu / 1e6);
      keep_recent(g.copy_bytes_f, (double) g.stat_copy);
      g.stat_tick = 0;
    }
    const std::string spath = stats_path();
    const char *path = spath.c_str();
    const bool f = path[0] != 0;
    std::string txt;  // 組好整份再交給背景執行緒寫
    auto wr = [&](const char *s) {
      logf(s);
      if (f) (txt += s) += '\n';
    };
    char b[640];
    snprintf(b, sizeof b, "gpu_a=%s gpu_b=%s b_ok=%d", g.name_a, g.name_b, g.dev_b ? 1 : 0);
    wr(b);
    snprintf(b, sizeof b, "per-frame figures below cover the most recent %zu-%zu samples of each item", viple_dual_stats::kMaxRecent / 2, viple_dual_stats::kMaxRecent);
    wr(b);
    snprintf(b, sizeof b, "submits A=%llu B=%llu both=%llu present=%llu query_from_b=%llu", (unsigned long long) g.submits_a, (unsigned long long) g.submits_b, (unsigned long long) g.submits_both,
      (unsigned long long) g.present_calls, (unsigned long long) g.query_from_b);
    wr(b);
    snprintf(b, sizeof b, "copy_bytes_total=%llu copy_ops=%llu", (unsigned long long) g.copy_bytes, (unsigned long long) g.copy_ops);
    wr(b);
    snprintf(b, sizeof b, "capture sent=%llu drops=%llu ready=%d drop_tick=%llu..%llu ack=%llu missL=%llu missR=%llu orphan=%llu busy=%llu",
      (unsigned long long) g.cap_sent, (unsigned long long) g.cap_drops, g.cap_ready ? 1 : 0,
      (unsigned long long) g.cap_drop_first, (unsigned long long) g.cap_drop_last,
      (unsigned long long) g.cap_ack_n, (unsigned long long) g.cap_mark_miss[0], (unsigned long long) g.cap_mark_miss[1],
      (unsigned long long) g.cap_orphan, (unsigned long long) g.cap_drop_busy);
    wr(b);
    snprintf(b, sizeof b, "cpu_ms n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f init_cpu_ms=%.3f", g.cpu_ms.size(), avg_of(g.cpu_ms), pct_of(g.cpu_ms, 0.5), pct_of(g.cpu_ms, 0.95), pct_of(g.cpu_ms, 0.99),
      g.init_cpu / 1e6);
    wr(b);
    if (g.cpu_ms.size() > 40) {
      std::vector<double> cpu(g.cpu_ms.begin() + 30, g.cpu_ms.end());
      std::vector<double> cpy(g.copy_bytes_f.begin() + 30, g.copy_bytes_f.end());
      snprintf(b, sizeof b, "cpu_ms_steady n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f", cpu.size(), avg_of(cpu), pct_of(cpu, 0.5), pct_of(cpu, 0.95), pct_of(cpu, 0.99));
      wr(b);
      snprintf(b, sizeof b, "copy_bytes_steady n=%zu avg=%.0f p50=%.0f p95=%.0f p99=%.0f", cpy.size(), avg_of(cpy), pct_of(cpy, 0.5), pct_of(cpy, 0.95), pct_of(cpy, 0.99));
      wr(b);
    }
    snprintf(b, sizeof b, "copy_bytes_per_frame n=%zu avg=%.0f p50=%.0f p95=%.0f p99=%.0f", g.copy_bytes_f.size(), avg_of(g.copy_bytes_f), pct_of(g.copy_bytes_f, 0.5), pct_of(g.copy_bytes_f, 0.95),
      pct_of(g.copy_bytes_f, 0.99));
    wr(b);
    snprintf(b, sizeof b, "objects buf=%zu img=%zu view=%zu fb=%zu mem=%zu pipe=%zu cb=%zu", g.buffers.size(), g.images.size(), g.views.size(), g.fbs.size(), g.mems.size(), g.pipes.size(), g.cbs.size());
    wr(b);
    snprintf(b, sizeof b, "parallel defer_launches=%llu overlap=%llu b_still_running_at_left_done=%llu b_done_during_left=%llu skip_b_begin=%llu record_b_begin=%llu vary_n=%llu",
      (unsigned long long) g.submits_defer, (unsigned long long) g.overlap_n, (unsigned long long) g.b_running_n, (unsigned long long) g.b_done_early_n,
      (unsigned long long) g.skip_b_begin, (unsigned long long) g.record_b_begin, (unsigned long long) g.vary_n);
    wr(b);
    snprintf(b, sizeof b, "split viewport=%d left=%llu right=%llu both=%llu composite=%llu mid_cut=%llu a_only=%llu present_blit=%llu spec_skip=%llu", g.split_viewport ? 1 : 0,
      (unsigned long long) g.split_l, (unsigned long long) g.split_r, (unsigned long long) g.split_both, (unsigned long long) g.split_composite,
      (unsigned long long) g.split_mid, (unsigned long long) g.split_aonly, (unsigned long long) g.present_blit_n, (unsigned long long) g.spec_skip);
    wr(b);
    auto wr_stat = [&](const char *name, const std::vector<double> &v) {
      snprintf(b, sizeof b, "%s n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f", name, v.size(), avg_of(v), pct_of(v, 0.5), pct_of(v, 0.95), pct_of(v, 0.99));
      wr(b);
      if (v.size() > 40) {
        std::vector<double> s(v.begin() + 30, v.end());
        snprintf(b, sizeof b, "%s_steady n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f", name, s.size(), avg_of(s), pct_of(s, 0.5), pct_of(s, 0.95), pct_of(s, 0.99));
        wr(b);
      }
    };
    wr_stat("frame_ms", g.frame_ms);
    wr_stat("gpu_frame_ms", g.gpu_frame_ms);
    wr_stat("gpu_eye0_ms", g.gpu_eye_ms[0]);
    wr_stat("gpu_eye1_ms", g.gpu_eye_ms[1]);
    wr_stat("join_ms", g.join_ms);
    wr_stat("copy_wait_ms", g.copy_wait_ms);
    wr_stat("submit_gap_us", g.gap_us);
    wr_stat("present_ms", g.present_ms);
    for (auto &l : s1_stats_lines()) wr(l.c_str());
    if (f) s1b_dump_caps(path);
    if (f) {
      std::lock_guard ck(g_cnt_mu);
      auto tab = [&](const char *name, const std::unordered_map<std::string, uint64_t> &m) {
        (txt += name) += ":\n";
        std::vector<std::pair<std::string, uint64_t>> rows(m.begin(), m.end());
        std::sort(rows.begin(), rows.end());
        for (auto &r : rows) txt += "  " + r.first + " " + std::to_string(r.second) + "\n";
      };
      for (size_t i = 0; i < hit_names().size() && i < (size_t) kHitMax; i++)
        if (uint64_t v = g.hit_n[i].load()) g.hits[hit_names()[i]] += v, g.hit_n[i] = 0;
      tab("calls", g.hits);
      tab("mirror_miss", g.missed);
      tab("unhooked_lookups", g.unknown);
      log_push(2, path, std::move(txt));
    }
    logfmt("未攔截的函式查詢 %zu 種、鏡像缺 handle %zu 種（細節在 VIPLE_MIRROR_STATS）", g.unknown.size(), g.missed.size());
    g.dumped = true;
  }

  // ---------------------------------------------------------------- 建立／銷毀

  bool want_split_env();
  // 桌面旁觀視窗降頻上限（Hz）；預設 30，0＝不限（§SPECTATOR-THROTTLE）
  uint32_t spec_hz() {
    static const uint32_t hz = []() -> uint32_t {
      const char *e = vcfg("VIPLE_MIRROR_SPECTATOR_HZ");
      if (!e || !e[0]) return 30;
      char *end = nullptr;
      long v = std::strtol(e, &end, 10);
      if (end == e || *end != '\0' || v < 0) {
        logfmt("[VIPLE-VR-DUAL] spectator-throttle: invalid VIPLE_MIRROR_SPECTATOR_HZ='%s', using default 30 Hz", e);
        return 30;
      }
      return v > 1000 ? 1000u : (uint32_t) v;
    }();
    return hz;
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *out) {
    InstInfo in;
    for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext) {
      if (n->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) continue;
      auto *t = (const VkLayerInstanceCreateInfo *) n;
      if (t->function == VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK) {
        in.create = t->u.layerDevice.pfnLayerCreateDevice;
        in.destroy = t->u.layerDevice.pfnLayerDestroyDevice;
      }
    }
    auto *chain = find_layer_link<VkLayerInstanceCreateInfo>(ci->pNext);
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    VkLayerInstanceLink *link = chain->u.pLayerInfo;
    in.gipa = link->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = link->pNext;
    auto next = (PFN_vkCreateInstance) in.gipa(nullptr, "vkCreateInstance");
    bool has_surface = false, has_surf_caps2 = false, has_surf_maint1 = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
      const char *en = ci->ppEnabledExtensionNames[i];
      if (!en) continue;
      if (std::strcmp(en, VK_KHR_SURFACE_EXTENSION_NAME) == 0) has_surface = true;
      else if (std::strcmp(en, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0) has_surf_caps2 = true;
      else if (std::strcmp(en, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) == 0) has_surf_maint1 = true;
    }
    VkInstanceCreateInfo ci_mod = *ci;
    std::vector<const char *> ext_mod;
    bool added_surf_maint1 = false;
    if (want_split_env() && spec_hz() > 0 && has_surface && !has_surf_maint1) {
      // 不先列舉：layer 往下呼叫 vkEnumerateInstanceExtensionProperties 拿到的是下一層 layer（或 NULL），
      // 不是驅動的清單（12-10 CachyOS 實測 NVIDIA 620 有這個擴充卻判成不支援）。直接加上，被拒就退回原本的清單重建。
      ext_mod.reserve(ci->enabledExtensionCount + 2);
      for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) ext_mod.push_back(ci->ppEnabledExtensionNames[i]);
      if (!has_surf_caps2) ext_mod.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
      ext_mod.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
      ci_mod.enabledExtensionCount = (uint32_t) ext_mod.size();
      ci_mod.ppEnabledExtensionNames = ext_mod.data();
      added_surf_maint1 = true;
    } else if (want_split_env() && spec_hz() > 0 && !has_surface) {
      logf("[VIPLE-VR-DUAL] spectator-throttle: instance has no VK_KHR_surface, not adding VK_EXT_surface_maintenance1");
    }
    VkResult r = next ? next(added_surf_maint1 ? &ci_mod : ci, alloc, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS && added_surf_maint1 && next) {
      logfmt("[VIPLE-VR-DUAL] spectator-throttle: vkCreateInstance rejected VK_EXT_surface_maintenance1 (%d), retrying without it", (int) r);
      added_surf_maint1 = false;
      r = next(ci, alloc, out);
    }
    if (r != VK_SUCCESS) return r;
    in.has_surf_maint1 = has_surf_maint1 || added_surf_maint1;
    in.inst = *out;
    if (ci->pApplicationInfo) {
      if (ci->pApplicationInfo->pApplicationName) in.app = ci->pApplicationInfo->pApplicationName;
      if (ci->pApplicationInfo->pEngineName) in.engine = ci->pApplicationInfo->pEngineName;
    }
    logfmt("vkCreateInstance app='%s' engine='%s' layer_create=%d", in.app.c_str(), in.engine.c_str(), in.create ? 1 : 0);
    log_cfg_once();
    std::lock_guard lk(g_reg_mu);
    g_insts[disp_key(*out)] = in;
    g_last_inst = in;
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance inst, const VkAllocationCallbacks *alloc) {
    if (!inst) return;
    InstInfo in = inst_of(inst);
    {
      std::lock_guard lk(g_reg_mu);
      g_insts.erase(disp_key(inst));
    }
    if (in.keep) {
      // §DUAL-BFAIL：第二張卡壞掉、裝置留著沒關。這時銷毀 instance，驅動會去收那個裝置：實測不是等它做完等到永遠，就是當在驅動裡
      logf("[VIPLE-DUAL-BFAIL] 底下還有第二張卡壞掉後留著的裝置：instance 也留到行程結束");
      return;
    }
    vs_forget_instance(inst);
    {
      std::lock_guard lk(g_reg_mu);
      if (g_last_inst.inst == inst) {  // 銷毀後 loader 可能把同一個位址發給新的 instance，不可以再拿這份往下傳
        g_last_inst = g_insts.empty() ? InstInfo {} : g_insts.begin()->second;
      }
    }
    auto next = in.gipa ? (PFN_vkDestroyInstance) in.gipa(inst, "vkDestroyInstance") : nullptr;
    if (next) next(inst, alloc);
  }

  // 第二張卡上做不到一致結果的擴充：位址或 descriptor 內容是每張卡各自的、或 pipeline 的內容拿不到。
  // 分眼（viewport）時不廣告，DXVK 就會走傳統的 descriptor set 與完整的 pipeline。
  const char *const kHideExts[] = {
    "VK_EXT_descriptor_buffer", "VK_EXT_descriptor_heap", "VK_EXT_graphics_pipeline_library", "VK_EXT_shader_module_identifier",
    "VK_EXT_shader_object", "VK_EXT_device_generated_commands", "VK_NV_device_generated_commands", "VK_NV_device_generated_commands_compute",
    "VK_KHR_acceleration_structure", "VK_KHR_ray_tracing_pipeline", "VK_KHR_ray_query", "VK_KHR_ray_tracing_maintenance1", "VK_EXT_opacity_micromap", "VK_NV_ray_tracing",
    "VK_NVX_binary_import", "VK_NVX_image_view_handle", "VK_KHR_pipeline_binary", "VK_KHR_device_address_commands", "VK_EXT_mesh_shader", "VK_NV_mesh_shader", "VK_EXT_conditional_rendering", "VK_EXT_host_image_copy",
  };
  bool want_split_env() {
    static const bool on = [] {
      const char *e = vcfg("VIPLE_MIRROR_SPLIT");
      return e && std::strcmp(e, "viewport") == 0;
    }();
    return on;
  }
  bool hide_ext(const char *n) {
    for (const char *h : kHideExts)
      if (name_is(n, h)) return true;
    return false;
  }

  VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice phys, const char *layer, uint32_t *count, VkExtensionProperties *props) {
    if (layer && std::strcmp(layer, kLayerName) == 0) {
      if (count) *count = 0;
      return VK_SUCCESS;
    }
    InstInfo in = inst_of(phys);
    auto next = in.gipa ? (PFN_vkEnumerateDeviceExtensionProperties) in.gipa(in.inst, "vkEnumerateDeviceExtensionProperties") : nullptr;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    if (!want_split_env() || layer || !count) return next(phys, layer, count, props);
    uint32_t n = 0;
    VkResult r = next(phys, nullptr, &n, nullptr);
    if (r != VK_SUCCESS) return r;
    std::vector<VkExtensionProperties> all(n), keep;
    r = next(phys, nullptr, &n, all.data());
    if (r < VK_SUCCESS) return r;
    for (uint32_t i = 0; i < n; i++)
      if (!hide_ext(all[i].extensionName)) keep.push_back(all[i]);
    static std::atomic<int> once {0};
    if (once++ == 0) logfmt("隱藏 %zu 個第二張卡做不到一致結果的擴充（共 %u 個）", all.size() - keep.size(), n);
    if (!props) {
      *count = (uint32_t) keep.size();
      return VK_SUCCESS;
    }
    uint32_t w = std::min<uint32_t>(*count, (uint32_t) keep.size());
    std::copy_n(keep.begin(), w, props);
    *count = w;
    return w < keep.size() ? VK_INCOMPLETE : VK_SUCCESS;
  }

  bool enable_bda_replay(const void *pnext) {
    for (auto *n = (VkBaseOutStructure *) pnext; n; n = n->pNext) {
      if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
        auto *f = (VkPhysicalDeviceVulkan12Features *) n;
        if (f->bufferDeviceAddress) return (f->bufferDeviceAddressCaptureReplay = VK_TRUE) != 0;
      } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
        auto *f = (VkPhysicalDeviceBufferDeviceAddressFeatures *) n;
        if (f->bufferDeviceAddress) return (f->bufferDeviceAddressCaptureReplay = VK_TRUE) != 0;
      }
    }
    return false;
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDevice *out) {
    B8eTrace _t8e(1, "CreateDevice");
    auto *chain = find_layer_link<VkLayerDeviceCreateInfo>(ci->pNext);
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    VkLayerDeviceLink *link = chain->u.pLayerInfo;
    PFN_vkGetInstanceProcAddr next_gipa = link->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = link->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = link->pNext;
    InstInfo in = inst_of(phys);
    auto next_create = (PFN_vkCreateDevice) next_gipa(in.inst, "vkCreateDevice");
    if (t_creating_b) {
      logf("vkCreateDevice 重入（建 GPU B 的鏈不該走到這），只往下傳");
      return next_create ? next_create(phys, ci, alloc, out) : VK_ERROR_INITIALIZATION_FAILED;
    }
    // 應用程式要 buffer device address 時，多開「位址擷取重播」，第二張卡才能要到同樣的 GPU 位址（見 GetBda）。
    // B 不照 A 的位址配置時（vs_no_replay：多 pass 分眼＋BDA_DIFF=ignore＋延後配置／旁觀鏡頭）就不開：
    // A 的配置帶 CAPTURE_REPLAY 在 NVIDIA 上讓 A 的顯存忙碌暴增（12-09 host 實測 5060 Ti 桌球 90 Hz 每幀
    // GPU 6.7→2.6 ms、顯存忙碌 5.5→1.0 ms；單卡直通 probe 9.0→3.5 ms），而這時 B 根本不用那些位址。
    const bool bda = want_split_env() && !vs_no_replay() && enable_bda_replay(ci->pNext);
    bool has_khr_swap = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
      if (ci->ppEnabledExtensionNames[i] && std::strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
        has_khr_swap = true;
        break;
      }
    }
    VkDeviceCreateInfo ci_mod = *ci;
    std::vector<const char *> ext_mod;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT sm1_feat {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    bool spec_tried = false, spec_maint1 = false;
    std::string spec_off_why;
    const uint32_t target_hz = want_split_env() ? spec_hz() : 0;
    if (want_split_env() && has_khr_swap) {
      if (target_hz == 0) {
        spec_off_why = "VIPLE_MIRROR_SPECTATOR_HZ=0";
      } else if (!in.has_surf_maint1) {
        spec_off_why = "VK_EXT_surface_maintenance1 not available on instance";
      } else {
        auto enum_dev = (PFN_vkEnumerateDeviceExtensionProperties) next_gipa(in.inst, "vkEnumerateDeviceExtensionProperties");
        auto feat2 = (PFN_vkGetPhysicalDeviceFeatures2) next_gipa(in.inst, "vkGetPhysicalDeviceFeatures2");
        if (!feat2) feat2 = (PFN_vkGetPhysicalDeviceFeatures2) next_gipa(in.inst, "vkGetPhysicalDeviceFeatures2KHR");
        bool ext_sup = false;
        if (enum_dev) {
          uint32_t ne = 0;
          if (enum_dev(phys, nullptr, &ne, nullptr) == VK_SUCCESS && ne) {
            std::vector<VkExtensionProperties> props(ne);
            if (enum_dev(phys, nullptr, &ne, props.data()) >= VK_SUCCESS) {
              for (uint32_t i = 0; i < ne; i++) {
                if (std::strcmp(props[i].extensionName, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) == 0) {
                  ext_sup = true;
                  break;
                }
              }
            }
          }
        }
        bool feat_sup = false;
        if (ext_sup && feat2) {
          VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT qf {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
          VkPhysicalDeviceFeatures2 qf2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
          qf2.pNext = &qf;
          feat2(phys, &qf2);
          feat_sup = (qf.swapchainMaintenance1 == VK_TRUE);
        }
        if (!ext_sup) spec_off_why = "VK_EXT_swapchain_maintenance1 extension not supported";
        else if (!feat_sup) spec_off_why = "swapchainMaintenance1 feature not supported";
        else {
          bool has_ext = false;
          for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
            if (ci->ppEnabledExtensionNames[i] && std::strcmp(ci->ppEnabledExtensionNames[i], VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) == 0) {
              has_ext = true;
              break;
            }
          }
          bool has_feat_node = false, feat_node_on = false;
          for (const auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT) {
              has_feat_node = true;
              feat_node_on = (((const VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT *) n)->swapchainMaintenance1 == VK_TRUE);
              break;
            }
          }
          if (has_feat_node && !feat_node_on) {
            spec_off_why = "application provided swapchainMaintenance1=VK_FALSE";
          } else {
            if (!has_ext) {
              ext_mod.reserve(ci->enabledExtensionCount + 1);
              for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) ext_mod.push_back(ci->ppEnabledExtensionNames[i]);
              ext_mod.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
              ci_mod.enabledExtensionCount = (uint32_t) ext_mod.size();
              ci_mod.ppEnabledExtensionNames = ext_mod.data();
            }
            if (!has_feat_node) {
              sm1_feat.swapchainMaintenance1 = VK_TRUE;
              sm1_feat.pNext = (void *) ci_mod.pNext;
              ci_mod.pNext = &sm1_feat;
            }
            spec_tried = true;
          }
        }
      }
    }
    VkResult r = next_create ? next_create(phys, spec_tried ? &ci_mod : ci, alloc, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS && spec_tried && next_create) {
      r = next_create(phys, ci, alloc, out);
      spec_tried = false;
      spec_off_why = "vkCreateDevice rejected VK_EXT_swapchain_maintenance1";
    }
    spec_maint1 = spec_tried && r == VK_SUCCESS;
    int no = ++g_dev_no;
    logfmt("vkCreateDevice #%d engine='%s' VkResult=%d", no, in.engine.c_str(), (int) r);
    if (r != VK_SUCCESS) return r;
    // 每個裝置一份狀態。GPU B 要到這個裝置第一次建物件才建，探測裝置建完就關的話不會動到第二張卡。
    State *st = new State;
    DevScope sc(st);
    g.devno = no;
    g.app_devices = no;
    g.engine = in.engine;
    if (!in.engine.empty() && in.engine != "DXVK" && want_split_env()) {
      const char *me = vcfg("VIPLE_MIRROR_MP_ENGINE");
      g.nvk_log = true;
      g.nvk = mp_mode() == 1 && me && in.engine == me;
    }
    g.instance = in.inst;
    g.next_gipa = in.gipa;
    g.layer_create = in.create;
    g.layer_destroy = in.destroy;
    g.bda = bda;
    std::lock_guard lk(g.mu);
    {
      std::lock_guard rk(g_reg_mu);
      g_devs[disp_key(*out)] = st;
      g_reg_gen.fetch_add(1, std::memory_order_release);
    }
    g.next_gdpa = next_gdpa;
    g.dev_a = *out;
    g.disp_dev = VK_NULL_HANDLE;
    g.phys_a = phys;
    g.qreqs.clear();
    if (ci->queueCreateInfoCount > 0) {
      g.qfam_a = ci->pQueueCreateInfos[0].queueFamilyIndex;
      g.qcount = ci->pQueueCreateInfos[0].queueCount ? ci->pQueueCreateInfos[0].queueCount : 1;
      g.qprio.assign(ci->pQueueCreateInfos[0].pQueuePriorities, ci->pQueueCreateInfos[0].pQueuePriorities + g.qcount);
      for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++) {
        State::QFamReq r;
        r.fam = ci->pQueueCreateInfos[i].queueFamilyIndex;
        r.count = ci->pQueueCreateInfos[i].queueCount ? ci->pQueueCreateInfos[i].queueCount : 1;
        if (ci->pQueueCreateInfos[i].pQueuePriorities)
          r.prio.assign(ci->pQueueCreateInfos[i].pQueuePriorities, ci->pQueueCreateInfos[i].pQueuePriorities + r.count);
        else r.prio.assign(r.count, 1.f);
        g.qreqs.push_back(std::move(r));
      }
    }
    g.qprops_a.clear();
    g.fam_b_of_a.clear();
    {
      auto qfa = (PFN_vkGetPhysicalDeviceQueueFamilyProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceQueueFamilyProperties");
      if (qfa && phys) {
        uint32_t nq = 0;
        qfa(phys, &nq, nullptr);
        if (nq) {
          g.qprops_a.resize(nq);
          qfa(phys, &nq, g.qprops_a.data());
        }
      }
      logfmt("應用程式裝置 queue family 數=%zu", g.qprops_a.size());
      for (uint32_t i = 0; i < g.qprops_a.size(); i++)
        logfmt("  A family %u flags=0x%x n=%u", i, (unsigned) g.qprops_a[i].queueFlags, (unsigned) g.qprops_a[i].queueCount);
      // qfam_a 代表「圖形 family」。應用程式若把 compute/transfer 放在第一筆，不能拿它當圖形。
      if (g.qfam_a >= g.qprops_a.size() || !(g.qprops_a[g.qfam_a].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
        for (auto &r : g.qreqs)
          if (r.fam < g.qprops_a.size() && (g.qprops_a[r.fam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            g.qfam_a = r.fam;
            g.qcount = r.count;
            g.qprio = r.prio;
            logfmt("應用程式第一筆 queue 不是圖形，qfam_a 改用 %u", g.qfam_a);
            break;
          }
      }
    }
    g.exts.clear();
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) g.exts.emplace_back(ci->ppEnabledExtensionNames[i]);
    g.ext_ptrs.clear();
    for (auto &s : g.exts) g.ext_ptrs.push_back(s.c_str());
    if (ci->pEnabledFeatures) {
      g.features = *ci->pEnabledFeatures;
      g.has_features = true;
    }
    g.occl_precise = ci->pEnabledFeatures && ci->pEnabledFeatures->occlusionQueryPrecise;  // §EYE-INTER 的 probe 要用
    for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext)
      if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) g.occl_precise = ((const VkPhysicalDeviceFeatures2 *) n)->features.occlusionQueryPrecise;
    init_split();
    g.spec_maint1 = spec_maint1;
    if (g.spec_maint1) {
      auto rel_fn = (PFN_vkReleaseSwapchainImagesEXT) next_gdpa(*out, "vkReleaseSwapchainImagesEXT");
      if (!rel_fn) {
        g.spec_maint1 = false;
        spec_off_why = "vkReleaseSwapchainImagesEXT entry point missing";
      }
    }
    if (g.split_viewport && has_khr_swap) {
      if (mp_mode() == 2) {
        g.spec_disabled = true;
        g.spec_log_off = true;
        logf("[VIPLE-VR-DUAL] spectator-throttle: disabled (VIPLE_MIRROR_MP=probe pass-through)");
      } else if (!g.spec_maint1) {
        g.spec_disabled = true;
        g.spec_log_off = true;
        logfmt("[VIPLE-VR-DUAL] spectator-throttle: disabled (%s)", spec_off_why.empty() ? "unsupported" : spec_off_why.c_str());
      }
    }
    if (!g.feat_captured) {
      capture_device_features(ci->pNext);
      g.feat_captured = true;
    }
    fill_uuid(phys, g.uuid_a, &g.period_a, g.name_a, sizeof g.name_a);
    auto enum_pd = (PFN_vkEnumeratePhysicalDevices) g.next_gipa(g.instance, "vkEnumeratePhysicalDevices");
    uint32_t n = 0;
    std::vector<VkPhysicalDevice> devs;
    if (enum_pd && enum_pd(g.instance, &n, nullptr) == VK_SUCCESS && n) {
      devs.resize(n);
      enum_pd(g.instance, &n, devs.data());
    }
    // Wine／DXVK 的 phys handle 跟 loader 列舉出來的不是同一個指標。用 deviceUUID 認卡，
    // 不要把「第一個對不上的指標」當成第二張卡——那一張通常就是應用程式正在用的 GPU0。
    auto uuid_zero = [](const uint8_t *u) {
      for (int i = 0; i < 16; i++)
        if (u[i]) return false;
      return true;
    };
    struct Cand {
      VkPhysicalDevice d;
      uint8_t uuid[16];
      float per;
      char nm[128];
    };
    std::vector<Cand> cands;
    cands.reserve(devs.size());
    for (auto d : devs) {
      Cand c {};
      c.d = d;
      fill_uuid(d, c.uuid, &c.per, c.nm, sizeof c.nm);
      cands.push_back(c);
    }
    bool a_zero = uuid_zero(g.uuid_a);
    int idx_a = -1;
    for (int i = 0; i < (int) cands.size(); i++) {
      bool ptr = cands[i].d == phys;
      bool uid = !a_zero && memcmp(cands[i].uuid, g.uuid_a, 16) == 0;
      char ha[40] {}, hb[40] {};
      for (int k = 0; k < 16; k++) {
        sprintf(ha + k * 2, "%02x", cands[i].uuid[k]);
        sprintf(hb + k * 2, "%02x", g.uuid_a[k]);
      }
      logfmt("列舉 phys %p 『%s』 uuid=%s 應用程式uuid=%s ptr=%d uuid對上=%d", (void *) cands[i].d, cands[i].nm, ha, hb, ptr ? 1 : 0, uid ? 1 : 0);
      if (idx_a < 0 && (ptr || uid)) idx_a = i;
    }
    int idx_b = -1;
    // 開發用（預設關）：VIPLE_MIRROR_DEV_SAME_GPU=1 讓「第二張卡」就是應用程式那張卡——同一張卡建兩個 VkDevice，
    // 只有一張卡的機器也能驗命令鏡像、兩條擷取連線、逐像素核對。兩個裝置搶同一顆 GPU，效能數字沒有意義；
    // 正式場次的設定由 server 下發，白名單不會帶這個鍵。
    const char *dev_same = vcfg("VIPLE_MIRROR_DEV_SAME_GPU");
    if (dev_same && dev_same[0] == '1' && idx_a >= 0) {
      idx_b = idx_a;
      logf("[開發用] VIPLE_MIRROR_DEV_SAME_GPU=1：GPU B 也用應用程式那張卡（同一張卡兩個 VkDevice，只驗正確性，效能沒有意義）");
    }
    for (int i = 0; i < (int) cands.size() && idx_b < 0; i++) {
      if (i == idx_a) continue;
      if (!a_zero && memcmp(cands[i].uuid, g.uuid_a, 16) == 0) continue;
      idx_b = i;
      break;
    }
    if (idx_a < 0 && (int) cands.size() >= 2) {
      // UUID 是空的、指標也對不上。DXVK 幾乎都拿列舉的第一張（桌面那張）。第二張才是另一塊 GPU。
      idx_b = (int) cands.size() - 1;
      logf("警告：認不出應用程式的 phys，GPU B 改用列舉的最後一張");
    } else if (idx_a < 0) {
      logf("警告：CreateDevice 的 phys 不在 next 列舉裡，handle 層級可能不同");
    }
    if (idx_b >= 0) {
      g.phys_b = cands[idx_b].d;
      memcpy(g.uuid_b, cands[idx_b].uuid, 16);
      g.period_b = cands[idx_b].per;
      snprintf(g.name_b, sizeof g.name_b, "%s", cands[idx_b].nm);
      logfmt("GPU B 選第 %d 張『%s』", idx_b, g.name_b);
    } else {
      logf("警告：沒有可當 GPU B 的另一張卡");
    }
    // 給 OpenXR runtime 問的狀態：分眼設定成立而且有第二張卡＝交給 layer 擷取；否則 runtime 自己擷取並排
    if (!g.split_viewport && !g.split_eye) set_dual_state(viple_vr_ipc::LayerState::DualDeclined, "no split settings (pass-through)");
    else if (idx_b < 0) set_dual_state(viple_vr_ipc::LayerState::DualDeclined, "no second GPU");
    else set_dual_state(viple_vr_ipc::LayerState::DualReady, g.name_b);
    g.qfam_b = g.qfam_a;
    g.qprops_b.clear();
    auto qf = (PFN_vkGetPhysicalDeviceQueueFamilyProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (qf && g.phys_b) {
      uint32_t nq = 0;
      qf(g.phys_b, &nq, nullptr);
      if (nq) {
        g.qprops_b.resize(nq);
        qf(g.phys_b, &nq, g.qprops_b.data());
      }
      for (uint32_t i = 0; i < g.qprops_b.size(); i++)
        logfmt("  B family %u flags=0x%x n=%u", i, (unsigned) g.qprops_b[i].queueFlags, (unsigned) g.qprops_b[i].queueCount);
      if (g.qfam_b >= g.qprops_b.size() || !(g.qprops_b[g.qfam_b].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
        for (uint32_t i = 0; i < g.qprops_b.size(); i++)
          if (g.qprops_b[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            g.qfam_b = i;
            break;
          }
      }
    }
    build_fam_map();
    if (g.nvk_log) nvk_log_exts();
    logfmt("vkCreateDevice #%d 『%s』。GPU B 稍後才建（避開 terminator 開完即關）", g.app_devices, g.name_a);
    return r;
  }

  void s1b_stop_workers();

  // 關裝置：只動這個裝置自己的狀態。GPU B 用 loader 給的 pfnLayerDestroyDevice 關（直接叫驅動的 vkDestroyDevice 會讓
  // loader 留著一份已銷毀的裝置，之前「關 B 會讓驅動崩潰」就是這樣來的）。
  VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice dev, const VkAllocationCallbacks *alloc) {
    B8eTrace _t8e(2, "DestroyDevice");
    if (!dev) return;
    hit("vkDestroyDevice");
    PFN_vkDestroyDevice next = g.next_gdpa ? (PFN_vkDestroyDevice) g.next_gdpa(dev, "vkDestroyDevice") : nullptr;
    if (t_dev != &g_none) {
      wd_unregister();  // §DUAL-WD：看門狗不再讀這個裝置（下面開始拆）
      if (g.out_local) s1b_stop_workers();
      pv_stop();  // §DUAL-VERIFY：背景執行緒要在拿 g.mu 之前停
      std::lock_guard lk(g.mu);
      if (g.dev_b || g.present_calls) {
        prof_dump();
        dump_stats();
        log_flush(5000);  // 收場：背景 log 寫完才往下（之後應用程式可能直接 _exit）
      }
      bq_stop();
      s1b_reset_dev();
      ei_device_gone();  // §EYE-INTER
      if (g.rptime && !g.out_local) {
        if (g.A.device_wait) g.A.device_wait(dev);
        rptime_poll(true);
      }
      slow_free_flush(5000);  // 交給背景執行緒的記憶體釋放要在關 GPU B 的裝置之前做完
      for (auto l : g.dead_dsls_a)
        if (g.A.destroy_dsl) g.A.destroy_dsl(dev, l, nullptr);
      g.dead_dsls_a.clear();
      if (g.cap_sock >= 0) vos::conn_close(g.cap_sock);
      if (g.cap_sock2 >= 0) vos::conn_close(g.cap_sock2);
      g.cap_sock = g.cap_sock2 = -1;
      // Windows：擷取環匯出的 NT handle 留到這裡才關（vos::export_forget；Linux 什麼都不做）
      for (int e = 0; e < 2; e++)
        for (int s = 0; s < 3; s++)
          if (g.cap_mem[e][s]) vos::export_forget(cap_on_b(e) ? g.dev_b : devA(), g.cap_mem[e][s]);
      {
        bool has_tmp_a = false;
        for (int e = 0; e < 2; e++)
          if (!g.cap_scale_tmp[e].on_b && (g.cap_scale_tmp[e].img || g.cap_scale_tmp[e].mem)) has_tmp_a = true;
        if (has_tmp_a) {
          if (g.A.device_wait) g.A.device_wait(dev);
          for (int e = 0; e < 2; e++)
            if (!g.cap_scale_tmp[e].on_b) drop_scale_tmp_eye(e, dev);
        }
      }
      pre_ring_drop(0, "device destroy", dev);  // §DUAL-RING-EARLY：第一張卡那一份要在裝置關掉之前拿掉
      if (g.dev_b && g.b_gone) {
        // §DUAL-BFAIL：B 卡住或遺失過。它的裝置與物件留到行程結束：關它可能要等它做完，遊戲會卡在結束的地方
        own_hold_forget();
        pre_ring_drop(1, nullptr);
        shr_destroy();
        b_inject_release();
        g.dev_b = VK_NULL_HANDLE;
        {
          std::lock_guard rk(g_reg_mu);
          if (auto it = g_insts.find(disp_key(g.instance)); it != g_insts.end()) it->second.keep = true;
        }
        logfmt("裝置 #%d 結束：第二張卡中途壞掉過，它的裝置不關、留到行程結束", g.devno);
      } else if (g.dev_b) {
        if (g.B.device_wait) g.B.device_wait(g.dev_b);
        shr_destroy();  // §DUAL-SHARED：B 做完了（背景執行緒一定會觸發它在等的 timeline），物件還在
        if (g.layer_destroy && g.B.destroy_device) {
          VkDevice db = g.dev_b;
          PFN_vkDestroyDevice db_fn = g.B.destroy_device;
          g.dev_b = VK_NULL_HANDLE;
          destroy_b_objects(db);
          g.layer_destroy(db, nullptr, db_fn);
          logfmt("裝置 #%d 結束：GPU B 的裝置也關了", g.devno);
        }
      } else logfmt("裝置 #%d 結束：沒有建過 GPU B", g.devno);
      if (g.rptime) {
        rptime_destroy_dev(0);
      }
      cs_split_destroy();
      pv_free();
      qd_free();
      spec_destroy_all();
      void *key = disp_key(dev);
      std::lock_guard rk(g_reg_mu);
      auto it = g_devs.find(key);
      if (it != g_devs.end() && it->second == t_dev) g_devs.erase(it);
      g_reg_gen.fetch_add(1, std::memory_order_release);
      g.dev_a = g.dev_app = g.disp_dev = VK_NULL_HANDLE;
    }
    slow_free_flush(5000);  // 這個裝置上交給背景執行緒的釋放要在關裝置之前做完
    if (next) next(dev, alloc);
  }

  void note_app_queue(VkQueue q, uint32_t fam, uint32_t idx, VkDeviceQueueCreateFlags flags) {
    if (!q) return;
    for (auto &aq : g.app_queues) {
      if (aq.q != q) continue;
      aq.fam = fam;
      aq.idx = idx;
      aq.flags = flags;
      g.qfam_of[K(q)] = fam;
      return;
    }
    g.app_queues.push_back({q, fam, idx, flags});
    g.qfam_of[K(q)] = fam;
    if (!g.queue_a && fam == g.qfam_a && idx == 0) g.queue_a = q;
  }

  void map_app_queue_b(VkQueue q, uint32_t fam, uint32_t idx, VkDeviceQueueCreateFlags flags) {
    if (!q || !g.dev_b) return;
    uint32_t famb = map_fam_b(fam);
    uint32_t bidx = idx;
    if (famb < g.qprops_b.size() && bidx >= g.qprops_b[famb].queueCount) bidx = 0;
    VkQueue qb = VK_NULL_HANDLE;
    if (g.B.get_queue2 && flags) {
      VkDeviceQueueInfo2 qi {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2};
      qi.flags = flags;
      qi.queueFamilyIndex = famb;
      qi.queueIndex = bidx;
      g.B.get_queue2(g.dev_b, &qi, &qb);
    }
    if (!qb && g.B.get_queue) g.B.get_queue(g.dev_b, famb, bidx, &qb);
    if (!qb) {
      logfmt("GPU B 拿不到 queue family %u idx %u（app family %u）", famb, bidx, fam);
      return;
    }
    auto old = g.queues.find(K(q));
    bool same = old != g.queues.end() && old->second == K(qb);
    g.queues[K(q)] = K(qb);
    if (famb == g.qfam_b && bidx == 0) g.queue_b = qb;
    if (same) return;  // 應用程式每次要 queue 都會進來，只在對應改變時記 log
    logfmt("queue 對應 app=%p fam=%u idx=%u → B=%p fam=%u idx=%u", (void *) q, fam, idx, (void *) qb, famb, bidx);
  }

  VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice dev, uint32_t fam, uint32_t idx, VkQueue *out) {
    std::lock_guard lk(g.mu);
    hit("vkGetDeviceQueue");
    seen_dev(dev);
    init_split();
    // 不要在這裡建 GPU B。DXVK 的探測裝置也會來拿 queue，那時候建 B 會用錯的功能鏈，而且銷毀 B 會讓驅動崩潰。
    // B8e：只處理被鏡像的裝置。別的裝置（探測裝置、第二個裝置）的 queue 記進 g.queue_a，
    // 之後 copy_out_now() 就會拿 A 的分派表去送別人家的 queue（SIGSEGV addr=0x288）。
    // §REVIEW-1215 R031：seen_dev 已把應用程式實際使用的 handle（可能被 loader 包裝）記成 devA()，要用它判斷。
    // 還沒有被鏡像的裝置（dev_a 是空的，包含查不到狀態的裝置）照舊直通，不可只因 seen_dev 剛記下它就當成 A
    if (!g.dev_a || dev != devA()) {
      auto fn = g.next_gdpa ? (PFN_vkGetDeviceQueue) g.next_gdpa(dev, "vkGetDeviceQueue") : nullptr;
      if (fn) fn(dev, fam, idx, out);
      return;
    }
    load_a_disp(g.dev_a ? g.dev_a : dev);
    if (g.A.get_queue) g.A.get_queue(dev, fam, idx, out);
    if (out && *out) {
      note_app_queue(*out, fam, idx, 0);
      map_app_queue_b(*out, fam, idx, 0);
    }
  }

  VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice dev, const VkDeviceQueueInfo2 *qi, VkQueue *out) {
    std::lock_guard lk(g.mu);
    hit("vkGetDeviceQueue2");
    seen_dev(dev);
    init_split();
    if (!g.dev_a || dev != devA()) {  // §REVIEW-1215 R031：同 GetDeviceQueue，用 devA() 判斷 loader 包裝後的 handle
      auto fn2 = g.next_gdpa ? (PFN_vkGetDeviceQueue2) g.next_gdpa(dev, "vkGetDeviceQueue2") : nullptr;
      if (fn2) fn2(dev, qi, out);
      else if (g.next_gdpa && qi) {
        auto fn = (PFN_vkGetDeviceQueue) g.next_gdpa(dev, "vkGetDeviceQueue");
        if (fn) fn(dev, qi->queueFamilyIndex, qi->queueIndex, out);
      }
      return;
    }
    load_a_disp(g.dev_a ? g.dev_a : dev);
    if (!qi) return;
    if (g.A.get_queue2) g.A.get_queue2(dev, qi, out);
    else if (g.A.get_queue) g.A.get_queue(dev, qi->queueFamilyIndex, qi->queueIndex, out);
    if (out && *out) {
      note_app_queue(*out, qi->queueFamilyIndex, qi->queueIndex, qi->flags);
      map_app_queue_b(*out, qi->queueFamilyIndex, qi->queueIndex, qi->flags);
    }
  }

  // 簡單的「A 成功才建 B、銷毀時兩邊都毀」

  template <class CreateFn, class Handle>
  VkResult mirror_create(const char *api, CreateFn bcreate, Handle *out_a_slot_unused, HMap *table, VkResult ar, Handle a_handle, const void *bci, Handle *b_out) {
    (void) api;
    (void) out_a_slot_unused;
    (void) bci;
    if (ar != VK_SUCCESS || !g.dev_b || !bcreate) return ar;
    Handle bh {};
    if (bcreate(g.dev_b, bci, nullptr, &bh) == VK_SUCCESS && bh) {
      if (table) (*table)[K(a_handle)] = K(bh);
      if (b_out) *b_out = bh;
    } else miss(api);
    return ar;
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice dev, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *ac, VkBuffer *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateBuffer");
    seen_dev(dev);
    ensure_b();
    if (!g.A.create_buffer) return VK_ERROR_INITIALIZATION_FAILED;
    VkBufferCreateInfo c2 = *ci;
    // §DUAL-READBACK：layer 要把 GPU 寫過的主機可見記憶體用 vkCmdCopyBuffer 抄到暫存，應用程式 buffer 需要 TRANSFER_SRC。
    // 兩張卡用同一份 c2（usage 一樣），記憶體需求各自照建立後的 buffer 查；layer 自己的內部 buffer 走 Disp 不經過這裡。
    // 可匯出／匯入的 buffer 兩邊的 usage 要一致，不改；pNext 帶 64 位元 usage 時 usage 欄位不算數，也不當成有。
    bool rb_src = true;
    for (auto *p = (const VkBaseInStructure *) ci->pNext; p; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO || p->sType == (VkStructureType) 1000470006 /* BUFFER_USAGE_FLAGS_2 */) rb_src = false;
    if (rb_src) c2.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    const bool addr = g.bda && (c2.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) && g.dev_b;
    if (addr) c2.flags |= VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    VkResult r = g.A.create_buffer(dev, &c2, ac, out);
    if (r == VK_SUCCESS) {
      s1b_note_buf(*out, ci->size, rb_src ? c2.usage : 0);
      obj_new(0, K(*out));
      if (ci->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) g.buf_ind.insert(K(*out));
      else g.buf_ind.erase(K(*out));
    }
    VkBufferOpaqueCaptureAddressCreateInfo oc {VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO};
    if (r == VK_SUCCESS && addr) {
      VkBufferDeviceAddressInfo ai {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
      ai.buffer = *out;
      if (auto f = (PFN_vkGetBufferOpaqueCaptureAddress) g.next_gdpa(dev, "vkGetBufferOpaqueCaptureAddress")) oc.opaqueCaptureAddress = f(dev, &ai);
      oc.pNext = c2.pNext;
      c2.pNext = &oc;
    }
    ci = &c2;
    if (r == VK_SUCCESS && addr && vs_no_replay()) {  // B 不要求同一個位址（見 AllocMem）
      c2.pNext = oc.pNext;
      c2.flags &= ~(VkBufferCreateFlags) VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    }
    if (r == VK_SUCCESS && g.B.create_buffer && g.dev_b) {
      VkBuffer bh = VK_NULL_HANDLE;
      VkResult br = g.B.create_buffer(g.dev_b, ci, nullptr, &bh);
      if (br != VK_SUCCESS && addr && !vs_no_replay() && !b_unused()) {
        // 第一張卡剛釋放又重用了這段 GPU 位址，第二張卡的釋放卻可能還留在錄製佇列、延後銷毀或背景釋放執行緒裡：全部清空再要一次
        const VkResult br0 = br;
        const uint64_t tr0 = now_ns();
        g.bda_retry++;
        s1b_flush_all_frees();
        br = g.B.create_buffer(g.dev_b, ci, nullptr, &bh);
        if (br == VK_SUCCESS) {
          if (g.bda_retry <= 8)
            logfmt("CreateBuffer B capture-replay addr=0x%llx size=%llu init failed (%d), retry succeeded in %.1f ms",
              (unsigned long long) oc.opaqueCaptureAddress, (unsigned long long) c2.size, (int) br0, (now_ns() - tr0) / 1e6);
        } else {
          g.bda_alloc_fail++;
          if (g.bda_alloc_fail <= 32)
            logfmt("CreateBuffer B capture-replay addr=0x%llx size=%llu failed (init=%d retry=%d, %.1f ms); fallback without replay bit",
              (unsigned long long) oc.opaqueCaptureAddress, (unsigned long long) c2.size, (int) br0, (int) br, (now_ns() - tr0) / 1e6);
          c2.pNext = oc.pNext;
          c2.flags &= ~(VkBufferCreateFlags) VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
          br = g.B.create_buffer(g.dev_b, ci, nullptr, &bh);
        }
      }
      if (br == VK_SUCCESS) g.buffers[K(*out)] = K(bh);
      else miss("vkCreateBuffer");
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyBuffer(VkDevice dev, VkBuffer h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyBuffer");
    s1b_forget_buf(h);
    auto it = g.buffers.find(K(h));
    if (it != g.buffers.end() && g.B.destroy_buffer) s1b_defer([b = as_h<VkBuffer>(it->second)] { g.B.destroy_buffer(g.dev_b, b, nullptr); });
    g.buffers.erase(K(h));
    obj_dead(0, K(h));
    if (g.A.destroy_buffer) g.A.destroy_buffer(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice dev, const VkImageCreateInfo *ci, const VkAllocationCallbacks *ac, VkImage *out) {
    B8eTrace _t8e(31, "CreateImage");  // §DUAL-WD
    std::lock_guard lk(g.mu);
    hit("vkCreateImage");
    seen_dev(dev);
    ensure_b();
    init_split();
    VkImageCreateInfo ci2 = *ci;
    // 右半要從 B 讀回再寫進 A。顏色附件補上 transfer，兩邊的 usage 才對得起來。
    if (g.split_viewport && (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
      ci2.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkResult r = g.A.create_image ? g.A.create_image(dev, &ci2, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) return r;
    Img im;
    im.w = ci2.extent.width;
    im.h = ci2.extent.height;
    im.format = ci2.format;
    im.depth = ci2.imageType == VK_IMAGE_TYPE_3D ? ci2.extent.depth : 1;
    im.mips = ci2.mipLevels;
    im.layers = ci2.arrayLayers;
    im.usage = ci2.usage;
    im.samples = (uint8_t) ci2.samples;
    if (g.B.create_image && g.dev_b) {
      VkImageCreateInfo cb2 = ci2;
      cb2.samples = asym_ms(ci2.samples);
      if (g.B.create_image(g.dev_b, &cb2, nullptr, &im.b) != VK_SUCCESS) {
        im.b = VK_NULL_HANDLE;
        miss("vkCreateImage");
      }
    }
    {
      std::string ch;
      bool odd = false;
      for (auto *n = (const VkBaseInStructure *) ci2.pNext; n; n = n->pNext) ch += std::to_string((int) n->sType) + ",", odd = odd || n->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
      static std::atomic<int> n_dbg {0};
      if ((odd || ((im.usage & 0x30) && im.w >= 1024)) && n_dbg.fetch_add(1) < 200) {
        logfmt("CreateImage：A=%p B=%p %ux%u fmt=%d samples=%d usage=0x%x flags=0x%x chain=%s tid=%d dev#%d", (void *) *out, (void *) im.b, im.w, im.h, (int) im.format, (int) im.samples, (unsigned) im.usage, (unsigned) ci2.flags, ch.c_str(), (int) vos::tid_now(), g.devno);
      }
    }
    if (im.layers == 2 && (im.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && !(im.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) g_mvs.n_depc.fetch_add(1, std::memory_order_relaxed);
    g.images[K(*out)] = im;
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice dev, VkImage h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyImage");
    qd_image_gone(K(h));  // §DUAL-QUAD
    auto it = g.images.find(K(h));
    if (it != g.images.end() && it->second.vs) vs_image_gone(K(h), it->second);  // B 上延後配置的影像：B 的影像在這裡銷毀
    if (it != g.images.end() && it->second.ep_w) ep_image_gone(it->second);
    ei_image_gone(K(h));  // §EYE-INTER
    if (it != g.images.end() && it->second.eye_scratch) cs_scratch_gone(it->second);
    if (it != g.images.end() && it->second.ext) shr_image_gone();  // §DUAL-SHARED
    if (it != g.images.end() && it->second.b && g.B.destroy_image) s1b_defer([b = it->second.b] { g.B.destroy_image(g.dev_b, b, nullptr); });
    if (it != g.images.end() && it->second.layers == 2 && (it->second.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && !(it->second.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
      g_mvs.n_depc.fetch_sub(1, std::memory_order_relaxed);
      for (auto &kv : g.images)
        if (kv.second.mvs_fwd_src == K(h)) kv.second.mvs_fwd_src = 0;  // 避免 handle 重用時誤撤回新影像
    }
    g.images.erase(K(h));
    if (g.A.destroy_image) g.A.destroy_image(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice dev, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *ac, VkImageView *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateImageView");
    VkResult r = g.A.create_view ? g.A.create_view(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) return r;
    obj_new(1, K(*out));
    View v;
    v.image = ci->image;
    if (auto im = g.images.find(K(ci->image)); im != g.images.end()) {
      const auto &r = ci->subresourceRange;
      const bool vol = im->second.depth > 1 && ci->viewType == VK_IMAGE_VIEW_TYPE_3D;
      v.usage = im->second.usage;
      v.ext = im->second.ext;
      v.mip = r.baseMipLevel, v.nm = r.levelCount;
      v.base = vol ? 0 : r.baseArrayLayer;
      v.n = vol ? VK_REMAINING_ARRAY_LAYERS : r.layerCount;
      // 分眼看「整張 2 層」是比 n == 2：寫成 REMAINING 的換算成實際層數，不然永遠認不出來
      if (g.nvk && !vol && v.n == VK_REMAINING_ARRAY_LAYERS && im->second.layers > v.base) v.n = im->second.layers - v.base;
    }
    if (g.B.create_view && g.dev_b && !b_unused() && !vs_view_defer(K(*out), ci)) {  // 影像在 B 上延後配置：view 等配置時再建
      VkImageViewCreateInfo bi = *ci;
      auto it = g.images.find(K(ci->image));
      if (it == g.images.end() || !it->second.b) miss("vkCreateImageView.image");
      else {
        bi.image = it->second.b;
        if (g.B.create_view(g.dev_b, &bi, nullptr, &v.b) != VK_SUCCESS) miss("vkCreateImageView");
      }
    }
    g.views[K(*out)] = v;
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice dev, VkImageView h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyImageView");
    auto it = g.views.find(K(h));
    if (it != g.views.end() && !it->second.b && !g.vs_lazy.empty()) vs_view_gone(K(h), K(it->second.image));
    if (it != g.views.end() && it->second.b && g.B.destroy_view) s1b_defer([b = it->second.b] { g.B.destroy_view(g.dev_b, b, nullptr); });
    g.views.erase(K(h));
    obj_dead(1, K(h));
    if (g.A.destroy_view) g.A.destroy_view(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateSampler(VkDevice dev, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *ac, VkSampler *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateSampler");
    ensure_b();
    VkResult r = g.A.create_sampler ? g.A.create_sampler(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS) obj_new(2, K(*out));
    if (r == VK_SUCCESS && g.B.create_sampler) {
      VkSampler bh = VK_NULL_HANDLE;
      if (g.B.create_sampler(g.dev_b, ci, nullptr, &bh) == VK_SUCCESS) g.samplers[K(*out)] = K(bh);
      else miss("vkCreateSampler");
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroySampler(VkDevice dev, VkSampler h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroySampler");
    auto it = g.samplers.find(K(h));
    if (it != g.samplers.end() && g.B.destroy_sampler) s1b_defer([b = as_h<VkSampler>(it->second)] { g.B.destroy_sampler(g.dev_b, b, nullptr); });
    g.samplers.erase(K(h));
    obj_dead(2, K(h));
    if (g.A.destroy_sampler) g.A.destroy_sampler(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateShader(VkDevice dev, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *ac, VkShaderModule *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateShaderModule");
    ensure_b();
    VkResult r = g.A.create_shader ? g.A.create_shader(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS) {
      CsModInfo mi;
      spirv_cs_info(ci->pCode, ci->codeSize / 4, mi);
      if (mi.lx || mi.mod_ok || mi.csio.known) g.cs_mod[K(*out)] = std::move(mi);
      else g.cs_mod.erase(K(*out));
      if (mvs_need()) mvs_mod_new(K(*out), ci->pCode, ci->codeSize / 4);
      if (ei_cfg()) ei_note_module(K(*out), ci->pCode, ci->codeSize / 4);  // §EYE-INTER
    }
    if (r == VK_SUCCESS && g.B.create_shader) {
      VkShaderModule bh = VK_NULL_HANDLE;
      if (asym_module(ci, &bh) == VK_SUCCESS) g.shaders[K(*out)] = K(bh);
      else miss("vkCreateShaderModule");
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyShader(VkDevice dev, VkShaderModule h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyShaderModule");
    auto it = g.shaders.find(K(h));
    if (it != g.shaders.end()) asym_module_gone(it->second);
    if (it != g.shaders.end() && g.B.destroy_shader) g.B.destroy_shader(g.dev_b, as_h<VkShaderModule>(it->second), nullptr);
    g.shaders.erase(K(h));
    g.cs_mod.erase(K(h));
    g.ei_mods.erase(K(h));
    {
      // §REVIEW-1215 SV-R031：module 銷毀時清掉 MVS 留的 SPIR-V 副本（只在建 pipeline 時讀，那時 module 一定還在）；
      // 原本要等同一個 handle 值被重用才清，長時間遊玩會一直累積。鎖的順序與 CreateShader → mvs_mod_new 相同（g.mu → g_mvs.mu）
      std::lock_guard ml(g_mvs.mu);
      g_mvs.mod_code.erase(K(h));
    }
    if (g.A.destroy_shader) g.A.destroy_shader(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreatePLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *ac, VkPipelineLayout *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreatePipelineLayout");
    ensure_b();
    VkResult r = g.A.create_playout ? g.A.create_playout(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS || !g.B.create_playout) return r;
    g.playout_sets[K(*out)] = ci->setLayoutCount;
    std::vector<VkDescriptorSetLayout> sets(ci->setLayoutCount);
    bool ok = true;
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
      sets[i] = tr_u(g.dsls, ci->pSetLayouts[i], "vkCreatePipelineLayout.set");
      if (!sets[i]) ok = false;
    }
    if (!ok) return r;
    VkPipelineLayoutCreateInfo bi = *ci;
    bi.pSetLayouts = sets.empty() ? nullptr : sets.data();
    VkPipelineLayout bh = VK_NULL_HANDLE;
    if (g.B.create_playout(g.dev_b, &bi, nullptr, &bh) == VK_SUCCESS) g.playouts[K(*out)] = K(bh);
    else miss("vkCreatePipelineLayout");
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyPLayout(VkDevice dev, VkPipelineLayout h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyPipelineLayout");
    auto it = g.playouts.find(K(h));
    if (it != g.playouts.end() && g.B.destroy_playout) bq_drain(), g.B.destroy_playout(g.dev_b, as_h<VkPipelineLayout>(it->second), nullptr);
    g.playouts.erase(K(h));
    g.playout_sets.erase(K(h));
    if (g.A.destroy_playout) g.A.destroy_playout(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateRP(VkDevice dev, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *ac, VkRenderPass *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateRenderPass");
    ensure_b();
    VkResult r = g.A.create_rp ? g.A.create_rp(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && g.B.create_rp) {
      VkRenderPass bh = VK_NULL_HANDLE;
      if (g.B.create_rp(g.dev_b, ci, nullptr, &bh) == VK_SUCCESS) g.rps[K(*out)] = K(bh);
      else miss("vkCreateRenderPass");
    }
    if (r == VK_SUCCESS && g.nvk_log) nvk_note_rp(K(*out), ci);
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyRP(VkDevice dev, VkRenderPass h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyRenderPass");
    auto it = g.rps.find(K(h));
    if (it != g.rps.end() && g.B.destroy_rp) s1b_defer([b = as_h<VkRenderPass>(it->second)] { g.B.destroy_rp(g.dev_b, b, nullptr); });
    g.rps.erase(K(h));
    if (g.nvk_log) g.nvk_rp.erase(K(h));
    if (g.A.destroy_rp) g.A.destroy_rp(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateFB(VkDevice dev, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *ac, VkFramebuffer *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateFramebuffer");
    VkResult r = g.A.create_fb ? g.A.create_fb(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) return r;
    Fb fb;
    fb.w = ci->width;
    fb.h = ci->height;
    fb.layers = ci->layers ? ci->layers : 1;
    if (g.nvk_log) {
      fb.flags = ci->flags;
      if (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) {
        // 沒有綁定 view：pAttachments 無效，附件要到 begin 才知道，這條路還沒做
        g.fbs[K(*out)] = fb;
        if (g.nvk) nvk_give_up("imageless framebuffer");
        return r;
      }
      for (uint32_t i = 0; i < ci->attachmentCount; i++) fb.views.push_back(K(ci->pAttachments[i]));
    }
    fb.imgs.reserve(ci->attachmentCount);
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
      auto vt = g.views.find(K(ci->pAttachments[i]));
      if (vt != g.views.end()) {
        if (!fb.image) fb.image = vt->second.image;
        fb.imgs.push_back(K(vt->second.image));
      }
    }
    if (g.B.create_fb && g.dev_b) {
      std::vector<VkImageView> at(ci->attachmentCount);
      bool ok = true;
      for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        if (View *lv = g.views.get(K(ci->pAttachments[i])); lv && !lv->b) vs_materialize(K(lv->image), "framebuffer");  // 傳統 render pass 不延後
        auto vt = g.views.find(K(ci->pAttachments[i]));
        if (vt == g.views.end() || !vt->second.b) {
          ok = false;
          miss("vkCreateFramebuffer.view");
        } else at[i] = vt->second.b;
      }
      VkRenderPass rp = tr_u(g.rps, ci->renderPass, "vkCreateFramebuffer.rp");
      if (ok && rp) {
        VkFramebufferCreateInfo bi = *ci;
        bi.renderPass = rp;
        bi.pAttachments = at.data();
        if (g.B.create_fb(g.dev_b, &bi, nullptr, &fb.b) != VK_SUCCESS) miss("vkCreateFramebuffer");
      }
    }
    g.fbs[K(*out)] = fb;
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyFB(VkDevice dev, VkFramebuffer h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyFramebuffer");
    auto it = g.fbs.find(K(h));
    if (it != g.fbs.end() && it->second.b && g.B.destroy_fb) s1b_defer([b = it->second.b] { g.B.destroy_fb(g.dev_b, b, nullptr); });
    g.fbs.erase(K(h));
    if (g.A.destroy_fb) g.A.destroy_fb(dev, h, ac);
  }

  // 編譯 pipeline 可能要幾十到幾百毫秒，期間不可以拿著 g.mu（DXVK 在背景執行緒編譯，同時主執行緒還在錄製與送出）。
  // 做法：拿鎖把第二張卡要用的 handle 都換好，放鎖後兩張卡各自編譯，再拿鎖登記。
  VKAPI_ATTR VkResult VKAPI_CALL CreateGP(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *ac, VkPipeline *out) {
    B8eTrace _t8e(3, "CreateGP");
    hit("vkCreateGraphicsPipelines");
    struct One {
      bool ok = false;
      VkGraphicsPipelineCreateInfo bi {};
      VkPipelineMultisampleStateCreateInfo ms {};
      std::vector<std::unique_ptr<AsymStage>> stages;
      std::vector<VkPipelineShaderStageCreateInfo> st;
      std::vector<std::vector<uint8_t>> pstore;
      VkPipeline bp = VK_NULL_HANDLE;
      VkResult r = VK_SUCCESS;
    };
    std::vector<One> v(n);
    std::vector<int64_t> rp_vm(g.nvk ? n : 0, -1);  // 傳統 render pass 的 pipeline：所屬 subpass 的 viewMask
    {
      std::lock_guard lk(g.mu);
      ensure_b();
      if (g.nvk_log)
        for (uint32_t i = 0; i < n; i++) {
          nvk_log_pipe(ci[i].pNext);
          if (g.nvk) rp_vm[i] = nvk_pipe_vm(ci[i]);
        }
      for (uint32_t i = 0; i < n && g.B.create_gp && g.dev_b; i++) {
        One &o = v[i];
        o.ok = true;
        o.st.assign(ci[i].pStages, ci[i].pStages + ci[i].stageCount);
        for (auto &s : o.st)
          if (s.module && !(s.module = tr_u(g.shaders, s.module, "vkCreateGraphicsPipelines.shader"))) o.ok = false;
        for (auto &s : o.st) asym_stage(s, o.stages);
        o.bi = ci[i];
        o.bi.pStages = o.st.data();
        o.bi.layout = tr_u(g.playouts, ci[i].layout, "vkCreateGraphicsPipelines.layout");
        o.bi.renderPass = ci[i].renderPass ? tr_u(g.rps, ci[i].renderPass, "vkCreateGraphicsPipelines.rp") : VK_NULL_HANDLE;
        if (o.bi.basePipelineHandle) o.bi.basePipelineHandle = tr_u(g.pipes, ci[i].basePipelineHandle, "vkCreateGraphicsPipelines.base");
        o.bi.pNext = filter_pipe_pnext(ci[i].pNext, o.pstore);
        vrs_pipe(o.bi, o.pstore);  // 異色瞳不對稱開著時：B 的 pipeline 接受密度附件
        if (asym_ms_cap() && ci[i].pMultisampleState) {  // 取樣遮罩多出來的位元規格上會被忽略
          o.ms = *ci[i].pMultisampleState;
          o.ms.rasterizationSamples = asym_ms(o.ms.rasterizationSamples);
          o.bi.pMultisampleState = &o.ms;
        }
        if (!o.bi.layout || (ci[i].renderPass && !o.bi.renderPass)) o.ok = false;
      }
    }
    if (!g.A.create_gp) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = g.A.create_gp(dev, cache, n, ci, ac, out);
    // §REVIEW-1215 R031：Vulkan 規格要求建立失敗的 pipeline 將 out[i] 寫成 VK_NULL_HANDLE，下面依 out[i] 判斷是安全的
    for (uint32_t i = 0; i < n; i++)
      if (v[i].ok && out[i]) v[i].r = g.B.create_gp(g.dev_b, VK_NULL_HANDLE, 1, &v[i].bi, nullptr, &v[i].bp);
    if (mvs_need())
      for (uint32_t i = 0; i < n; i++)
        if (out[i]) {
          const uint32_t pf = mvs_pipe_new_f(K(out[i]), ci[i]);
          if (g_mvs.split > 0) mvs_pipe_eye(dev, out[i], ci[i], (v[i].ok && v[i].r == VK_SUCCESS && v[i].bp) ? &v[i].bi : nullptr, pf, rp_vm.empty() ? -1 : rp_vm[i]);
        }
    std::lock_guard lk(g.mu);
    for (uint32_t i = 0; i < n && g.dev_b; i++) {
      if (!out[i]) continue;
      xfb_note_pipe(out[i], ci[i]);
      if (ei_cfg()) ei_note_pipe(out[i], ci[i]);  // §EYE-INTER
      if (v[i].ok && v[i].r == VK_SUCCESS && v[i].bp) g.pipes[K(out[i])] = K(v[i].bp);
      else {
        miss("vkCreateGraphicsPipelines");
        if (g.missed["vkCreateGraphicsPipelines"] <= 3) logfmt("GPU B 建 pipeline 失敗 VkResult=%d", (int) v[i].r);
      }
    }
    return r;
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateCP(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *ac, VkPipeline *out) {
    B8eTrace _t8e(32, "CreateCP");  // §DUAL-WD
    hit("vkCreateComputePipelines");
    struct One {
      bool ok = false;
      VkComputePipelineCreateInfo bi {};
      std::vector<std::unique_ptr<AsymStage>> stages;
      std::vector<std::vector<uint8_t>> pstore;
      VkPipeline bp = VK_NULL_HANDLE;
      VkResult r = VK_SUCCESS;
    };
    std::vector<One> v(n);
    {
      std::lock_guard lk(g.mu);
      ensure_b();
      for (uint32_t i = 0; i < n && g.B.create_cp && g.dev_b; i++) {
        One &o = v[i];
        o.bi = ci[i];
        o.bi.stage.module = ci[i].stage.module ? tr_u(g.shaders, ci[i].stage.module, "vkCreateComputePipelines.shader") : VK_NULL_HANDLE;
        asym_stage(o.bi.stage, o.stages);
        o.bi.layout = tr_u(g.playouts, ci[i].layout, "vkCreateComputePipelines.layout");
        o.bi.basePipelineHandle = VK_NULL_HANDLE;
        o.bi.basePipelineIndex = -1;
        o.bi.pNext = filter_pipe_pnext(ci[i].pNext, o.pstore);
        o.ok = o.bi.layout && (!ci[i].stage.module || o.bi.stage.module);
      }
    }
    if (!g.A.create_cp) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = g.A.create_cp(dev, cache, n, ci, ac, out);
    // §REVIEW-1215 R031：建立失敗的 compute pipeline 依規格 out[i] 為 VK_NULL_HANDLE，不會把垃圾 handle 收進 g.pipes
    {
      std::lock_guard lk(g.mu);
      for (uint32_t i = 0; i < n; i++)
        if (out[i]) cs_note_pipe(out[i], ci[i]);
    }
    for (uint32_t i = 0; i < n; i++)
      if (v[i].ok && out[i]) v[i].r = g.B.create_cp(g.dev_b, VK_NULL_HANDLE, 1, &v[i].bi, nullptr, &v[i].bp);
    std::lock_guard lk(g.mu);
    for (uint32_t i = 0; i < n && g.dev_b; i++) {
      if (!out[i]) continue;
      if (v[i].ok && v[i].r == VK_SUCCESS && v[i].bp) g.pipes[K(out[i])] = K(v[i].bp);
      else {
        miss("vkCreateComputePipelines");
        if (!b_unused()) logfmt("GPU B 建 compute pipeline 失敗 VkResult=%d", (int) v[i].r);
      }
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyPipe(VkDevice dev, VkPipeline h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyPipeline");
    auto it = g.pipes.find(K(h));
    if (it != g.pipes.end() && g.B.destroy_pipe) s1b_defer([b = as_h<VkPipeline>(it->second)] { g.B.destroy_pipe(g.dev_b, b, nullptr); });
    g.pipes.erase(K(h));
    g.cs_pipes.erase(K(h));
    g.xfb_pipes.erase(K(h));
    g.ei_pipes.erase(K(h));
    if (g_mvs.n_eye_pipe.load(std::memory_order_relaxed)) mvs_pipe_gone(dev, h);
    if (g.A.destroy_pipe) g.A.destroy_pipe(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateCPool(VkDevice dev, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *ac, VkCommandPool *out) {
    B8eTrace _t8e(4, "CreateCPool");
    std::lock_guard lk(g.mu);
    hit("vkCreateCommandPool");
    ensure_b();
    VkResult r = g.A.create_cpool ? g.A.create_cpool(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && g.B.create_cpool) {
      VkCommandPoolCreateInfo bi = *ci;
      bi.queueFamilyIndex = map_fam_b(bi.queueFamilyIndex);
      bi.flags |= VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;  // 影子逐條重設；應用程式（DXVK）可能只用 vkResetCommandPool
      VkCommandPool bh = VK_NULL_HANDLE;
      if (g.B.create_cpool(g.dev_b, &bi, nullptr, &bh) == VK_SUCCESS) g.cpools[K(*out)] = K(bh);
      else miss("vkCreateCommandPool");
    }
    if (r == VK_SUCCESS && out) g.cpool_fam[K(*out)] = ci->queueFamilyIndex;
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyCPool(VkDevice dev, VkCommandPool h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyCommandPool");
    s1b_drain_b();
    // pool 關掉時裡面的 command buffer 一起作廢（應用程式不必逐條釋放），B 上每條影子的 fence 要一起收
    if (auto pc = g.pool_cbs.find(K(h)); pc != g.pool_cbs.end()) {
      for (uint64_t k : pc->second) {
        auto ci = g.cbs.find(k);
        if (ci == g.cbs.end()) continue;
        for (int i = 0; i < ci->second.ring_n; i++)
          if (ci->second.ring_fence[i] && g.B.destroy_fence) g.B.destroy_fence(g.dev_b, ci->second.ring_fence[i], nullptr);
        g.s1b_cbw.erase(k);
        exec_unref(ci->second);
        g.cbs.erase(ci);
        g.cb_gen++;
      }
      g.pool_cbs.erase(pc);
    }
    auto it = g.cpools.find(K(h));
    if (it != g.cpools.end() && g.B.destroy_cpool) bq_drain(), g.B.destroy_cpool(g.dev_b, as_h<VkCommandPool>(it->second), nullptr);
    g.cpools.erase(K(h));
    if (g.A.destroy_cpool) g.A.destroy_cpool(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL AllocCB(VkDevice dev, const VkCommandBufferAllocateInfo *ci, VkCommandBuffer *out) {
    B8eTrace _t8e(5, "AllocCB");
    std::lock_guard lk(g.mu);
    hit("vkAllocateCommandBuffers");
    VkResult r = g.A.alloc_cb ? g.A.alloc_cb(dev, ci, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) return r;
    auto pit = g.cpools.find(K(ci->commandPool));
    // 每條應用程式 CB 在 B 上留 8 條影子。DXVK 一幀 begin 好幾次，3 條會用完。
    const uint32_t nring = (uint32_t) kShadowRing;
    std::vector<VkCommandBuffer> bs((size_t) ci->commandBufferCount * nring);
    bool got = false;
    if (pit != g.cpools.end() && g.B.alloc_cb) {
      VkCommandBufferAllocateInfo bi = *ci;
      bi.commandPool = as_h<VkCommandPool>(pit->second);
      bi.commandBufferCount = ci->commandBufferCount * nring;
      bq_drain();
      got = g.B.alloc_cb(g.dev_b, &bi, bs.data()) == VK_SUCCESS;
      if (!got) miss("vkAllocateCommandBuffers");
    }
    uint32_t pool_fam = g.qfam_a;
    auto fit = g.cpool_fam.find(K(ci->commandPool));
    if (fit != g.cpool_fam.end()) pool_fam = fit->second;
    for (uint32_t i = 0; i < ci->commandBufferCount; i++) {
      Cb c;
      c.pool_fam = pool_fam;
      c.is_secondary = ci && ci->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
      if (got) {
        c.ring_n = (int) nring;
        VkFenceCreateInfo fi {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        for (uint32_t k = 0; k < nring; k++) {
          c.ring[k] = bs[(size_t) i * nring + k];
          c.ring_fresh[k] = 1;
          c.ring_st[k] = 0;
          if (g.B.create_fence) {
            if (g.B.create_fence(g.dev_b, &fi, nullptr, &c.ring_fence[k]) != VK_SUCCESS) {
              c.ring_fence[k] = VK_NULL_HANDLE;
              miss("vkAllocateCommandBuffers.fence");
            }
          }
        }
      }
      g.cbs[K(out[i])] = c;
      g.pool_cbs[K(ci->commandPool)].push_back(K(out[i]));
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL FreeCB(VkDevice dev, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs) {
    std::lock_guard lk(g.mu);
    hit("vkFreeCommandBuffers");
    s1b_drain_b();
    s1b_forget_cbs(n, cbs);
    auto pit = g.cpools.find(K(pool));
    if (pit != g.cpools.end() && g.B.free_cb) {
      std::vector<VkCommandBuffer> bs;
      for (uint32_t i = 0; i < n; i++) {
        auto it = g.cbs.find(K(cbs[i]));
        if (it == g.cbs.end()) continue;
        for (int k = 0; k < it->second.ring_n; k++) {
          if (it->second.ring_fence[k] && g.B.destroy_fence) g.B.destroy_fence(g.dev_b, it->second.ring_fence[k], nullptr);
          if (it->second.ring[k]) bs.push_back(it->second.ring[k]);
        }
        if (it->second.b) {
          bool seen = false;
          for (int k = 0; k < it->second.ring_n; k++)
            if (it->second.ring[k] == it->second.b) seen = true;
          if (!seen) bs.push_back(it->second.b);
        }
      }
      if (!bs.empty()) bq_drain(), g.B.free_cb(g.dev_b, as_h<VkCommandPool>(pit->second), (uint32_t) bs.size(), bs.data());
    }
    for (uint32_t i = 0; i < n; i++) {
      if (auto it = g.cbs.find(K(cbs[i])); it != g.cbs.end()) exec_unref(it->second);
      g.cbs.erase(K(cbs[i]));
      g.cb_gen++;
      std::erase(g.pool_cbs[K(pool)], K(cbs[i]));
    }
    if (g.A.free_cb) g.A.free_cb(dev, pool, n, cbs);
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateFence(VkDevice dev, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *ac, VkFence *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateFence");
    ensure_b();
    VkResult r = g.A.create_fence ? g.A.create_fence(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && g.B.create_fence) {
      Fen f;
      if (g.B.create_fence(g.dev_b, ci, nullptr, &f.b) != VK_SUCCESS) miss("vkCreateFence");
      g.fences[K(*out)] = f;
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyFence(VkDevice dev, VkFence h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyFence");
    auto it = g.fences.find(K(h));
    if (it != g.fences.end() && it->second.b && g.B.destroy_fence) g.B.destroy_fence(g.dev_b, it->second.b, nullptr);
    g.fences.erase(K(h));
    if (g.A.destroy_fence) g.A.destroy_fence(dev, h, ac);
  }

  VKAPI_ATTR VkResult VKAPI_CALL ResetFences(VkDevice dev, uint32_t n, const VkFence *fs) {
    std::lock_guard lk(g.mu);
    hit("vkResetFences");
    if (g.B.reset_fences) {
      std::vector<VkFence> bs;
      for (uint32_t i = 0; i < n; i++) {
        auto it = g.fences.find(K(fs[i]));
        if (it != g.fences.end() && it->second.b) bs.push_back(it->second.b);
      }
      if (!bs.empty()) g.B.reset_fences(g.dev_b, (uint32_t) bs.size(), bs.data());
    }
    // §REVIEW-1215 R031：重置 fence 後清掉上一次提交留下的一次性 join／B 等待狀態，避免下次等待重送或誤判
    for (uint32_t i = 0; i < n; i++) {
      auto it = g.fences.find(K(fs[i]));
      if (it == g.fences.end()) continue;
      it->second.join = false;
      it->second.wait_b = false;
      it->second.b_wait = VK_NULL_HANDLE;
      it->second.nsignal = 0;
      for (auto &s : it->second.signals) s = VK_NULL_HANDLE;
    }
    return g.A.reset_fences ? g.A.reset_fences(dev, n, fs) : VK_SUCCESS;
  }

  VKAPI_ATTR VkResult VKAPI_CALL CreateQP(VkDevice dev, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *ac, VkQueryPool *out) {
    std::lock_guard lk(g.mu);
    hit("vkCreateQueryPool");
    ensure_b();
    VkResult r = g.A.create_qp ? g.A.create_qp(dev, ci, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && g.B.create_qp) {
      Qp q;
      q.type = ci->queryType;
      if (g.out_local) {  // 第二張卡的 occlusion query 用 layer 自己的格子；其他種類只在第一張卡算
        if (q.type == VK_QUERY_TYPE_OCCLUSION) q.slots.resize(ci->queryCount);
      } else if (g.B.create_qp(g.dev_b, ci, nullptr, &q.b) != VK_SUCCESS) miss("vkCreateQueryPool");
      g.qps[K(*out)] = q;
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL DestroyQP(VkDevice dev, VkQueryPool h, const VkAllocationCallbacks *ac) {
    std::lock_guard lk(g.mu);
    hit("vkDestroyQueryPool");
    auto it = g.qps.find(K(h));
    if (it != g.qps.end()) s2b_release(it->second, 0, (uint32_t) it->second.slots.size());
    if (it != g.qps.end() && it->second.b && g.B.destroy_qp) s1b_defer([b = it->second.b] { g.B.destroy_qp(g.dev_b, b, nullptr); });
    g.qps.erase(K(h));
    if (g.A.destroy_qp) g.A.destroy_qp(dev, h, ac);
  }

  struct AllocExtra {
    bool import = false;
    bool has_exp = false, has_ded = false, has_flags = false;
    VkExportMemoryAllocateInfo exp {};
    VkMemoryDedicatedAllocateInfo ded {};
    VkMemoryAllocateFlagsInfo flags {};
  };

  AllocExtra parse_alloc(const void *pnext) {
    AllocExtra e;
    for (auto *n = (const VkBaseInStructure *) pnext; n; n = n->pNext) {
      if (n->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO) {
        e.has_exp = true;
        e.exp = *(const VkExportMemoryAllocateInfo *) n;
      } else if (n->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
        e.has_ded = true;
        e.ded = *(const VkMemoryDedicatedAllocateInfo *) n;
      } else if (n->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
        e.has_flags = true;
        e.flags = *(const VkMemoryAllocateFlagsInfo *) n;
      } else if ((int) n->sType == vos::kImportMemoryStype) {  // Linux 是 fd、Windows 是 win32 handle
        e.import = true;
      } else if (n->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && n->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
        miss("vkAllocateMemory.pNext");
      }
    }
    return e;
  }

  VKAPI_ATTR VkResult VKAPI_CALL AllocMem(VkDevice dev, const VkMemoryAllocateInfo *ci, const VkAllocationCallbacks *ac, VkDeviceMemory *out) {
    B8eTrace _t8e(29, "AllocMem");  // §DUAL-WD
    std::lock_guard lk(g.mu);
    hit("vkAllocateMemory");
    ensure_b();
    own_hold_retake_if_vacated();  // §DUAL-VRAM-RESERVE
    VkMemoryAllocateFlagsInfo *afi = nullptr;
    if (g.bda && g.dev_b)
      for (auto *n = (VkBaseOutStructure *) ci->pNext; n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO && (((VkMemoryAllocateFlagsInfo *) n)->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)) afi = (VkMemoryAllocateFlagsInfo *) n;
    const VkMemoryAllocateFlags afl = afi ? afi->flags : 0;
    if (afi) afi->flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    if (g.nvk_log) nvk_log_alloc(ci);
    const VkMemoryAllocateInfo *ca = ci;  // 送第一張卡的
    VkMemoryAllocateInfo ci_a = *ci;
    if (g.nvk) ci_a.allocationSize = nvk_ded_size_a(dev, ci), ca = &ci_a;
    VkResult r = g.A.alloc_mem ? g.A.alloc_mem(dev, ca, ac, out) : VK_ERROR_INITIALIZATION_FAILED;
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && g.A.alloc_mem) {
      slow_free_flush(2000);  // 背景執行緒手上可能還有沒還給驅動的記憶體：等它做完再要一次
      r = g.A.alloc_mem(dev, ca, ac, out);
    }
    if (afi) afi->flags = afl;
    if (r != VK_SUCCESS) return r;
    VkMemoryOpaqueCaptureAddressAllocateInfo moc {VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO};
    if (afi)
      if (auto f = (PFN_vkGetDeviceMemoryOpaqueCaptureAddress) g.next_gdpa(dev, "vkGetDeviceMemoryOpaqueCaptureAddress")) {
        VkDeviceMemoryOpaqueCaptureAddressInfo ai {VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO};
        ai.memory = *out;
        moc.opaqueCaptureAddress = f(dev, &ai);
      }
    Mem m;
    m.size = m.size_a = ca->allocationSize;
    m.type_a = ci->memoryTypeIndex;
    VkMemoryPropertyFlags fl = type_flags(g.mem_a, ci->memoryTypeIndex);
    m.host = (fl & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    m.coherent = (fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    m.cached = (fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    m.local_a = (fl & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    m.key = K(*out);
    AllocExtra ex = parse_alloc(ci->pNext);
    m.dedicated = ex.has_ded;  // 原始配置是不是 dedicated（下面 B 的鏡像可能改 ex，但 A 這一塊不能別名）
    if (ex.import) {
      // 匯入的記憶體（2026-12-08 Pixel Dungeon VR：同一個行程裡另一個 VkDevice 匯出、繪圖裝置匯入的 1920x1080 fmt=44 影像，
      // 每塊 8847360 位元組；那個裝置做什麼用的沒有查證）：
      // handle 指的是第一張卡的記憶體，第二張卡匯入不了。以前第二張卡這裡什麼都不配，綁在它上面的影像／buffer 在第二張卡上沒有記憶體，
      // 第二張卡一用到就 MMU fault（2026-12-08 Xid 13「Graphics SM Warp Exception: MMU Fault」，server 記失敗、之後一律單卡）。
      // 改成第二張卡配一塊同樣大小的一般記憶體（下面照常配置；匯入的 pNext 本來就不會轉給第二張卡）：第二張卡不再存取無效位址。
      // 內容（2026-12-17 §DUAL-SHARED）：那個裝置是解碼影片的，繪圖裝置取樣這些影像；第二張卡這一份沒有人寫，右眼的影片是空的。
      // 綁在上面的影像記成 Img::ext，第二張卡每次要讀之前由 viple_layer_shared.inc 從第一張卡經主機記憶體補過來。
      // 匯入的 buffer 不補（還沒看到有人用）。匯入的記憶體不延後配置（下面的 vs_defer_alloc）：延後的話 copy 會整筆跳過。
      miss("vkAllocateMemory.import");
      m.ext = true;
      static std::atomic<int> n_imp {0};
      if (n_imp.fetch_add(1) < 8)
        logfmt("[VIPLE-DUAL-SHARED] imported memory dev#%d size=%llu sType=%d: the second GPU gets plain memory of its own", g.devno, (unsigned long long) ci->allocationSize, vos::kImportMemoryStype);
    }
    if (g.B.alloc_mem && g.dev_b && !b_unused()) {
      uint32_t bits = 0xFFFFFFFFu;
      VkDeviceSize sz = ci->allocationSize;
      const uint64_t ded_img_a = ex.has_ded && ex.ded.image ? K(ex.ded.image) : 0;  // 專屬配置的影像（應用程式的 handle）
      if (ex.has_ded && ex.ded.image) {
        auto it = g.images.find(K(ex.ded.image));
        if (it != g.images.end() && it->second.b && g.B.img_req) {
          VkMemoryRequirements req {};
          g.B.img_req(g.dev_b, it->second.b, &req);
          bits = req.memoryTypeBits;
          if (req.size > sz) sz = req.size;
          ex.ded.image = it->second.b;
        } else {
          // 第二張卡上沒有這張影像的鏡像：不可以把第一張卡的 handle 交給第二張卡的驅動（會當在驅動裡）
          logfmt("AllocMem：專屬影像 %p 在第二張卡沒有鏡像（%s），第二張卡改成一般配置", (void *) ex.ded.image, it == g.images.end() ? "沒登記" : "沒建");
          ex.ded.image = VK_NULL_HANDLE;
          if (!ex.ded.buffer) ex.has_ded = false;
        }
      }
      if (ex.has_ded && ex.ded.buffer) {
        VkBuffer bb = tr_u(g.buffers, ex.ded.buffer, "vkAllocateMemory.ded_buf");
        ex.ded.buffer = bb;
        if (bb && g.B.buf_req) {
          VkMemoryRequirements req {};
          g.B.buf_req(g.dev_b, bb, &req);
          bits &= req.memoryTypeBits;
          if (req.size > sz) sz = req.size;
        }
      }
      uint32_t ty = pick_type(g.mem_b, bits, fl);
      if (ty == UINT32_MAX) ty = pick_type(g.mem_b, bits, fl & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
      if (ty == UINT32_MAX) {
        miss("vkAllocateMemory.type");
        if (g.nvk) nvk_give_up("no matching memory type on the second GPU");
      } else if (ded_img_a && ex.ded.image && !ex.ded.buffer && !ex.has_exp && !ex.import && vs_defer_alloc(ded_img_a, sz, ty)) {
        // render target 的專屬記憶體：B 上等第一次要用才配（viple_layer_vsave.inc）
      } else {
        // §DUAL-REBAR：B 沒有 ReBAR 時，主卡（有 ReBAR）的動態 buffer chunk 會太大或塞滿 B 的小 BAR heap；
        // 先改放系統記憶體，留住小 BAR 空間給後面真的要放進去的塊
        const VkDeviceSize cap_ov = b_bar_cap_override();
        const VkDeviceSize bar_heap = viple_dual_memtype::small_bar_heap_size(g.mem_b, ty);
        const VkDeviceSize eff_bar = (cap_ov > 0 && bar_heap > 0) ? cap_ov : bar_heap;
        const VkDeviceSize bar_used0 = g.b_bar_used.load(std::memory_order_relaxed);
        const char *bar_fb_why = nullptr;
        const auto bar_skip = viple_dual_memtype::classify_small_bar(g.mem_b, ty, sz, bar_used0, cap_ov);
        if (bar_skip != viple_dual_memtype::SmallBarSkip::None) {
          const uint32_t sty = viple_dual_memtype::sysmem_type(g.mem_b, bits, fl);
          if (sty != UINT32_MAX) {
            ty = sty;
            bar_fb_why = bar_skip == viple_dual_memtype::SmallBarSkip::TooBig ? "too-big" : "nearly-full";
          }
        }
        void *pn = nullptr;
        ex.exp.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        ex.ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ex.flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        if (ex.has_ded) {
          ex.ded.pNext = nullptr;
          pn = &ex.ded;
        }
        if (ex.has_exp) {
          ex.exp.pNext = pn;
          pn = &ex.exp;
        }
        // 影像專屬的記憶體：第一張卡剛釋放又重用同一段 GPU 位址、第二張卡的釋放卻還延後著的時候，帶著「同一個位址」去要，
        // 驅動不是回錯誤而是直接當在 vkAllocateMemory 裡（桌球啟動時重建眼睛貼圖那一刻，約一半的機率）。
        // 預設（skip）：影像不要求同一個位址（實測唯一有效；代價是兩張卡的位址配置不再相同，buffer 的位址之後可能對不上，見 GetBda）。
        // VIPLE_MIRROR_IMG_BDA=drain：先把第二張卡延後的釋放做完再要（實測沒有用，仍會當）；=raw：舊行為（重現用）。
        const bool img_only = ex.has_ded && ex.ded.image && !ex.ded.buffer;
        static const int img_bda = [] {
          const char *e = vcfg("VIPLE_MIRROR_IMG_BDA");
          return !e ? 1 : (e[0] == 'd' ? 0 : (e[0] == 'r' ? 2 : 1));
        }();
        if (img_only && moc.opaqueCaptureAddress && img_bda == 0) {
          g.bda_img_skip++;
          s1b_drain_b();
        }
        const bool img_skip = img_only && img_bda == 1;
        if (img_skip) {
          if (moc.opaqueCaptureAddress) g.bda_img_skip++;
          moc.opaqueCaptureAddress = 0;
          if (ex.has_flags) ex.flags.flags &= ~(VkMemoryAllocateFlags) (VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT | VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT);
          if (ex.has_flags && !ex.flags.flags) ex.has_flags = false;
        }
        // B 上 render target 延後配置時，B 的位址配置一定和 A 不同步；這時 B 一律不要求「和 A 同一個位址」
        //（要求的位址在 B 上正被別的配置佔著時，驅動不是回錯誤而是當掉），見 viple_layer_vsave.inc 的 vs_no_replay
        const bool no_rp = vs_no_replay();
        if (no_rp) moc.opaqueCaptureAddress = 0;
        if (ex.has_flags) {
          if (afi && !img_skip && !no_rp) ex.flags.flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
          ex.flags.pNext = pn;
          pn = &ex.flags;
        }
        if (moc.opaqueCaptureAddress) {
          moc.pNext = pn;
          pn = &moc;
        }
        VkMemoryAllocateInfo bi {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        bi.pNext = pn;
        bi.allocationSize = sz;
        bi.memoryTypeIndex = ty;
        if (ex.has_ded || ex.has_exp) {
          static std::atomic<int> n_dbg {0};
          if (n_dbg.fetch_add(1) < 60) {
            std::string ch;
            for (auto *n = (const VkBaseInStructure *) ci->pNext; n; n = n->pNext) ch += std::to_string((int) n->sType) + ",";
            logfmt("AllocMem A：mem=%p size=%llu type=%u chain=%s tid=%d", (void *) *out, (unsigned long long) ci->allocationSize, ci->memoryTypeIndex, ch.c_str(), (int) vos::tid_now());
          }
          if (n_dbg.load() <= 60)
            logfmt("AllocMem B：size=%llu type=%u ded=%d img=%p buf=%p exp=%d handleTypes=0x%x flags=%d/0x%x replay=0x%llx img_skip=%llu", (unsigned long long) sz, ty, ex.has_ded ? 1 : 0, (void *) ex.ded.image, (void *) ex.ded.buffer,
              ex.has_exp ? 1 : 0, ex.has_exp ? (unsigned) ex.exp.handleTypes : 0u, ex.has_flags ? 1 : 0, ex.has_flags ? (unsigned) ex.flags.flags : 0u, (unsigned long long) moc.opaqueCaptureAddress, (unsigned long long) g.bda_img_skip);
        }
        auto try_alloc_b = [&]() -> VkResult {
          if (b_inject_alloc()) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
          if (cap_ov > 0 && viple_dual_memtype::small_bar_type(g.mem_b, bi.memoryTypeIndex)) {
            const uint64_t u = g.b_bar_used.load(std::memory_order_relaxed);
            if (u > cap_ov || sz > cap_ov - u) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
          }
          return g.B.alloc_mem(g.dev_b, &bi, nullptr, &m.b);
        };
        auto try_sysmem_fallback = [&](VkResult &cur_br) {
          if ((cur_br != VK_ERROR_OUT_OF_DEVICE_MEMORY && cur_br != VK_ERROR_OUT_OF_HOST_MEMORY) ||
              !viple_dual_memtype::small_bar_type(g.mem_b, ty)) return;
          const uint32_t sty = viple_dual_memtype::sysmem_type(g.mem_b, bits, fl);
          if (sty == UINT32_MAX) return;
          ty = sty;
          bi.memoryTypeIndex = ty;
          bar_fb_why = "out-of-memory";
          cur_br = try_alloc_b();
        };
        bool spilled = false;
        // 這一塊原本是帶著 A 的位址去要的（嚴格位址模式）。溢出時位址保不住的話，之後 GetBda 一比就停分眼
        const bool want_replay = moc.opaqueCaptureAddress != 0;
        auto try_spill_fallback = [&](VkResult &cur_br) {
          if ((cur_br != VK_ERROR_OUT_OF_DEVICE_MEMORY && cur_br != VK_ERROR_OUT_OF_HOST_MEMORY) || g.nvk || ex.has_exp) return;
          constexpr VkMemoryPropertyFlags kDlHv = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
          const VkMemoryPropertyFlags tf = type_flags(g.mem_b, ty);
          uint32_t spy = UINT32_MAX;
          if (tf == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            spy = viple_dual_memtype::spill_type(g.mem_b, bits);
          } else if ((tf & kDlHv) == kDlHv && !viple_dual_memtype::small_bar_type(g.mem_b, ty)) {
            // 第二張卡有開 ReBAR：DXVK 的動態／上傳 buffer chunk 在它上面是 DEVICE_LOCAL|HOST_VISIBLE、位在最大的 heap
            //（不是小 BAR，try_sysmem_fallback 不管）。顯存滿時改放一樣能映射的系統記憶體型別，映射方式照舊
            spy = viple_dual_memtype::sysmem_type(g.mem_b, bits, fl);
          }
          if (spy == UINT32_MAX) return;
          const uint32_t ty0 = ty;
          ty = spy;
          bi.memoryTypeIndex = ty;
          const VkResult sr = try_alloc_b();
          if (sr == VK_SUCCESS) {
            spilled = true;
            cur_br = sr;
          } else {
            // 系統記憶體也要不到：換回原本的型別，後面的重試與錯誤回報照原本的走。
            // 裝置在這一刻遺失要帶出去，不然最後會被回報成記憶體不足、當成第二張卡還活著（晚幾秒才切斷）
            ty = ty0;
            bi.memoryTypeIndex = ty0;
            if (sr == VK_ERROR_DEVICE_LOST) cur_br = sr;
          }
        };
        VkResult br = try_alloc_b();
        // 小 BAR 配置失敗時先改放系統記憶體再配一次，避免先拿著鎖等 slow_free_flush(2000) 最多兩秒
        try_sysmem_fallback(br);
        if (br == VK_ERROR_OUT_OF_DEVICE_MEMORY || br == VK_ERROR_OUT_OF_HOST_MEMORY) {
          slow_free_flush(2000);
          br = try_alloc_b();
        }
        if (br != VK_SUCCESS && moc.opaqueCaptureAddress) {
          // 第一張卡剛釋放又重用了這段 GPU 位址，第二張卡的釋放卻可能還留在錄製佇列、延後銷毀或背景執行緒裡：全部清空再要一次
          const VkResult br0 = br;
          const uint64_t tr0 = now_ns();
          g.bda_retry++;
          s1b_flush_all_frees();
          br = try_alloc_b();
          // §DUAL-VRAM-RESERVE：顯存滿的話，趁還帶著 A 的位址先改放系統記憶體——位址照 A 的，嚴格位址模式才不會因為
          // 「兩張卡的位址不同」停分眼。拿掉位址之後才溢出的話，溢出等於白做（見下面最後一次 try_spill_fallback 的條件）
          if (br != VK_SUCCESS) try_spill_fallback(br);
          if (br == VK_SUCCESS) {
            if (g.bda_retry <= 8)
              logfmt("AllocMem B capture-replay addr=0x%llx size=%llu init failed (%d), retry succeeded in %.1f ms%s",
                (unsigned long long) moc.opaqueCaptureAddress, (unsigned long long) sz, (int) br0, (now_ns() - tr0) / 1e6, spilled ? " (in system memory)" : "");
          } else {
            g.bda_alloc_fail++;
            if (g.bda_alloc_fail <= 32)
              logfmt("AllocMem B capture-replay addr=0x%llx size=%llu failed (init=%d retry=%d, %.1f ms); fallback without replay bit",
                (unsigned long long) moc.opaqueCaptureAddress, (unsigned long long) sz, (int) br0, (int) br, (now_ns() - tr0) / 1e6);
            bi.pNext = moc.pNext;  // 要不到同樣的位址就隨便給，並拿掉 capture-replay 旗標以免佔住 A 之後要用的位址區間；真的有人拿位址時 GetBda 會發現不同、停用分眼
            if (ex.has_flags) ex.flags.flags &= ~(VkMemoryAllocateFlags) VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
            br = try_alloc_b();
          }
          try_sysmem_fallback(br);
        }
        // §DUAL-VRAM-RESERVE：重試後仍滿，改放系統記憶體（g.nvk 因 nvk_bind_ok 核對不允許換型別，不做）。
        // 原本帶著 A 的位址、而且兩張卡的位址一定要相同（沒有 VIPLE_MIRROR_BDA_DIFF=ignore）的那種不在這裡溢出：
        // 位址已經保不住，溢出成功也會在 GetBda 停分眼，原因還從「第二張卡記憶體不足」變成「位址不同」（後者升版後
        // 自動模式會再試一次、再停一次）。照舊回報記憶體不足
        if (!want_replay || vs_bda_ignore()) try_spill_fallback(br);
        if (br != VK_SUCCESS) {
          m.b = VK_NULL_HANDLE;
          miss("vkAllocateMemory");
          logfmt("GPU B 配置記憶體失敗 %d（%llu 位元組，型別 %u）", (int) br, (unsigned long long) sz, ty);
          // §DUAL-BFAIL：綁在這塊上面的影像在 B 上沒有記憶體，右眼會缺東西、B 一用到就 MMU fault。
          // 這裡拿著鎖、可能錄到一半，只立旗標；下一次送出的開頭停分眼，這段時間錄的不會再送給 B
          b_fault_raise(br == VK_ERROR_DEVICE_LOST ? BFault::Lost : BFault::NoMemory, "vkAllocateMemory", (int) br);
        } else {
          m.size = sz, m.type_b = ty;
          m.local_b = (type_flags(g.mem_b, ty) & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
          if (spilled) b_note_spill(sz);
          if (viple_dual_memtype::small_bar_type(g.mem_b, ty)) {
            m.b_small_bar = true;
            g.b_bar_used.fetch_add(sz, std::memory_order_relaxed);
          }
          if (bar_fb_why) {
            const uint64_t n = g.b_sysmem_n.fetch_add(1, std::memory_order_relaxed) + 1;
            g.b_sysmem_bytes.fetch_add(sz, std::memory_order_relaxed);
            if (n <= 8 || (n % 64) == 0)
              logfmt("[VIPLE-DUAL-BAR] second GPU: %.1f MB block placed in system memory (reason=%s, used %.1f of %.1f MB)",
                (double) sz / 1048576.0, bar_fb_why, (double) g.b_bar_used.load(std::memory_order_relaxed) / 1048576.0, (double) eff_bar / 1048576.0);
          }
        }
      }
    }
    g.mems[K(*out)] = m;
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL FreeMem(VkDevice dev, VkDeviceMemory h, const VkAllocationCallbacks *ac) {
    B8eTrace _t8e(30, "FreeMem");  // §DUAL-WD
    // 釋放一塊 64 MB 的記憶體很慢：驅動 4～11 ms、整塊映射的影子 munmap 2～6 ms、第二張卡再一次。DXVK 每 20 秒左右把閒置的 chunk
    // 還回去，而且是在 dxvk-submit 上叫的——那條執行緒卡住的這十幾毫秒，這一幀的提交就送不出去，遊戲掉一幀
    // （2026-12-05：每次掉一幀都對到一筆 FreeMem；不掛 layer 時沒有影子與整塊映射，沒有這個現象）。
    // 所以這裡只在鎖裡把表清掉，真正的釋放（影子、兩張卡的驅動呼叫）全部交給背景執行緒 viple-free。
    // handle 在驅動真的釋放之前不會被重用，表裡已經沒有它，鎖外這段沒有人找得到。
    // VIPLE_MIRROR_FREE_IN_LOCK=1＝舊行為（全部在呼叫的執行緒上、拿著鎖做；對照用）。
    static const bool in_lock = [] { const char *e = vcfg("VIPLE_MIRROR_FREE_IN_LOCK"); return e && e[0] == '1'; }();
    const bool tm = slow_ms_cfg() > 0;
    const uint64_t t0 = tm ? now_ns() : 0;
    uint64_t t1 = 0, fsz = 0;
    bool async = false;
    {
      std::lock_guard lk(g.mu);
      for (;;) {
        auto pm = g.mems.find(K(h));
        if (pm == g.mems.end() || !pm->second.pin || g.mu.depth != 1) break;
        g.mu.unlock();
        usleep(50);
        g.mu.lock();
      }
      hit("vkFreeMemory");
      if (tm) t1 = now_ns();
      async = !in_lock && !ac && g.mu.depth == 1 && t_dev != &g_none;
      void *sh = nullptr, *last = nullptr;
      bool a_mapped = false;
      size_t shsz = 0;
      VkBuffer al_a = VK_NULL_HANDLE, al_b = VK_NULL_HANDLE;
      PFN_vkDestroyBuffer dba = nullptr, dbb = nullptr;
      auto it = g.mems.find(K(h));
      if (it != g.mems.end()) {
        Mem &m = it->second;
        upload_wait_key(m.last);  // §UPLOAD-PAR：清掉 last／ptr_b 之前等輔助執行緒做完這塊
        fsz = m.size;
        const bool bar = m.b_small_bar;
        const VkDeviceSize bsz = m.size;
        al_a = m.alias_a;
        al_b = m.alias_b;
        dba = g.A.destroy_buffer;
        dbb = g.B.destroy_buffer;
        m.alias_a = m.alias_b = VK_NULL_HANDLE;
        s1b_forget_mem(h);
        if (async) {
          // 影子留給背景執行緒 munmap；第二張卡的映射隨它的 vkFreeMemory 一起解除，不另外叫 unmap
          a_mapped = m.shadow || m.mapped;
          const bool b_mapped = m.ptr_b != nullptr;
          sh = m.shadow;
          last = m.last;
          shsz = (size_t) m.size_a;
          m.shadow = m.last = nullptr;
          m.ptr_b = nullptr;
          g.own.erase(K(h));
          // 第二張卡可能還在用：照原本的順序排進延後佇列（比它早進佇列的 buffer／image 輪到時當場銷毀），輪到時只轉交給背景執行緒
          if (m.b && g.B.free_mem) s1b_defer([fn = g.B.free_mem, un = g.B.unmap_mem, d = g.dev_b, b = m.b, b_mapped, tm, bar, bsz, st = t_dev, al_b, dbb] {
            slow_free_post([fn, un, d, b, b_mapped, tm, bar, bsz, st, al_b, dbb] {
              // §DUAL-BFAIL：這裡拿的是切斷之前的函式。B 卡住之後再叫可能就不回來，而這條執行緒全行程共用，第一張卡的釋放也會跟著排不到
              if (st_b_dead(st)) return;
              // 先解除映射、隔兩幀再釋放：驅動做這兩件事各自會讓別的呼叫等，分開就不會疊成超過一幀
              const uint64_t a0 = tm ? now_ns() : 0;
              if (b_mapped && un) {
                un(d, b);
                slow_free_pause(30000);
                if (st_b_dead(st)) return;
              }
              const uint64_t a1 = tm ? now_ns() : 0;
              if (al_b && dbb) dbb(d, al_b, nullptr);  // §DUAL-READBACK：別名 buffer 先於記憶體釋放
              fn(d, b, nullptr);
              if (bar) b_bar_sub(st, bsz);
              if (tm) logfmt("FREEBG B 解除映射=%.1f（含等 30）釋放=%.1f ms 結束於 %s", (double) (a1 - a0) / 1e6, (double) (now_ns() - a1) / 1e6, wall_hms().c_str());
            });
          });
        } else {
          s1b_free_mem(h, m);
          if (al_a && dba) dba(dev, al_a, nullptr);  // §DUAL-READBACK：A 的別名 buffer 先於記憶體釋放
          if (m.mapped && m.ptr_b && g.B.unmap_mem) g.B.unmap_mem(g.dev_b, m.b);
          if (m.b && g.B.free_mem) {
            const VkDevice db = g.dev_b;
            s1b_defer([b = m.b, bar, bsz, st = t_dev, fn = g.B.free_mem, al_b, dbb, db] {
              if (al_b && dbb) dbb(db, al_b, nullptr);
              fn(db, b, nullptr);
              if (bar) b_bar_sub(st, bsz);
            });
          }  // B 可能還在用
        }
        g.mems.erase(it);
      }
      if (async) {
        slow_free_post([fn = g.A.free_mem, un = g.A.unmap_mem, dev, h, sh, last, shsz, a_mapped, tm, al_a, dba] {
          const uint64_t a0 = tm ? now_ns() : 0;
          slow_munmap(sh, shsz);
          slow_munmap(last, shsz);
          if (al_a && dba) dba(dev, al_a, nullptr);  // §DUAL-READBACK：A 的別名 buffer 先於記憶體釋放
          const uint64_t a1 = tm ? now_ns() : 0;
          if (a_mapped && un) {
            un(dev, h);
            slow_free_pause(30000);
          }
          const uint64_t a2 = tm ? now_ns() : 0;
          if (fn) fn(dev, h, nullptr);
          if (tm) logfmt("FREEBG A %llu KB 影子=%.1f 解除映射=%.1f（含等 30）釋放=%.1f ms 結束於 %s", (unsigned long long) (shsz >> 10), (double) (a1 - a0) / 1e6, (double) (a2 - a1) / 1e6, (double) (now_ns() - a2) / 1e6, wall_hms().c_str());
        });
      } else if (g.A.free_mem) g.A.free_mem(dev, h, ac);
    }
    if (tm) {
      const uint64_t t4 = now_ns();
      if (t4 - t0 > 3000000ull) logfmt("FREE %llu KB 等鎖=%.1f 其餘=%.1f ms async=%d", (unsigned long long) (fsz >> 10), (double) (t1 - t0) / 1e6, (double) (t4 - t1) / 1e6, (int) async);
    }
  }

  VKAPI_ATTR VkResult VKAPI_CALL MapMem(VkDevice dev, VkDeviceMemory h, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags fl, void **pp) {
    TwWait _tw(TwKind::Map, tw_table());  // §THREAD-WAIT
    B8eTrace _t8e(38, "MapMem");  // §DUAL-WD
    std::lock_guard lk(g.mu);
    hit("vkMapMemory");
    VkResult rs = VK_SUCCESS;
    if (s1b_map(dev, h, off, sz, fl, pp, &rs)) return rs;  // OUT=local：整塊映射留著，應用程式拿影子
    VkResult r = g.A.map_mem ? g.A.map_mem(dev, h, off, sz, fl, pp) : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) return r;
    auto it = g.mems.find(K(h));
    if (it != g.mems.end()) {
      it->second.ptr_a = *pp;
      it->second.mapped = true;
      it->second.map_off = off;
      // §REVIEW-1215 SV-R031：VK_WHOLE_SIZE 改用 size_a（應用程式那一塊的大小）算。size 在專屬配置時可能被放大成第二張卡的需求，
      // copy_one_mem 照 map_size 讀 ptr_a／影子就會超出第一張卡的映射；s1b_map 本來就用 size_a
      it->second.map_size = sz == VK_WHOLE_SIZE ? (it->second.size_a > off ? it->second.size_a - off : 0) : sz;
      if (it->second.b && it->second.host && g.B.map_mem) {
        upload_wait_key(it->second.last);  // §UPLOAD-PAR：換映射之前等舊的拷貝做完
        void *pb = nullptr;
        if (g.B.map_mem(g.dev_b, it->second.b, off, sz, fl, &pb) == VK_SUCCESS) it->second.ptr_b = pb;
        else miss("vkMapMemory.B");
      }
    }
    return r;
  }

  VKAPI_ATTR void VKAPI_CALL UnmapMem(VkDevice dev, VkDeviceMemory h) {
    TwWait _tw(TwKind::Map, tw_table());  // §THREAD-WAIT
    std::lock_guard lk(g.mu);
    hit("vkUnmapMemory");
    auto it = g.mems.find(K(h));
    uint64_t t0 = now_ns();
    if (it != g.mems.end() && s1b_unmap(it->second)) {
      add_cpu(now_ns() - t0);
      return;
    }
    if (it != g.mems.end()) {
      copy_one_mem(it->second, "unmap");
      upload_wait_key(it->second.last);  // §UPLOAD-PAR：解除 B 映射之前等拷貝做完
      add_cpu(now_ns() - t0);
      if (it->second.ptr_b && g.B.unmap_mem) g.B.unmap_mem(g.dev_b, it->second.b);
      it->second.ptr_a = it->second.ptr_b = nullptr;
      it->second.mapped = false;
    }
    if (g.A.unmap_mem) g.A.unmap_mem(dev, h);
  }

  VKAPI_ATTR VkResult VKAPI_CALL FlushMem(VkDevice dev, uint32_t n, const VkMappedMemoryRange *rs) {
    TwWait _tw(TwKind::Map, tw_table());  // §THREAD-WAIT
    std::lock_guard lk(g.mu);
    hit("vkFlushMappedMemoryRanges");
    uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < n; i++) {
      auto it = g.mems.find(K(rs[i].memory));
      if (it != g.mems.end()) copy_one_mem(it->second, "flush");
    }
    if (g.out_local) upload_wait_all();  // §UPLOAD-PAR：Flush 回傳前等第二張卡的拷貝做完
    add_cpu(now_ns() - t0);
    return g.A.flush_mem ? g.A.flush_mem(dev, n, rs) : VK_SUCCESS;
  }

  VKAPI_ATTR VkResult VKAPI_CALL BindBuf(VkDevice dev, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off) {
    std::lock_guard lk(g.mu);
    hit("vkBindBufferMemory");
    VkResult r = g.A.bind_buf ? g.A.bind_buf(dev, buf, mem, off) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS) s1b_note_bind(buf, mem, off);
    if (r == VK_SUCCESS && g.B.bind_buf) {
      VkBuffer bb = tr_u(g.buffers, buf, "vkBindBufferMemory.buf");
      auto it = g.mems.find(K(mem));
      const bool fit = !g.nvk || nvk_bind_ok(false, K(buf), it == g.mems.end() ? nullptr : &it->second, off);
      if (fit && bb && it != g.mems.end() && it->second.b) {
        if (g.B.bind_buf(g.dev_b, bb, it->second.b, off) != VK_SUCCESS) {
          miss("vkBindBufferMemory");
          if (g.nvk) nvk_give_up("vkBindBufferMemory failed on the second GPU");
        }
      }
    }
    return r;
  }

  VKAPI_ATTR VkResult VKAPI_CALL BindImg(VkDevice dev, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    B8eTrace _t8e(33, "BindImg");  // §DUAL-WD
    std::lock_guard lk(g.mu);
    hit("vkBindImageMemory");
    VkResult r = g.A.bind_img ? g.A.bind_img(dev, img, mem, off) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && !g.vs_lazy.empty()) vs_note_bind(K(img), K(mem), off);
    if (r == VK_SUCCESS && g.B.bind_img) {
      auto ii = g.images.find(K(img));
      auto it = g.mems.find(K(mem));
      const bool fit = !g.nvk || nvk_bind_ok(true, K(img), it == g.mems.end() ? nullptr : &it->second, off);
      if (fit && ii != g.images.end() && ii->second.b && it != g.mems.end() && it->second.b) {
        if (g.B.bind_img(g.dev_b, ii->second.b, it->second.b, off) != VK_SUCCESS) {
          miss("vkBindImageMemory");
          if (g.nvk) nvk_give_up("vkBindImageMemory failed on the second GPU");
        } else if (it->second.ext) shr_bind_img(K(img), ii->second);  // §DUAL-SHARED
      }
    }
    return r;
  }

  // 逐筆轉成單筆的綁定：B 的鏡像與屬主表都在那裡記。帶 pNext（swapchain、plane 等）的影像綁定照原樣送 A。
  VKAPI_ATTR VkResult VKAPI_CALL BindBuf2(VkDevice dev, uint32_t n, const VkBindBufferMemoryInfo *bi) {
    for (uint32_t i = 0; i < n; i++) {
      VkResult r = BindBuf(dev, bi[i].buffer, bi[i].memory, bi[i].memoryOffset);
      if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
  }
  VKAPI_ATTR VkResult VKAPI_CALL BindImg2(VkDevice dev, uint32_t n, const VkBindImageMemoryInfo *bi) {
    B8eTrace _t8e(34, "BindImg2");  // §DUAL-WD
    for (uint32_t i = 0; i < n; i++) {
      if (bi[i].pNext || !bi[i].memory) {
        std::lock_guard lk(g.mu);
        miss("vkBindImageMemory2.pNext");
        if (g.nvk) nvk_give_up("vkBindImageMemory2 with an extension the second GPU cannot mirror");
        auto fn = g.next_gdpa ? (PFN_vkBindImageMemory2) g.next_gdpa(dev, "vkBindImageMemory2") : nullptr;
        VkResult r = fn ? fn(dev, 1, &bi[i]) : VK_ERROR_INITIALIZATION_FAILED;
        if (r != VK_SUCCESS) return r;
        continue;
      }
      VkResult r = BindImg(dev, bi[i].image, bi[i].memory, bi[i].memoryOffset);
      if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
  }

  VKAPI_ATTR void VKAPI_CALL BufReq(VkDevice dev, VkBuffer buf, VkMemoryRequirements *req) {
    std::lock_guard lk(g.mu);
    hit("vkGetBufferMemoryRequirements");
    if (g.A.buf_req) g.A.buf_req(dev, buf, req);
    if (g.nvk_log && req) nvk_req(false, K(buf), req);
  }

  VKAPI_ATTR void VKAPI_CALL ImgReq(VkDevice dev, VkImage img, VkMemoryRequirements *req) {
    std::lock_guard lk(g.mu);
    hit("vkGetImageMemoryRequirements");
    if (g.A.img_req) g.A.img_req(dev, img, req);
    if (g.nvk_log && req) nvk_req(true, K(img), req);
  }

  Cb *cb_of(VkCommandBuffer cb) {
    auto it = g.cbs.find(K(cb));
    return it == g.cbs.end() ? nullptr : &it->second;
  }
  // 熱路徑：同一條 command buffer 連續呼叫時不查表、不上鎖（節點位址不變；有人刪掉 command buffer 時 cb_gen 會變）
  Cb *cb_hot(VkCommandBuffer cb) {
    thread_local struct {
      void *st;
      VkCommandBuffer cb;
      uint64_t gen;
      Cb *c;
    } last {};
    uint64_t gen = g.cb_gen.load(std::memory_order_acquire);
    if (last.cb == cb && last.st == t_dev && last.gen == gen) return last.c;
    HotLock lk(g.mu);
    Cb *c = cb_of(cb);
    last = {t_dev, cb, gen, c};
    return c;
  }

  // 左眼的繪圖只會送到 A，不必在 B 上再錄一份。右眼與初始化才佔影子槽。
  int pick_shadow(Cb *c) {
    for (int i = 0; i < c->ring_n; i++) {
      if (c->ring_st[i] == 4 && c->ring_fence[i] && g.B.fence_status) {
        if (g.B.fence_status(g.dev_b, c->ring_fence[i]) == VK_SUCCESS) {
          if (!(g.fly.valid && g.fly.fence == c->ring_fence[i])) {
            if (g.B.reset_fences) g.B.reset_fences(g.dev_b, 1, &c->ring_fence[i]);
            c->ring_st[i] = 0;
          }
        }
      }
      if (c->ring_st[i] == 0) return i;
    }
    return -1;
  }

  // 這條主 command buffer 的內容作廢（重錄、重設、釋放）：它執行的次級影子槽各有一份使用計數。
  // 送出過的，計數已經轉給那筆提交、由 s1b_retire_slots 歸還，這裡再扣一次會把第二張卡還在跑的影子拿去重錄。
  // 一定要在 sent_slot 設成 -1 之前呼叫。
  void exec_unref(Cb &c) {
    if (c.sent_slot < 0)
      for (auto &x : c.exec)
        if (auto xi = g.cbs.find(x.first); xi != g.cbs.end() && x.second < xi->second.ring_n && xi->second.ring_ref[x.second] && --xi->second.ring_ref[x.second] == 0) xi->second.ring_st[x.second] = 0;
    c.exec.clear();
  }

  VKAPI_ATTR VkResult VKAPI_CALL BeginCB(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    B8eTrace _t8e(6, "BeginCB");
    std::lock_guard lk(g.mu);
    hit("vkBeginCommandBuffer");
    prof_thread();
    VkResult r = g.A.begin_cb ? g.A.begin_cb(cb, bi) : VK_ERROR_INITIALIZATION_FAILED;
    uint64_t t0 = now_ns();
    Cb *c = cb_of(cb);
    s1b_cb_reset(cb);
    if (c) {
      c->eye = read_eye();
      c->tick = read_tick();
      if (c->eye == 0 && c->tick != 0) {
        if (g.frame_t0 != 0 && c->tick > 1) keep_recent(g.frame_ms, (double) (t0 - g.frame_t0) / 1e6);
        g.frame_t0 = t0;
      }
      note_tick(c->tick);
      if (vrs_ok()) vrs_frame_begin(c);  // §ASYM-VRS-GAZE：同一幀所有繪圖層用同一個中心
      c->has_draw = false;
      c->pv_a = g.pv_on, c->pv_old = false, c->pv_n = 0;  // §DUAL-VERIFY：整條用開始錄時的值
      c->vs_taint = 0;  // §DUAL-TAINT
      c->color = VK_NULL_HANDLE;
      c->qpool = VK_NULL_HANDLE;
      c->b = VK_NULL_HANDLE;
      c->cur = -1;
      exec_unref(*c);
      c->sent_slot = -1;
      c->app = cb;
      c->nbind = 0;
      c->bneed = 0;
      c->side_c = -1;
      c->rp_proxy = false;
      c->rp_stat = nullptr;
      c->q_active = 0;
      for (auto &x : c->xfb_bufs) x = {};
      c->xfb_bad = 0;
      c->xfb_on = c->xfb_b = c->xfb_rp = false;
      c->xfb_skip = 0;
      c->xfb_sets = 255;
      c->xfb_miss = nullptr;
      s2b_cb_drop(c);
      c->aq.clear();
      c->att_pend.clear();
      c->res_pend.clear();
      c->push_stor.clear();
      for (auto &x : c->csets) x = VK_NULL_HANDLE;
      c->clip_dirty = c->rp_eye = false;
      c->cs_gsets_dirty = false;
      c->mp_side = 2;
      c->mp_eye_side = false;
      c->push_imgs.clear();
      c->shr_rd.clear();
      c->lays.clear();
      for (auto &x : c->gsets) x = VK_NULL_HANDLE;
      c->b_recording = false;
      c->nvp = 0;
      c->nsc = 0;
      c->render_w = 0;
      c->render_h = 0;
      c->split_color = VK_NULL_HANDLE;
      c->split_layout = VK_IMAGE_LAYOUT_UNDEFINED;
      c->split_need = false;
      c->n_drawn = 0;
      c->skip_rp = 0;
      c->ei = {};
      c->ei_dirty = 0;
      c->ei_q = -1;
      c->ei_qon = c->ei_con = false;
      c->ei_cut = {};
      c->ei_cuts.clear();  // 沒送出去的格子由 CutSlots 過一陣子收走
      c->ei_fr = 0;
      ep_cb_close(c, false);  // §EP-SKIP：沒結束就重錄的，候選層一律不算乾淨
      if (rptime_cfg()) rptime_reset_cb(c);
      c->begin_flags = bi ? bi->flags : 0;
      c->inside_rp = false;
      c->b_rp = false;
      c->rp_draws = 0;
      c->b_ok = true;
      c->rp_ncol = c->rp_ncol_all = 0;
      c->rp_has_depth = false;
      c->rp_has_stencil = false;
      c->has_pipe = false;
      c->mvs_pf = 0;
      c->draw_inst = 0;
      c->mvs_split = c->mvs_tgt = c->mvs_shape = c->mvs_undec = c->mvs_all_full = false;
      c->mvs_vma = c->mvs_vmb = c->mvs_pk = c->mvs_want = c->mvs_bound = 0;
      c->mvs_pa = c->mvs_pb = VK_NULL_HANDLE;
      if (g.nvk_log) {
        c->nvk_rp = c->nvk_fb = 0;
        c->nvk_rp_sc = c->nvk_sc = 0;
        c->nvk_sec = false;
        c->nvk_one = 0;
        c->nvk_nexec = 0;
        if (g.nvk) {
          c->mp_sc_mask = 0;  // 上一次錄了沒送就重錄：留著會在沒畫 XR swapchain 的送出提早觸發擷取
          c->mp_tag = 0;      // 主 command buffer 由 mp_begin_rp／mp_end_rp 重設，次級沒有這兩個呼叫
          c->mp_draws = 0;
        }
      }
      c->has_sets = false;
      c->nsets = 0;
      c->ndyn = 0;
      c->has_push = false;
      c->has_vb = false;
      c->has_ib = false;
      init_split();
      // 左眼不錄影子，除非是 viewport 分眼（同一張 RT，兩張卡都要錄）。
      // 應用程式這時還拿著同一條 CB，右眼要等左眼 fence 才錄得到。
      c->old_split = g.split_viewport && g.dev_b && !g.split_off;
      if (!g.split_viewport && c->eye == 0) {
        g.skip_b_begin++;
      } else if (r == VK_SUCCESS && g.B.begin_cb && c->ring_n > 0 && !g.split_off && !g.b_failed) {
        bq_start();
        s1b_free_slot(c, cb);  // 第 1b 階段：影子槽都在 B 上跑時等 B 回收
        int slot = pick_shadow(c);
        if (slot < 0) miss("vkBeginCommandBuffer.slot");
        else {
          if (!c->ring_fresh[slot] && g.B.reset_cb) g.B.reset_cb(c->ring[slot], 0);
          VkCommandBufferBeginInfo bb = *bi;
          VkCommandBufferInheritanceInfo inh {};
          if (!c->is_secondary) bb.pInheritanceInfo = nullptr;  // 規格：主 command buffer 忽略這個欄位，可以是無效的指標
          else if (bi->pInheritanceInfo) {  // 次級 command buffer：render pass 與 framebuffer 換成 B 的
            inh = *bi->pInheritanceInfo;
            // 沒標 RENDER_PASS_CONTINUE 時這兩個 handle 也是忽略的，可以是任意值
            if (!(bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) inh.renderPass = VK_NULL_HANDLE, inh.framebuffer = VK_NULL_HANDLE;
            if (inh.renderPass) inh.renderPass = tr_u(g.rps, inh.renderPass, "vkBeginCommandBuffer.rp");
            auto fi = g.fbs.find(K(inh.framebuffer));
            inh.framebuffer = fi == g.fbs.end() ? VK_NULL_HANDLE : fi->second.b;
            bb.pInheritanceInfo = &inh;
          }
          VkResult rb = g.B.begin_cb(c->ring[slot], &bb);
          if (rb == VK_SUCCESS) {
            c->ring_fresh[slot] = 0;
            c->ring_st[slot] = 1;
            c->cur = slot;
            c->b = c->ring[slot];
            c->b_recording = true;
            g.record_b_begin++;
          } else miss("vkBeginCommandBuffer.B");
        }
      }
      if (g.nvk_log && c->is_secondary && bi) nvk_sec_begin(c, bi);  // 要知道第二張卡有沒有在錄，所以排在影子 begin 之後
    }
    add_cpu(now_ns() - t0);
    return r;
  }

  VKAPI_ATTR VkResult VKAPI_CALL EndCB(VkCommandBuffer cb) {
    B8eTrace _t8e(7, "EndCB");
    std::lock_guard lk(g.mu);
    hit("vkEndCommandBuffer");
    uint64_t t0 = now_ns();
    Cb *c = cb_of(cb);
    if (c) append_capture(c, cb);
    if (c) ep_cb_close(c, true);  // §EP-SKIP：這條 command buffer 裡的候選繪圖層結算
    if (c && rptime_cfg()) rptime_end_cb(c);
    if (c && c->b_recording && g.B.end_cb) {
      g.B.end_cb(c->b);
      c->b_recording = false;
      if (c->cur >= 0 && c->cur < c->ring_n && c->ring_st[c->cur] == 1) c->ring_st[c->cur] = 2;
    }
    if (c) {
      c->closed_eye = c->eye;
      c->closed_tick = c->tick;
      c->closed_draw = c->has_draw;
      c->closed_q = c->qpool;
    }
    add_cpu(now_ns() - t0);
    return g.A.end_cb ? g.A.end_cb(cb) : VK_ERROR_INITIALIZATION_FAILED;
  }

  VKAPI_ATTR VkResult VKAPI_CALL ResetCB(VkCommandBuffer cb, VkCommandBufferResetFlags fl) {
    std::lock_guard lk(g.mu);
    hit("vkResetCommandBuffer");
    s1b_cb_reset(cb);
    Cb *c = cb_of(cb);
    if (c) {
      // 停著或正在 GPU B 上跑的影子不能重置。應用程式的那條在 A 上，左眼等完才會重置。
      for (int i = 0; i < c->ring_n; i++) {
        if (c->ring_st[i] == 1 || c->ring_st[i] == 2) {
          if (!c->ring_fresh[i] && g.B.reset_cb && c->ring[i]) g.B.reset_cb(c->ring[i], 0);
          c->ring_st[i] = 0;
          c->ring_fresh[i] = 0;
        }
      }
      c->b = VK_NULL_HANDLE;
      c->cur = -1;
      exec_unref(*c);
      c->sent_slot = -1;
      c->b_recording = false;
      c->has_draw = false;
      c->closed_draw = false;
      if (rptime_cfg()) rptime_reset_cb(c);
    }
    return g.A.reset_cb ? g.A.reset_cb(cb, fl) : VK_SUCCESS;
  }

  void barrier_b(Cb *c, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *pm, uint32_t nb, const VkBufferMemoryBarrier *pb, uint32_t ni, const VkImageMemoryBarrier *pi) {
    if (!c || !c->b_recording || !g.B.cmd_barrier) return;
    std::vector<VkBufferMemoryBarrier> bbs(nb);
    std::vector<VkImageMemoryBarrier> ibs;
    ibs.reserve(ni);
    bool ok = true;
    for (uint32_t i = 0; i < nb; i++) {
      bbs[i] = pb[i];
      bbs[i].buffer = tr_u(g.buffers, pb[i].buffer, "vkCmdPipelineBarrier.buffer");
      if (pb[i].buffer && !bbs[i].buffer) ok = false;
    }
    if (g.nvk && !ok) {  // 缺鏡像的那幾筆不送、其餘照送：整個呼叫不送的話，同一筆裡別的影像在第二張卡會停在舊的 layout
      std::erase_if(bbs, [](const VkBufferMemoryBarrier &b) { return !b.buffer; });
      nb = (uint32_t) bbs.size();
      ok = true;
    }
    for (uint32_t i = 0; i < ni; i++) {
      note_img_layout(pi[i].image, pi[i].newLayout);
      if (vs_bar_skip(pi[i].image)) continue;  // B 上還沒配置的影像：這一筆在 B 上不做
      auto it = g.images.find(K(pi[i].image));
      if (it == g.images.end() || !it->second.b) {
        if (!g.nvk) ok = false;
        miss("vkCmdPipelineBarrier.image");
      } else {
        ibs.push_back(pi[i]);
        ibs.back().image = it->second.b;
      }
    }
    if (ok) g.B.cmd_barrier(c->b, src, dst, dep, nm, pm, nb, bbs.empty() ? nullptr : bbs.data(), (uint32_t) ibs.size(), ibs.empty() ? nullptr : ibs.data());
  }

  VKAPI_ATTR void VKAPI_CALL CmdBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *pm, uint32_t nb, const VkBufferMemoryBarrier *pb, uint32_t ni, const VkImageMemoryBarrier *pi) {
    B8eTrace _t8e(35, "CmdBarrier");  // §DUAL-WD
    std::unique_lock lk(g.mu);
    hit("vkCmdPipelineBarrier");
    uint64_t t0 = now_ns();
    Cb *cbar = cb_of(cb);
    if (pi && g.split_viewport && !g.splitting) {
      for (uint32_t i = 0; i < ni; i++) {
        if (pi[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED || pi[i].oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED) continue;
        if (!image_is_dirty(pi[i].image)) continue;
        if (static std::atomic<uint32_t> n {0}; log_first(n, 4)) logfmt("髒影像 barrier old=%d new=%d", (int) pi[i].oldLayout, (int) pi[i].newLayout);
        split_prepare_read(lk, cbar, cb, pi[i].image);
      }
    }
    if (pi) {
      for (uint32_t i = 0; i < ni; i++) {
        note_img_layout(pi[i].image, pi[i].newLayout);
        if (pi[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ei_barrier(pi[i].image, pi[i].subresourceRange);  // §EYE-INTER
        if (cbar) cbar->lays.push_back({K(pi[i].image), pi[i].newLayout});
        if (cbar && cbar->split_color && pi[i].image == cbar->split_color) cbar->split_layout = pi[i].newLayout;
        else if (cbar && cbar->color && pi[i].image == cbar->color) cbar->split_layout = pi[i].newLayout;
      }
    }
    barrier_b(cbar, src, dst, dep, nm, pm, nb, pb, ni, pi);
    add_cpu(now_ns() - t0);
    if (g.A.cmd_barrier) g.A.cmd_barrier(cb, src, dst, dep, nm, pm, nb, pb, ni, pi);
  }

  VKAPI_ATTR void VKAPI_CALL CmdCopyBuf(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *regions) {
    std::lock_guard lk(g.mu);
    hit("vkCmdCopyBuffer");
    uint64_t t0 = now_ns();
    Cb *c = cb_of(cb);
    VkBuffer bs = VK_NULL_HANDLE, bd = VK_NULL_HANDLE;
    if (c && c->b_recording && g.B.cmd_copy_buf) {
      bs = tr_u(g.buffers, src, "vkCmdCopyBuffer.src");
      bd = tr_u(g.buffers, dst, "vkCmdCopyBuffer.dst");
    }
    const bool do_b = bs && bd;
    const bool do_a = g.A.cmd_copy_buf != nullptr;
    const uint64_t rpk = rptime_cfg() ? rptime_copy_key(c, K(src), K(dst), 1) : 0;
    const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
    if (do_b) {
      if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, 0, 0, 0, n, rps);
      g.B.cmd_copy_buf(c->b, bs, bd, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 1);
    }
    add_cpu(now_ns() - t0);
    s1b_note_copy_buf(cb, src, dst, n, regions);
    if (do_a) {
      if (rptime_cfg()) rptime_copy_begin(c, 0, rpk, 0, 0, 0, n, rps);
      g.A.cmd_copy_buf(cb, src, dst, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 0);
    }
  }

  VKAPI_ATTR void VKAPI_CALL CmdCopyImg(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n, const VkImageCopy *regions) {
    B8eTrace _t8e(25, "CmdCopyImg");  // §DUAL-WD
    std::unique_lock lk(g.mu);
    hit("vkCmdCopyImage");
    uint64_t t0 = now_ns();
    Cb *c = cb_of(cb);
    split_prepare_read(lk, c, cb, src);
    VkImageLayout sl_a = sl;
    prepare_transfer_read(cb, src, &sl_a);
    VkImage bs = VK_NULL_HANDLE, bd = VK_NULL_HANDLE;
    if (c && c->b_recording && g.B.cmd_copy_img && vs_xfer(c, src, dst, dl, "copy")) {
      auto is = g.images.find(K(src));
      auto id = g.images.find(K(dst));
      if (is != g.images.end() && id != g.images.end() && is->second.b && id->second.b) bs = is->second.b, bd = id->second.b;
      else miss("vkCmdCopyImage");
    }
    const bool do_b = bs && bd;
    const bool do_a = g.A.cmd_copy_img != nullptr;
    uint32_t rpw = 0, rph = 0, rpl = 1;
    uint64_t rpk = 0;
    const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
    if (rptime_cfg()) {
      rpk = rptime_copy_key(c, K(src), K(dst), 2);
      if (n && regions) {
        rpw = regions[0].extent.width;
        rph = regions[0].extent.height;
        rpl = regions[0].dstSubresource.layerCount ? regions[0].dstSubresource.layerCount : 1;
      } else if (auto id = g.images.find(K(dst)); id != g.images.end()) {
        rpw = id->second.w;
        rph = id->second.h;
        rpl = id->second.layers;
      }
    }
    if (do_b) {
      if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, n, rps);
      g.B.cmd_copy_img(c->b, bs, sl, bd, dl, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 1);
    }
    if (do_a) {
      if (rptime_cfg()) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, n, rps);
      g.A.cmd_copy_img(cb, src, sl_a, dst, dl, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 0);
    }
    if (auto is = g.images.find(K(src)); is != g.images.end() && is->second.eye_scratch) cs_revoke_scratch_img(K(src), is->second, "copy");
    for (uint32_t i = 0; regions && i < n; i++) img_note_copy_ext(src, dst, regions[i].srcSubresource, regions[i].dstSubresource, regions[i].srcOffset, regions[i].dstOffset, regions[i].extent);
    for (uint32_t i = 0; regions && i < n; i++) mp_note_xfer(c, src, dst, regions[i].srcSubresource, regions[i].dstSubresource, regions[i].srcOffset, regions[i].extent.width, regions[i].extent.height, "copy");
    s1_note_present_src(src, dst);
    add_cpu(now_ns() - t0);
  }

  VKAPI_ATTR void VKAPI_CALL CmdBlit(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n, const VkImageBlit *regions, VkFilter filter) {
    B8eTrace _t8e(27, "CmdBlit");  // §DUAL-WD
    std::unique_lock lk(g.mu);
    hit("vkCmdBlitImage");
    Cb *c = cb_of(cb);
    split_prepare_read(lk, c, cb, src);
    VkImage bs = VK_NULL_HANDLE, bd = VK_NULL_HANDLE;
    if (c && c->b_recording && g.B.cmd_blit && vs_xfer(c, src, dst, dl, "blit")) {
      auto is = g.images.find(K(src));
      auto id = g.images.find(K(dst));
      if (is != g.images.end() && id != g.images.end() && is->second.b && id->second.b) bs = is->second.b, bd = id->second.b;
      else miss("vkCmdBlitImage");
    }
    const bool do_b = bs && bd;
    const bool do_a = g.A.cmd_blit != nullptr;
    uint32_t rpw = 0, rph = 0, rpl = 1;
    uint64_t rpk = 0;
    const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
    if (rptime_cfg()) {
      rpk = rptime_copy_key(c, K(src), K(dst), 5);
      if (n && regions) {
        rpw = (uint32_t) std::abs(regions[0].dstOffsets[1].x - regions[0].dstOffsets[0].x);
        rph = (uint32_t) std::abs(regions[0].dstOffsets[1].y - regions[0].dstOffsets[0].y);
        rpl = regions[0].dstSubresource.layerCount ? regions[0].dstSubresource.layerCount : 1;
      }
    }
    if (do_b) {
      if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, n, rps);
      g.B.cmd_blit(c->b, bs, sl, bd, dl, n, regions, filter);
      if (rptime_cfg()) rptime_copy_end(c, 1);
    }
    if (do_a) {
      if (rptime_cfg()) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, n, rps);
      g.A.cmd_blit(cb, src, sl, dst, dl, n, regions, filter);
      if (rptime_cfg()) rptime_copy_end(c, 0);
    }
    if (auto is = g.images.find(K(src)); is != g.images.end() && is->second.eye_scratch) cs_revoke_scratch_img(K(src), is->second, "blit");
    for (uint32_t i = 0; regions && i < n; i++) img_note_copy(src, dst, regions[i].srcSubresource, regions[i].dstSubresource, regions[i].srcOffsets[0], regions[i].srcOffsets[1], regions[i].dstOffsets[0], regions[i].dstOffsets[1]);
    for (uint32_t i = 0; regions && i < n; i++)
      mp_note_xfer(c, src, dst, regions[i].srcSubresource, regions[i].dstSubresource, regions[i].srcOffsets[0], (uint32_t) std::abs(regions[i].dstOffsets[1].x - regions[i].dstOffsets[0].x), (uint32_t) std::abs(regions[i].dstOffsets[1].y - regions[i].dstOffsets[0].y), "blit");
    s1_note_present_src(src, dst);
  }

  VKAPI_ATTR void VKAPI_CALL CmdB2I(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout dl, uint32_t n, const VkBufferImageCopy *regions) {
    std::lock_guard lk(g.mu);
    hit("vkCmdCopyBufferToImage");
    Cb *c = cb_of(cb);
    VkBuffer bs = VK_NULL_HANDLE;
    VkImage bd = VK_NULL_HANDLE;
    if (c && c->b_recording && g.B.cmd_b2i && vs_xfer(c, VK_NULL_HANDLE, dst, dl, "buffer→image")) {
      bs = tr_u(g.buffers, src, "vkCmdCopyBufferToImage.src");
      auto id = g.images.find(K(dst));
      if (bs && id != g.images.end() && id->second.b) bd = id->second.b;
      else miss("vkCmdCopyBufferToImage");
    }
    const bool do_b = bs && bd;
    const bool do_a = g.A.cmd_b2i != nullptr;
    uint32_t rpw = 0, rph = 0, rpl = 1;
    uint64_t rpk = 0;
    const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
    if (rptime_cfg()) {
      rpk = rptime_copy_key(c, K(src), K(dst), 3);
      if (n && regions) {
        rpw = regions[0].imageExtent.width;
        rph = regions[0].imageExtent.height;
        rpl = regions[0].imageSubresource.layerCount ? regions[0].imageSubresource.layerCount : 1;
      }
    }
    if (do_b) {
      if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, n, rps);
      g.B.cmd_b2i(c->b, bs, bd, dl, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 1);
    }
    for (uint32_t i = 0; regions && i < n; i++) img_note_b2i(dst, regions[i].imageSubresource, regions[i].imageOffset, regions[i].imageExtent);
    if (do_a) {
      if (rptime_cfg()) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, n, rps);
      g.A.cmd_b2i(cb, src, dst, dl, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 0);
    }
  }

  VKAPI_ATTR void VKAPI_CALL CmdI2B(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst, uint32_t n, const VkBufferImageCopy *regions) {
    std::unique_lock lk(g.mu);
    hit("vkCmdCopyImageToBuffer");
    Cb *c = cb_of(cb);
    mvs_dep_img_use(src, "深度陣列被拷貝到 buffer");
    static std::atomic<uint32_t> n_i2b {0};
    if (g.split_viewport && !g.out_local && log_first(n_i2b, 4)) logfmt("拷貝到 buffer layout=%d", (int) sl);
    split_prepare_read(lk, c, cb, src);
    VkImageLayout sl_a = sl;
    prepare_transfer_read(cb, src, &sl_a);
    VkImage bs = VK_NULL_HANDLE;
    VkBuffer bd = VK_NULL_HANDLE;
    if (c && c->b_recording && g.B.cmd_i2b && vs_xfer(c, src, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, "image→buffer")) {
      auto is = g.images.find(K(src));
      bd = tr_u(g.buffers, dst, "vkCmdCopyImageToBuffer.dst");
      if (bd && is != g.images.end() && is->second.b) bs = is->second.b;
      else miss("vkCmdCopyImageToBuffer");
    }
    const bool do_b = bs && bd;
    const bool do_a = g.A.cmd_i2b != nullptr;
    uint32_t rpw = 0, rph = 0, rpl = 1;
    uint64_t rpk = 0;
    const uint8_t rps = (do_a && do_b) ? 2 : (do_b ? 1 : 0);
    if (rptime_cfg()) {
      rpk = rptime_copy_key(c, K(src), K(dst), 4);
      if (n && regions) {
        rpw = regions[0].imageExtent.width;
        rph = regions[0].imageExtent.height;
        rpl = regions[0].imageSubresource.layerCount ? regions[0].imageSubresource.layerCount : 1;
      }
    }
    if (do_b) {
      if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, n, rps);
      g.B.cmd_i2b(c->b, bs, sl, bd, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 1);
    }
    s1b_note_i2b(cb, src, dst, n, regions);
    if (do_a) {
      if (rptime_cfg()) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, n, rps);
      g.A.cmd_i2b(cb, src, sl_a, dst, n, regions);
      if (rptime_cfg()) rptime_copy_end(c, 0);
    }
  }

  VKAPI_ATTR void VKAPI_CALL CmdBeginRP(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents contents) {
    std::lock_guard lk(g.mu);
    hit("vkCmdBeginRenderPass");
    uint64_t t0 = now_ns();
    Cb *c = cb_of(cb);
    ep_legacy_rp(c);  // §EP-SKIP：attachment 追蹤不到，還在追蹤的輸出一律當成被 B 讀（viple_layer_ep.inc）
    bool do_b = false;
    VkRenderPassBeginInfo bb {};
    if (c) {
      c->has_draw = true;
      if (g.out_local) {  // 傳統 render pass 不分眼，兩張卡都畫整張
        c->split_color = VK_NULL_HANDLE;
        c->render_w = c->render_h = 0;
        c->rp_eye = c->rp_proxy = false;
        c->rp_stat = nullptr;
        c->side_c = -1;
        c->mp_side = 2;
        c->mp_eye_side = false;
      }
      auto ft = g.fbs.find(K(bi->framebuffer));
      if (ft != g.fbs.end()) c->color = ft->second.image;
      ei_legacy_rp(c, ft == g.fbs.end() ? nullptr : &ft->second);  // §EYE-INTER
      if (g.nvk_log) nvk_rp_begin(c, bi, contents);
      if (c->b_recording && g.B.cmd_begin_rp) {
        bb = *bi;
        bb.renderPass = tr_u(g.rps, bi->renderPass, "vkCmdBeginRenderPass.rp");
        bb.framebuffer = ft == g.fbs.end() ? VK_NULL_HANDLE : ft->second.b;
        // B8e：render pass 或 framebuffer 沒有鏡像時，這一層 B 的 begin 要跟著跳過。
        // 舊版只 miss()、draw 照樣錄進 B 的影子 CB，B 就在 render pass 外執行 draw，
        // 推入緩衝讀到 0（Xid 31 HUBCLIENT_PD @ 0x0），整張 B 直接 lost。
        if (bb.renderPass && bb.framebuffer) {
          do_b = true;
        } else {
          miss("vkCmdBeginRenderPass");
          c->skip_rp++;
          c->b_rp = false;
        }
      } else if (c && c->b_recording) {
        c->skip_rp++;
        c->b_rp = false;
      }
      if (g.nvk && !do_b) nvk_rp_no_b(c, c->b_recording);
      // 同 CmdBeginRendering 的 xfb_note_rp。draw 在次級裡的，送哪張卡由次級自己決定，執行時再補（nvk_exec_sec）
      if (g.nvk && g.dev_b) nvk_note_old(c, bi->renderArea, do_b && (contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS || c->mp_side != 0 || c->q_active > 0 || !c->aq.empty()));
    }
    const bool do_a = g.A.cmd_begin_rp != nullptr;
    if (rptime_cfg() && c) rptime_rp_begin_legacy(c, bi, do_a, do_b);
    if (do_b) {
      g.B.cmd_begin_rp(c->b, &bb, contents);
      c->b_rp = true;
    }
    add_cpu(now_ns() - t0);
    if (do_a) g.A.cmd_begin_rp(cb, bi, contents);
  }

  VKAPI_ATTR void VKAPI_CALL CmdEndRP(VkCommandBuffer cb) {
    std::lock_guard lk(g.mu);
    hit("vkCmdEndRenderPass");
    Cb *c = cb_of(cb);
    if (c) {
      c->cs_gsets_dirty = false;
      if (c->ei.kind != viple_dual_inter::Ctx::None) c->ei = {};  // §EYE-INTER
    }
    if (c && g.nvk_log) nvk_rp_end(c);
    if (c && c->b_recording && g.B.cmd_end_rp) {
      if (c->b_rp) {
        g.B.cmd_end_rp(c->b);
        c->b_rp = false;
        if (rptime_cfg()) rptime_rp_end(c, 1);
      } else if (c->skip_rp > 0) c->skip_rp--;
    }
    if (g.A.cmd_end_rp) {
      g.A.cmd_end_rp(cb);
      if (rptime_cfg()) rptime_rp_end(c, 0);
    }
  }

  void bind_pipe_lazy(Cb *c, VkPipelineBindPoint bp, VkPipeline pipe);
  bool push_lazy(Cb *c, VkPipelineLayout layout, VkShaderStageFlags st, uint32_t off, uint32_t sz, const void *v, bool v2);
  VKAPI_ATTR void VKAPI_CALL CmdBindPipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pipe) {
    hit("vkCmdBindPipeline");
    Cb *c = cb_hot(cb);
    if (c && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
      c->has_pipe = true;
      c->cur_pipe = pipe;
      c->cur_pipe_bp = bp;
      // §SBS-ISR：認出並排之後要知道 pipeline 是不是 instanced stereo（mvs_pf），統計關著也要查
      if (g_mvs.on > 0 || g_mp.sbs || g_mvs.n_eye_pipe.load(std::memory_order_relaxed)) mvs_bind(c, pipe);
      if (c->ei.kind != viple_dual_inter::Ctx::None) c->ei_dirty = 1;  // §EYE-INTER：換了 shader，讀的 set、會不會寫都要重看
    }
    if (c && bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
      if (rptime_cfg()) rptime_on_bind_compute(c, pipe);
      c->cs_pipe = pipe;
    }
    if (c) bind_pipe_lazy(c, bp, pipe);
    else if (g.A.cmd_bind_pipe) g.A.cmd_bind_pipe(cb, bp, pipe);
  }

  void init_vary() {
    if (g.vary_inited) return;
    g.vary_inited = true;
    const char *e = vcfg("VIPLE_MIRROR_VARY_LOAD");
    if (!e || !e[0]) return;
    unsigned lo = 64, hi = 640;
    if (std::sscanf(e, "%u:%u", &lo, &hi) == 2 && hi > lo) {
      g.vary_lo = lo;
      g.vary_hi = hi;
    }
    g.load_l = g.vary_lo;
    g.load_r = g.vary_hi;
    g.rng = (uint32_t) (now_ns() & 0xffffffffu) | 1u;
    g.vary = true;
    logfmt("壓力負載每秒變動 %u..%u（左右眼不同）", g.vary_lo, g.vary_hi);
  }

  void maybe_vary(int eye) {
    init_vary();
    if (!g.vary) return;
    uint64_t sec = now_ns() / 1000000000ull;
    if (sec == g.vary_sec && g.vary_n > 0) return;
    g.vary_sec = sec;
    auto nxt = [&]() {
      g.rng = g.rng * 1664525u + 1013904223u;
      uint32_t span = g.vary_hi - g.vary_lo + 1;
      return g.vary_lo + (g.rng % span);
    };
    g.load_l = nxt();
    g.load_r = nxt();
    if (g.load_r == g.load_l) g.load_r = g.load_l == g.vary_hi ? g.vary_lo : g.load_l + 1;
    g.vary_n++;
    logfmt("vary sec=%llu eye_now=%d load_l=%u load_r=%u", (unsigned long long) sec, eye, g.load_l, g.load_r);
  }

  VKAPI_ATTR void VKAPI_CALL CmdPush(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags st, uint32_t off, uint32_t sz, const void *values) {
    std::lock_guard lk(g.mu);
    hit("vkCmdPushConstants");
    Cb *c = cb_of(cb);
    uint8_t local[128];
    const void *use = values;
    if (c && (c->eye == 0 || c->eye == 1)) {
      maybe_vary(c->eye);
      if (g.vary && off == 0 && sz >= 24 && sz <= sizeof local && values) {
        std::memcpy(local, values, sz);
        uint32_t load = c->eye == 1 ? g.load_r : g.load_l;
        std::memcpy(local + 20, &load, 4);
        use = local;
      }
    }
    const bool lazy = c && g.out_local && push_lazy(c, layout, st, off, sz, use, false);
    if (!lazy && c && c->b_recording && g.B.cmd_push) {
      VkPipelineLayout bl = tr_u(g.playouts, layout, "vkCmdPushConstants");
      if (bl) g.B.cmd_push(c->b, bl, st, off, sz, use);
    }
    if (c && off + sz <= sizeof c->push_bytes && sz <= 128) {
      c->has_push = true;
      c->push_layout = layout;
      c->push_stages = st;
      c->push_off = off;
      c->push_sz = sz;
      if (use) std::memcpy(c->push_bytes, use, sz);
    }
    if (!lazy && g.A.cmd_push) g.A.cmd_push(cb, layout, st, off, sz, use);
  }

  void note_vps(Cb *c, uint32_t first, uint32_t n, const VkViewport *vp) {
    if (!c || !vp) return;
    c->side_c = -1;
    for (uint32_t i = 0; i < n && first + i < 8; i++) c->vps[first + i] = vp[i];
    uint32_t end = first + n;
    if (end > 8) end = 8;
    if (end > c->nvp) c->nvp = end;
  }

  void note_scs(Cb *c, uint32_t first, uint32_t n, const VkRect2D *sc) {
    if (!c || !sc) return;
    c->side_c = -1;
    for (uint32_t i = 0; i < n && first + i < 8; i++) c->scissors[first + i] = sc[i];
    uint32_t end = first + n;
    if (end > 8) end = 8;
    if (end > c->nsc) c->nsc = end;
  }

  VKAPI_ATTR void VKAPI_CALL CmdVP(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *vp) {
    hit("vkCmdSetViewport");
    Cb *c = cb_hot(cb);
    note_vps(c, first, n, vp);
    if (c && c->b_recording && g.B.cmd_vp) g.B.cmd_vp(c->b, first, n, vp);
    if (g.A.cmd_vp) g.A.cmd_vp(cb, first, n, vp);
  }

  VKAPI_ATTR void VKAPI_CALL CmdScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *sc) {
    hit("vkCmdSetScissor");
    Cb *c = cb_hot(cb);
    note_scs(c, first, n, sc);
    if (c) c->sc_wc = false;
    if (c && c->b_recording && g.B.cmd_scissor) g.B.cmd_scissor(c->b, first, n, sc);
    if (g.A.cmd_scissor) g.A.cmd_scissor(cb, first, n, sc);
  }

  int draw_side(Cb *c) {
    if (!c) return 2;
    init_split();
    if (!g.split_viewport) return 2;
    // 多 pass 立體：看這一層繪圖的目標是哪一眼的貼圖，不看 viewport。
    // 例外（並排）：遊戲把兩眼並排畫在同一張貼圖時沒有「哪一眼的貼圖」，目標是並排尺寸的繪圖層照下面的 viewport 判斷
    if (g_mp.mode == 1 && !(g_mp.sbs && c->rp_eye && c->mp_tag == 0 && c->mp_side == 2)) return c->mp_side;
    if (c->nvp == 0 || c->render_w == 0) return 2;
    float x0 = 1e30f, x1 = -1e30f;
    for (uint32_t i = 0; i < c->nvp && i < 8; i++) {
      float a = c->vps[i].x;
      float b = a + c->vps[i].width;
      if (i < c->nsc) {
        float sa = (float) c->scissors[i].offset.x;
        float sb = sa + (float) c->scissors[i].extent.width;
        if (sa > a) a = sa;
        if (sb < b) b = sb;
      }
      if (a < x0) x0 = a;
      if (b > x1) x1 = b;
    }
    float mid = (float) c->render_w * 0.5f;
    // 像素中心在 +0.5（MSAA 的取樣點最近 +1/16），所以 1/64 以內的差只可能是浮點換算誤差，不會多蓋到一個像素
    if (x1 <= mid + 0.015625f) return 0;
    if (x0 >= mid - 0.015625f) return 1;
    return 2;
  }

  bool s1_draw_flags(Cb *c, bool *to_a, bool *to_b);
  void split_draw_flags(Cb *c, bool *to_a, bool *to_b) {
    if (c) c->draw_inst = 0;  // 間接繪製看不到 instance 數：不當 instanced stereo
    if (g_mvs.on > 0 && g.out_local) mvs_draw(c, 0, 0, 2);  // OUT=local 時只有間接繪製走到這裡
    if (s1_draw_flags(c, to_a, to_b)) return;
    int side = draw_side(c);
    if (c) c->has_draw = true;
    // 全畫面且來源已經貼回 A：只在 A 畫。B 沒有左半，再畫一次再貼回來會蓋掉正確的右半。
    bool a_only = c && g.split_viewport && side == 2 && bound_samples(c, false, true) && !bound_samples(c, true, false);
    if (c && g.split_viewport) {
      if (a_only) {
        g.split_aonly++;
        if (c->split_color) mark_complete_img(c->split_color);
        if (g.split_aonly <= 4) logfmt("全畫面取樣已貼回的 color，這一筆只在 GPU A（render_w=%u）", c->render_w);
      } else {
        if (side == 0) g.split_l++;
        else if (side == 1) g.split_r++;
        else g.split_both++;
        if (side != 0) c->split_need = true;
        if ((side == 0 || side == 1) && c->split_color) {
          mark_dirty_img(c->split_color);
          uint64_t id = K(c->split_color);
          bool seen = false;
          for (int i = 0; i < c->n_drawn; i++)
            if (c->drawn_img[i] == id) seen = true;
          if (!seen && c->n_drawn < 4) c->drawn_img[c->n_drawn++] = id;
        }
        // 不要在這裡把目標標成 a_complete。模式 0 的全畫面是 swapchain 代理，
        // 提前標完成會讓這一幀的 Flush 還沒送出，讀回就停在上一幀。
        // PRESENT 讀到清除色時，改在貼回那一步不要寫進 A（見 composite_right）。
        if (g.split_l + g.split_r + g.split_both <= 8) {
          float x = c->nvp ? c->vps[0].x : -1.f;
          float w = c->nvp ? c->vps[0].width : -1.f;
          int fmt = -1, proxy = 0;
          auto im = g.images.find(K(c->split_color));
          if (im != g.images.end()) {
            fmt = (int) im->second.format;
            proxy = im->second.proxy ? 1 : 0;
          }
          logfmt("分眼 draw side=%d cb=%llx nvp=%u x=%.1f w=%.1f render_w=%u img=%llx fmt=%d proxy=%d", side, (unsigned long long) K(c), c->nvp, x, w, c->render_w,
            (unsigned long long) K(c->split_color), fmt, proxy);
        }
      }
    }
    if (a_only) {
      *to_b = false;
      *to_a = true;
      return;
    }
    *to_b = c && c->b_recording && c->b_ok && c->skip_rp == 0 && (!g.split_viewport || side != 0);
    *to_a = !g.split_viewport || side != 1;
    if (rptime_cfg()) rptime_note_draw(c, *to_a, *to_b, false);
  }

  VKAPI_ATTR void VKAPI_CALL CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (g.out_local) {
      hit("vkCmdDraw");
      Cb *c = cb_hot(cb);
      if (g_mvs.on > 0) mvs_draw(c, ic, fi, 0);
      if (c) c->draw_inst = ic, c->draw_vtx = vc;
      bool a = true, b = false;
      if (g.bq_on && c && c->side_c != 0) {  // 第二張卡可能要畫：descriptor、綁定、draw 一起編
        HotLock lk(g.mu);
        BqHold h(g.bq);
        s1_draw_flags(c, &a, &b);
        if (b) g.B.cmd_draw(c->b, vc, ic, fv, fi);
      } else {
        s1_draw_flags(c, &a, &b);
        if (b) g.B.cmd_draw(c->b, vc, ic, fv, fi);
      }
      if (a) g.A.cmd_draw(cb, vc, ic, fv, fi);
      return;
    }
    std::unique_lock lk(g.mu);
    hit("vkCmdDraw");
    Cb *c = cb_of(cb);
    split_prepare_read(lk, c, cb, VK_NULL_HANDLE);
    bool to_a = true, to_b = false;
    split_draw_flags(c, &to_a, &to_b);
    if (c) c->rp_draws++;
    if (to_b && g.B.cmd_draw) g.B.cmd_draw(c->b, vc, ic, fv, fi);
    if (to_a && g.A.cmd_draw) g.A.cmd_draw(cb, vc, ic, fv, fi);
  }

  VKAPI_ATTR void VKAPI_CALL CmdDrawIdx(VkCommandBuffer cb, uint32_t ic, uint32_t inst, uint32_t fo, int32_t vo, uint32_t fi) {
    if (g.out_local) {
      hit("vkCmdDrawIndexed");
      Cb *c = cb_hot(cb);
      if (g_mvs.on > 0) mvs_draw(c, inst, fi, 1);
      if (c) c->draw_inst = inst, c->draw_vtx = ic;
      bool a = true, b = false;
      if (g.bq_on && c && c->side_c != 0) {  // 第二張卡可能要畫：descriptor、綁定、draw 一起編
        HotLock lk(g.mu);
        BqHold h(g.bq);
        s1_draw_flags(c, &a, &b);
        if (b) g.B.cmd_draw_idx(c->b, ic, inst, fo, vo, fi);
      } else {
        s1_draw_flags(c, &a, &b);
        if (b) g.B.cmd_draw_idx(c->b, ic, inst, fo, vo, fi);
      }
      if (a) g.A.cmd_draw_idx(cb, ic, inst, fo, vo, fi);
      return;
    }
    std::unique_lock lk(g.mu);
    hit("vkCmdDrawIndexed");
    Cb *c = cb_of(cb);
    split_prepare_read(lk, c, cb, VK_NULL_HANDLE);
    bool to_a = true, to_b = false;
    split_draw_flags(c, &to_a, &to_b);
    if (c) c->rp_draws++;
    if (to_b && g.B.cmd_draw_idx) g.B.cmd_draw_idx(c->b, ic, inst, fo, vo, fi);
    if (to_a && g.A.cmd_draw_idx) g.A.cmd_draw_idx(cb, ic, inst, fo, vo, fi);
  }

  VKAPI_ATTR void VKAPI_CALL CmdBindVB(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *bufs, const VkDeviceSize *offs) {
    HotLock lk(g.mu);
    hit("vkCmdBindVertexBuffers");
    Cb *c = cb_of(cb);
    if (c && bufs && first < 8) {
      c->has_vb = true;
      c->vb_first = first;
      uint32_t keep = n;
      if (first + keep > 8) keep = 8 - first;
      c->vb_n = keep;
      for (uint32_t i = 0; i < keep; i++) {
        c->vb_buf[i] = bufs[i];
        c->vb_off[i] = offs ? offs[i] : 0;
      }
    }
    if (c && c->b_recording && g.B.cmd_bind_vb) {
      std::vector<VkBuffer> bb(n);
      bool ok = true;
      for (uint32_t i = 0; i < n; i++) {
        bb[i] = tr_u(g.buffers, bufs[i], "vkCmdBindVertexBuffers");
        if (bufs[i] && !bb[i]) ok = false;
      }
      if (ok) g.B.cmd_bind_vb(c->b, first, n, bb.data(), offs);
    }
    if (g.A.cmd_bind_vb) g.A.cmd_bind_vb(cb, first, n, bufs, offs);
  }

  VKAPI_ATTR void VKAPI_CALL CmdBindIB(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkIndexType ty) {
    HotLock lk(g.mu);
    hit("vkCmdBindIndexBuffer");
    Cb *c = cb_of(cb);
    if (c) {
      c->has_ib = true;
      c->ib_buf = buf;
      c->ib_off = off;
      c->ib_type = ty;
    }
    if (c && c->b_recording && g.B.cmd_bind_ib) {
      VkBuffer bb = tr_u(g.buffers, buf, "vkCmdBindIndexBuffer");
      if (bb) g.B.cmd_bind_ib(c->b, bb, off, ty);
    }
    if (g.A.cmd_bind_ib) g.A.cmd_bind_ib(cb, buf, off, ty);
  }

  VKAPI_ATTR void VKAPI_CALL CmdResetQ(VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t n) {
    std::lock_guard lk(g.mu);
    hit("vkCmdResetQueryPool");
    Cb *c = cb_of(cb);
    if (c) c->qpool = qp;
    if (c && g.out_local) c->qops.push_back({0, K(qp), first, n, -1, 0, 0, 0, 0});
    if (c && c->b_recording && g.B.cmd_reset_q && !g.out_local) {
      auto it = g.qps.find(K(qp));
      if (it != g.qps.end() && it->second.b) g.B.cmd_reset_q(c->b, it->second.b, first, n);
      else miss("vkCmdResetQueryPool");
    }
    if (g.A.cmd_reset_q) g.A.cmd_reset_q(cb, qp, first, n);
  }

  VKAPI_ATTR void VKAPI_CALL CmdTS(VkCommandBuffer cb, VkPipelineStageFlagBits stage, VkQueryPool qp, uint32_t q) {
    std::lock_guard lk(g.mu);
    hit("vkCmdWriteTimestamp");
    Cb *c = cb_of(cb);
    if (c) c->qpool = qp;
    if (c && c->b_recording && g.B.cmd_ts && !g.out_local) {
      auto it = g.qps.find(K(qp));
      if (it != g.qps.end() && it->second.b) g.B.cmd_ts(c->b, stage, it->second.b, q);
      else miss("vkCmdWriteTimestamp");
    }
    if (g.A.cmd_ts) g.A.cmd_ts(cb, stage, qp, q);
  }

  double read_query_ms(bool on_b, VkQueryPool qp) {
    if (!qp) return -1;
    auto fn = on_b ? g.B.get_query : g.A.get_query;
    VkDevice dev = on_b ? g.dev_b : devA();
    if (!fn || !dev) return -1;
    uint64_t ts[2] {};
    VkResult qr = fn(dev, qp, 0, 2, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (qr != VK_SUCCESS || ts[1] < ts[0]) return -1;
    float period = on_b ? g.period_b : g.period_a;
    return (double) (ts[1] - ts[0]) * (double) period / 1e6;
  }

  void close_pair_locked(uint64_t now) {
    if (!g.pair_open || g.pair_t0 == 0 || now < g.pair_t0) {
      g.pair_open = false;
      return;
    }
    keep_recent(g.gpu_frame_ms, (double) (now - g.pair_t0) / 1e6);
    g.pair_open = false;
  }

  // fly 的 fence 已經信號。讀掉這一眼的 timestamp，釋放影子槽，必要時送擷取。
  void note_b_complete_locked(uint64_t now, const char *why = nullptr) {
    if (!g.fly.valid) return;
    double ms = read_query_ms(true, g.fly.q_b);
    if (ms >= 0) {
      keep_recent(g.gpu_eye_ms[1], ms);
      g.b_query_ready = true;
    }
    if (State::CapFrame *cf = cap_find(g.fly.tick); cf && !cf->diag_done_b) cf->diag_done_b = now;
    if (why && std::strcmp(g.timing_b_wait, "none") == 0) g.timing_b_wait = why;
    mark_eye_done(g.fly.tick, 1, (int64_t) g.fly.t_submit_b);
    Cb *c = g.fly.app ? cb_of(g.fly.app) : nullptr;
    if (c && g.fly.slot >= 0 && g.fly.slot < c->ring_n) c->ring_st[g.fly.slot] = 0;
    if (g.fly.fence && g.B.reset_fences) g.B.reset_fences(g.dev_b, 1, &g.fly.fence);
    close_pair_locked(now);
    g.fly = {};
  }

  // 呼叫時持有 g.mu。等到 fly 結束才返回，避免覆蓋 B 上還在被讀的 host 鏡像。
  // §REVIEW-1215 R031：timeout 由呼叫端傳入（vkWaitForFences 要用呼叫端剩餘時間，原本固定 2 秒）
  VkResult wait_fly_unlocked(std::unique_lock<DevMu> &lk, std::vector<double> *samples, uint64_t timeout = 2000000000ull) {
    if (!g.fly.valid || !g.fly.fence || !g.B.wait_fences) {
      if (g.fly.valid) note_b_complete_locked(now_ns(), "wait_fly");
      if (samples) keep_recent(*samples, 0);
      return VK_SUCCESS;
    }
    VkFence f = g.fly.fence;
    VkDevice devb = g.dev_b;
    lk.unlock();
    uint64_t t0 = now_ns();
    VkResult wr = g.B.wait_fences(devb, 1, &f, VK_TRUE, timeout);
    uint64_t spent = now_ns() - t0;
    lk.lock();
    if (samples) keep_recent(*samples, (double) spent / 1e6);
    if (wr != VK_SUCCESS) {
      // 輪詢（timeout=0）的 VK_TIMEOUT 是正常結果，不要洗版；其他錯誤才記
      if (wr != VK_TIMEOUT) logfmt("等 GPU B fence 失敗 %d", (int) wr);
      return wr;
    }
    note_b_complete_locked(now_ns(), "wait_fly");
    return VK_SUCCESS;
  }

  int route_of(const VkSubmitInfo *si, int *eye, uint64_t *tick, VkQueryPool *qp) {
    bool e0 = false, e1 = false, draw = false;
    int last_eye = -2;
    uint64_t last_tick = 0;
    VkQueryPool last_q = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < si->commandBufferCount; i++) {
      Cb *c = cb_of(si->pCommandBuffers[i]);
      if (!c) continue;
      if (c->closed_draw) draw = true;
      if (c->closed_eye == 0) e0 = true;
      if (c->closed_eye == 1) e1 = true;
      last_eye = c->closed_eye;
      last_tick = c->closed_tick;
      if (c->closed_q) last_q = c->closed_q;
    }
    if (eye) *eye = last_eye;
    if (tick) *tick = last_tick;
    if (qp) *qp = last_q;
    if (!draw) return 2;
    if (e0 && !e1) return 0;
    if (e1 && !e0) return 1;
    return 2;
  }

  // 把停著的右眼送上 GPU B。呼叫時持有鎖；送出當下放開鎖。成功後 fly 有效。
  VkResult launch_parked_unlocked(std::unique_lock<DevMu> &lk, uint64_t *t_submit_out, const char *why = nullptr) {
    if (!g.park.valid) return VK_SUCCESS;
    if (!g.park.bcb || !g.queue_b || !g.B.queue_submit) {
      miss("launch_parked");
      g.park = {};
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkFence f = g.park.fence;
    VkCommandBuffer bcb = g.park.bcb;
    VkQueue qb = g.park.queue_b ? g.park.queue_b : g.queue_b;
    State::Held job = g.park;
    g.park = {};
    if (f && g.B.fence_status && g.B.fence_status(g.dev_b, f) == VK_SUCCESS && g.B.reset_fences) g.B.reset_fences(g.dev_b, 1, &f);
    lk.unlock();
    uint64_t tb = now_ns();
    VkSubmitInfo bi {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    bi.commandBufferCount = 1;
    bi.pCommandBuffers = &bcb;
    upload_wait_all();  // §UPLOAD-PAR：B 的提交之前等上傳拷貝做完
    VkResult rb = g.B.queue_submit(qb, 1, &bi, f);
    lk.lock();
    if (rb != VK_SUCCESS) {
      logfmt("GPU B vkQueueSubmit 失敗 %d", (int) rb);
      Cb *c = job.app ? cb_of(job.app) : nullptr;
      if (c && job.slot >= 0 && job.slot < c->ring_n) c->ring_st[job.slot] = 0;
      return rb;
    }
    job.valid = true;
    job.t_submit_b = tb;
    g.fly = job;
    g.submits_b++;
    g.submits_defer++;
    Cb *c = job.app ? cb_of(job.app) : nullptr;
    if (c && job.slot >= 0 && job.slot < c->ring_n) c->ring_st[job.slot] = 4;
    if (State::CapFrame *cf = cap_find(job.tick)) {
      cf->t_sub[1] = (int64_t) tb;
      cf->diag_sub_b = tb;
      if (job.t_park && !cf->diag_park_b) cf->diag_park_b = job.t_park;
    }
    if (why && std::strcmp(g.timing_b_hook, "none") == 0) g.timing_b_hook = why;
    g.pair_open = true;
    g.pair_t0 = tb;
    if (t_submit_out) *t_submit_out = tb;
    static bool logged = false;
    if (!logged) {
      logged = true;
      logfmt("同時提交路徑已啟動：延後右眼 tick=%llu 跟下一次左眼一起送出", (unsigned long long) job.tick);
    }
    return VK_SUCCESS;
  }

  // vkQueueSubmit 轉成 vkQueueSubmit2，走同一條路
  VkResult submit1_to_2(VkQueue queue, uint32_t n, const VkSubmitInfo *si, VkFence fence) {
    hit("vkQueueSubmit");
    std::vector<VkSubmitInfo2> s2(n, {VK_STRUCTURE_TYPE_SUBMIT_INFO_2});
    std::vector<std::vector<VkSemaphoreSubmitInfo>> ws(n), gs(n);
    std::vector<std::vector<VkCommandBufferSubmitInfo>> cs(n);
    for (uint32_t i = 0; i < n; i++) {
      const VkTimelineSemaphoreSubmitInfo *tl = nullptr;
      for (auto *p = (const VkBaseInStructure *) si[i].pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = (const VkTimelineSemaphoreSubmitInfo *) p;
      for (uint32_t k = 0; k < si[i].waitSemaphoreCount; k++) {
        VkSemaphoreSubmitInfo x {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        x.semaphore = si[i].pWaitSemaphores[k];
        x.stageMask = si[i].pWaitDstStageMask ? (VkPipelineStageFlags2) si[i].pWaitDstStageMask[k] : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        if (tl && k < tl->waitSemaphoreValueCount) x.value = tl->pWaitSemaphoreValues[k];
        ws[i].push_back(x);
      }
      for (uint32_t k = 0; k < si[i].signalSemaphoreCount; k++) {
        VkSemaphoreSubmitInfo x {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        x.semaphore = si[i].pSignalSemaphores[k];
        x.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        if (tl && k < tl->signalSemaphoreValueCount) x.value = tl->pSignalSemaphoreValues[k];
        gs[i].push_back(x);
      }
      for (uint32_t k = 0; k < si[i].commandBufferCount; k++) {
        VkCommandBufferSubmitInfo x {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        x.commandBuffer = si[i].pCommandBuffers[k];
        cs[i].push_back(x);
      }
      s2[i].waitSemaphoreInfoCount = (uint32_t) ws[i].size(), s2[i].pWaitSemaphoreInfos = ws[i].data();
      s2[i].signalSemaphoreInfoCount = (uint32_t) gs[i].size(), s2[i].pSignalSemaphoreInfos = gs[i].data();
      s2[i].commandBufferInfoCount = (uint32_t) cs[i].size(), s2[i].pCommandBufferInfos = cs[i].data();
    }
    return QueueSubmit2(queue, n, s2.data(), fence);
  }

  VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo *si, VkFence fence) {
    TwWait _tw(TwKind::Submit, tw_table());  // §THREAD-WAIT（out_local 時轉 Submit2，內層那個不重複算）
    B8eTrace _t8e(24, "QueueSubmit");  // §DUAL-WD
    if (g.out_local) return submit1_to_2(queue, n, si, fence);
    std::unique_lock lk(g.mu);
    hit("vkQueueSubmit");
    if (!n || !si) {
      lk.unlock();
      return g.A.queue_submit ? g.A.queue_submit(queue, n, si, fence) : VK_SUCCESS;
    }
    uint64_t t0 = now_ns();
    int eye = -2;
    uint64_t tick = 0;
    VkQueryPool qp = VK_NULL_HANDLE;
    int route = route_of(&si[0], &eye, &tick, &qp);
    for (uint32_t s = 1; s < n; s++) {
      int e2 = -2;
      uint64_t t2 = 0;
      VkQueryPool q2 = VK_NULL_HANDLE;
      int r2 = route_of(&si[s], &e2, &t2, &q2);
      if (r2 != route) route = 2;
      if (t2) tick = t2;
      if (e2 == 0 || e2 == 1) eye = e2;
      if (q2) qp = q2;
    }
    note_tick(tick);
    bool wait_sem = false;
    uint32_t nsignal = 0;
    uint64_t total_signal = 0;
    VkSemaphore signals[4] {};
    VkCommandBuffer shadow = VK_NULL_HANDLE;
    Cb *shadow_cb = nullptr;
    std::vector<std::pair<Cb *, VkCommandBuffer>> shadows;
    for (uint32_t s = 0; s < n; s++) {
      for (uint32_t i = 0; i < si[s].commandBufferCount; i++) {
        Cb *c = cb_of(si[s].pCommandBuffers[i]);
        if (c && c->b) {
          bool seen = false;
          for (const auto &x : shadows)
            if (x.first == c && x.second == c->b) {
              seen = true;
              break;
            }
          if (!seen) shadows.push_back({c, c->b});
          shadow = c->b;
          shadow_cb = c;
        }
      }
      if (si[s].waitSemaphoreCount) {
        wait_sem = true;
        miss("vkQueueSubmit.semaphore");
      }
      if (si[s].signalSemaphoreCount) {
        miss("vkQueueSubmit.semaphore");
        total_signal += si[s].signalSemaphoreCount;
        for (uint32_t k = 0; k < si[s].signalSemaphoreCount && nsignal < 4; k++) signals[nsignal++] = si[s].pSignalSemaphores[k];
        if (si[s].signalSemaphoreCount > 4) miss("vkQueueSubmit.semaphore.many");
      }
    }
    auto release_shadow_slot = [](Cb *c, VkCommandBuffer b) {
      if (!c || !b) return;
      for (int i = 0; i < c->ring_n; i++)
        if (c->ring[i] == b && (c->ring_st[i] == 1 || c->ring_st[i] == 2)) c->ring_st[i] = 0;
      if (c->b == b) {
        c->b = VK_NULL_HANDLE;
        c->cur = -1;
      }
    };
    // §REVIEW-1215 R031：不修——一次提交含多條影子 CB 時照舊只送最後一條；整批改送 A 會讓 route 2（狀態同步類）的命令完全到不了 GPU B，兩張卡內容分歧
    if (shadows.size() > 1) miss("vkQueueSubmit.shadow.many");
    // §REVIEW-1215 R031：A 的 wait semaphore 不能拿到 B 的 queue 上等；signal semaphore 也不能在 B 做完時由 layer
    // 幫 A 信號（原本只存在 fence，沒 fence 或先等 semaphore 就卡死）。帶 semaphore 的右眼提交整批改送 A，由 A 的提交保持原語意。
    if (route == 1 && total_signal > 0) {
      miss("vkQueueSubmit.semaphore.route_a");
      for (const auto &x : shadows) release_shadow_slot(x.first, x.second);
      if (tick) note_cap_drop(tick);
      shadow = VK_NULL_HANDLE;
      shadow_cb = nullptr;
      route = 0;
    }
    // 只限純右眼（route 1）：A 上有完整的 CB，改送 A 不掉內容。route 2 的影子照舊送 B（不帶 wait），否則 B 收不到狀態同步的命令
    if (wait_sem && route == 1) {
      miss("vkQueueSubmit.semaphore.wait_route_a");
      for (const auto &x : shadows) release_shadow_slot(x.first, x.second);
      if (tick) note_cap_drop(tick);
      shadow = VK_NULL_HANDLE;
      shadow_cb = nullptr;
      route = 0;
    }
    // 有 wait semaphore 時不能延後，否則這一幀的等待語意對不上。
    bool defer = route == 1 && shadow && shadow_cb && !wait_sem;
    if (route == 1 && !shadow) {
      miss("右眼沒有影子 CB，退回送 A");
      logf("右眼沒有影子 command buffer，這批改送 GPU A");
      route = 0;
      defer = false;
    }
    VkQueue qb = g.queue_b;
    auto qit = g.queues.find(K(queue));
    if (qit != g.queues.end()) qb = as_h<VkQueue>(qit->second);
    else if (g.dev_b) qb = b_queue_for_fam(fam_of_queue(queue, g.qfam_a), idx_of_queue(queue));
    if (!g.queue_a) g.queue_a = queue;

    int shadow_slot = -1;
    VkFence shadow_rf = VK_NULL_HANDLE;
    if (shadow && shadow_cb) {
      int sl = shadow_cb->cur;
      if (sl < 0 || sl >= shadow_cb->ring_n || shadow_cb->ring[sl] != shadow) {
        sl = -1;
        for (int i = 0; i < shadow_cb->ring_n; i++)
          if (shadow_cb->ring[i] == shadow) sl = i;
      }
      shadow_slot = sl;
      shadow_rf = sl >= 0 ? shadow_cb->ring_fence[sl] : VK_NULL_HANDLE;
    }
    if (route == 1 && (!qb || !shadow_rf)) {
      // §REVIEW-1215 R031：沒有 B queue 或環 fence 時原本既不送 B 也不送 A（整筆命令消失、應用程式 fence 永不響）；改送 A
      miss("vkQueueSubmit.shadow.no_fence");
      logf("右眼影子沒有可用的 B queue 或 ring fence，這批改送 GPU A");
      for (const auto &x : shadows) release_shadow_slot(x.first, x.second);
      if (tick) note_cap_drop(tick);
      shadow = VK_NULL_HANDLE;
      shadow_cb = nullptr;
      route = 0;
      defer = false;
    }

    auto *fit = fence ? &g.fences[K(fence)] : nullptr;
    add_cpu(now_ns() - t0);

    // §REVIEW-1213 H15：GPU B 等不到（逾時、lost）或送不出去時，原本把 VK_TIMEOUT／錯誤碼直接回給應用程式：
    // VK_TIMEOUT 不是 vkQueueSubmit 可以回的值，而且這一筆沒送給 A、應用程式的 fence 永遠不響（等它的執行緒卡死）。
    // 改成：記一筆、這個裝置停用分眼（之後全部只走 A），這一批改送 A（A 上有完整的應用程式 CB）。
    // 還在 B 上跑的那一批（fly）不碰：它的 fence、影子槽、host 鏡像都留著，之後的等待照舊處理。
    auto b_fail_to_a = [&](const char *where, VkResult why) {
      static int n_log = 0;
      if (n_log++ < 8) logfmt("[VIPLE-DUAL-BFAIL] %s：GPU B 回 %d，這批改送 GPU A、停用分眼", where, (int) why);
      g.split_off = true;
      cap_status_deactivate();  // §VR-CAP-WAIT：停分眼，正在等 layer 擷取 fence 的 xrWaitFrame 立刻放行
      if (route == 1 && shadow_cb && shadow) {
        // 這批的影子 CB 沒送出去：槽放回可重用（只動錄製中／已封存的，3／4 是別批的）
        for (int i = 0; i < shadow_cb->ring_n; i++)
          if (shadow_cb->ring[i] == shadow && (shadow_cb->ring_st[i] == 1 || shadow_cb->ring_st[i] == 2)) shadow_cb->ring_st[i] = 0;
        if (shadow_cb->b == shadow) {
          shadow_cb->b = VK_NULL_HANDLE;
          shadow_cb->cur = -1;
        }
        if (tick) note_cap_drop(tick);
      }
      route = 0;
      defer = false;
    };

    if (route == 1) {
      // 先等上一批右眼結束，再把這批的 host 鏡像寫進 B。CB 要到下一幀左眼才執行，讀到的是這份快照。
      VkResult wr = wait_fly_unlocked(lk, &g.copy_wait_ms);
      if (wr != VK_SUCCESS) b_fail_to_a("右眼等上一批", wr);
    }
    if (route == 1) {
      uint64_t tc = now_ns();
      copy_all_host();
      add_cpu(now_ns() - tc);
      VkQueryPool q_b = VK_NULL_HANDLE;
      if (qp) {
        auto qt = g.qps.find(K(qp));
        if (qt != g.qps.end()) {
          qt->second.route = 1;
          q_b = qt->second.b;
        }
      }
      int slot = shadow_slot;
      VkFence rf = shadow_rf;
      if (defer) {
        if (g.timing_route_seen < 0) g.timing_route_seen = route;
        if (g.park.valid) {
          // 不該發生：上一批右眼還沒被左眼帶走。先送出去，避免覆蓋。
          VkResult lr = launch_parked_unlocked(lk, nullptr, "QueueSubmit_overflow");
          VkResult wr = lr == VK_SUCCESS ? wait_fly_unlocked(lk, &g.copy_wait_ms) : lr;
          if (wr != VK_SUCCESS) {
            b_fail_to_a(lr != VK_SUCCESS ? "送出停著的右眼" : "等停著的右眼", wr);  // §REVIEW-1213 H15
            goto submit_a;
          }
          copy_all_host();
        }
        g.park.valid = true;
        g.park.t_park = now_ns();
        if (State::CapFrame *cf = cap_find(tick)) cf->diag_park_b = g.park.t_park;
        g.park.app = shadow_cb ? ([&]() {
          VkCommandBuffer app = VK_NULL_HANDLE;
          for (uint32_t s = 0; s < n && !app; s++)
            for (uint32_t i = 0; i < si[s].commandBufferCount; i++)
              if (cb_of(si[s].pCommandBuffers[i]) == shadow_cb) app = si[s].pCommandBuffers[i];
          return app;
        })() : VK_NULL_HANDLE;
        g.park.slot = slot;
        g.park.bcb = shadow;
        g.park.queue_b = qb;
        g.park.fence = rf;
        g.park.tick = tick;
        g.park.q_b = q_b;
        if (slot >= 0) shadow_cb->ring_st[slot] = 3;
        shadow_cb->b = VK_NULL_HANDLE;
        shadow_cb->cur = -1;
        if (fit) {
          fit->join = true;
          g.timing_join_seen = true;
          fit->wait_b = false;  // §REVIEW-1215 R031：重設 reused fence 的 B 等待狀態
          fit->b_wait = VK_NULL_HANDLE;
          fit->route = 0;
          fit->eye = eye;
          fit->tick = tick;
          fit->queue = queue;
          fit->nsignal = nsignal;
          for (uint32_t k = 0; k < nsignal; k++) fit->signals[k] = signals[k];
        }
        return VK_SUCCESS;
      }
      // 立刻送 B（有 wait semaphore，或沒有自己的 ring fence）。應用程式的 fence 仍等兩張卡。
      if (g.timing_route_seen < 0) g.timing_route_seen = route;
      if (rf && qb) {
        g.park.valid = true;
        g.park.t_park = now_ns();
        if (State::CapFrame *cf = cap_find(tick)) cf->diag_park_b = g.park.t_park;
        g.park.bcb = shadow;
        g.park.queue_b = qb;
        g.park.fence = rf;
        g.park.tick = tick;
        g.park.q_b = q_b;
        g.park.slot = slot;
        g.park.app = VK_NULL_HANDLE;
        for (uint32_t s = 0; s < n && !g.park.app; s++)
          for (uint32_t i = 0; i < si[s].commandBufferCount; i++)
            if (cb_of(si[s].pCommandBuffers[i]) == shadow_cb) g.park.app = si[s].pCommandBuffers[i];
        if (slot >= 0) shadow_cb->ring_st[slot] = 3;
        VkResult lr = launch_parked_unlocked(lk, nullptr, "QueueSubmit_imm");
        if (lr != VK_SUCCESS) {
          b_fail_to_a("右眼立刻送 B", lr);  // §REVIEW-1213 H15（launch_parked 失敗時已把槽放回 0）
          goto submit_a;
        }
        g.pair_open = false;  // 沒有跟左眼重疊，不把這段算進關鍵路徑
      }
      if (fit) {
        fit->join = true;
        g.timing_join_seen = true;
        fit->wait_b = false;  // §REVIEW-1215 R031：重設 reused fence 的 B 等待狀態
        fit->b_wait = VK_NULL_HANDLE;
        fit->route = 0;
        fit->eye = eye;
        fit->tick = tick;
        fit->queue = queue;
        fit->nsignal = nsignal;
        for (uint32_t k = 0; k < nsignal; k++) fit->signals[k] = signals[k];
      }
      return VK_SUCCESS;
    }

  submit_a:
    if (g.timing_route_seen < 0) g.timing_route_seen = route;
    // 左眼或兩邊：若有停著的右眼，跟這次左眼接連送出。
    uint64_t t_b = 0;
    bool launched = false;
    bool route2_b = false;
    VkFence route2_fence = VK_NULL_HANDLE;
    if (g.park.valid && (route == 0 || route == 2)) {
      if (!g.fly.valid) {
        VkResult lr = launch_parked_unlocked(lk, &t_b, "QueueSubmit_defer");
        // §REVIEW-1213 H15：停著的右眼送不出去（launch_parked 已經把它清掉）不影響這一筆左眼，照常送 A
        if (lr != VK_SUCCESS) b_fail_to_a("左眼帶停著的右眼", lr);
        launched = g.fly.valid;
      }
    }
    if (route == 2) {
      VkResult wr = wait_fly_unlocked(lk, nullptr);
      // §REVIEW-1213 H15：B 還沒做完就不寫鏡像、不送 B 的影子，只送 A
      if (wr != VK_SUCCESS) b_fail_to_a("兩眼等上一批", wr);
    }
    if (route == 2) {
      copy_all_host();
      if (shadow && qb && shadow_cb) {
        int slot = -1;
        for (int i = 0; i < shadow_cb->ring_n; i++)
          if (shadow_cb->ring[i] == shadow) slot = i;
        VkFence rf = slot >= 0 ? shadow_cb->ring_fence[slot] : VK_NULL_HANDLE;
        if (rf) {
          g.park.valid = true;
          g.park.t_park = now_ns();
          if (State::CapFrame *cf = cap_find(tick)) cf->diag_park_b = g.park.t_park;
          g.park.bcb = shadow;
          g.park.queue_b = qb;
          g.park.fence = rf;
          g.park.slot = slot;
          g.park.tick = tick;
          if (qp) {
            auto qt = g.qps.find(K(qp));
            if (qt != g.qps.end()) g.park.q_b = qt->second.b;
          }
          for (uint32_t s = 0; s < n && !g.park.app; s++)
            for (uint32_t i = 0; i < si[s].commandBufferCount; i++)
              if (cb_of(si[s].pCommandBuffers[i]) == shadow_cb) g.park.app = si[s].pCommandBuffers[i];
          if (slot >= 0) shadow_cb->ring_st[slot] = 3;
          VkResult lr = launch_parked_unlocked(lk, nullptr, "QueueSubmit_r2");
          if (lr != VK_SUCCESS) b_fail_to_a("兩眼送 B 的影子", lr);  // §REVIEW-1213 H15：A 照送
          else {
            g.pair_open = false;
            // §REVIEW-1215 R031：B 影子已送上 B，這個應用程式 fence 要等它做完，不能只等 A（否則資源可被提前釋放）
            route2_b = g.fly.valid && g.fly.fence;
            route2_fence = route2_b ? g.fly.fence : VK_NULL_HANDLE;
          }
        }
      }
    }

    if (qp && route == 0) {
      g.q_a = qp;
      auto qt = g.qps.find(K(qp));
      if (qt != g.qps.end()) qt->second.route = 0;
    }
    if (fit) {
      fit->join = false;
      fit->wait_b = route2_b;
      fit->b_wait = route2_fence;
      fit->route = 0;
      fit->eye = eye;
      fit->tick = tick;
      fit->queue = queue;
      fit->nsignal = 0;
      for (auto &s : fit->signals) s = VK_NULL_HANDLE;
    }
    if (tick && eye == 0) {
      if (State::CapFrame *cf = cap_find(tick)) {
        const uint64_t tsa = now_ns();
        cf->t_sub[0] = (int64_t) tsa;
        cf->diag_sub_a = tsa;
      }
    }
    VkQueue qsub = queue;
    lk.unlock();
    uint64_t ta = now_ns();
    VkResult r = g.A.queue_submit ? g.A.queue_submit(qsub, n, si, fence) : VK_ERROR_INITIALIZATION_FAILED;
    lk.lock();
    if (launched && g.fly.valid) {
      g.fly.t_submit_a = ta;
      if (t_b && ta >= t_b) keep_recent(g.gap_us, (double) (ta - t_b) / 1e3);
    }
    add_cpu(now_ns() - ta);
    if (route == 0) g.submits_a++;
    else g.submits_both++;
    return r;
  }

  // §REVIEW-1215 R031：join fence 的 B 工作做完後，送一筆 A 的空提交讓應用程式 fence（以及 semaphore）信號。
  // 送出成功就清掉一次性 join 狀態；之後同一 fence 的等待／查詢就是一般 A fence，不會對已信號 fence 重複提交。
  VkResult join_submit_unlocked(std::unique_lock<DevMu> &lk, VkFence fence, VkQueue queue, uint32_t nsignal, const VkSemaphore *signals) {
    (void) lk;
    if (!fence || !queue || !g.A.queue_submit || !g.A.wait_fences) return VK_ERROR_INITIALIZATION_FAILED;
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 0;
    si.signalSemaphoreCount = nsignal;
    si.pSignalSemaphores = nsignal ? signals : nullptr;
    VkResult rs = g.A.queue_submit(queue, 1, &si, fence);
    if (rs != VK_SUCCESS) {
      logfmt("接合 fence 的空提交失敗 %d", (int) rs);
      return rs;
    }
    auto it = g.fences.find(K(fence));
    if (it != g.fences.end()) {
      it->second.join = false;
      it->second.nsignal = 0;
      for (auto &s : it->second.signals) s = VK_NULL_HANDLE;
    }
    return VK_SUCCESS;
  }

  VKAPI_ATTR VkResult VKAPI_CALL WaitFences(VkDevice dev, uint32_t n, const VkFence *fs, VkBool32 all, uint64_t timeout) {
    TwWait _tw(TwKind::Fence, tw_table());  // §THREAD-WAIT
    B8eTrace _t8e(10, "WaitFences");
    hit("vkWaitForFences");
    const uint64_t t0 = now_ns();
    const bool infinite = timeout == UINT64_MAX;
    const uint64_t deadline = infinite ? UINT64_MAX : (timeout > UINT64_MAX - t0 ? UINT64_MAX : t0 + timeout);
    auto remaining = [&]() -> uint64_t {
      if (infinite) return UINT64_MAX;
      const uint64_t now = now_ns();
      return now >= deadline ? 0ull : deadline - now;
    };
    struct Join {
      VkFence fence = VK_NULL_HANDLE;
      VkQueue queue = VK_NULL_HANDLE;
      uint32_t nsignal = 0;
      VkSemaphore signals[4] {};
      int eye = -2;
      uint64_t tick = 0;
    };
    std::vector<VkFence> a_fs;
    std::vector<Join> joins;
    std::vector<Fen> meta;
    {
      std::unique_lock lk(g.mu);
      for (uint32_t i = 0; i < n; i++) {
        auto it = g.fences.find(K(fs[i]));
        Fen f;
        if (it != g.fences.end()) f = it->second;
        meta.push_back(f);
        if (f.join) {
          Join j;
          j.fence = fs[i];
          j.queue = f.queue ? f.queue : g.queue_a;
          j.nsignal = f.nsignal;
          for (uint32_t k = 0; k < f.nsignal && k < 4; k++) j.signals[k] = f.signals[k];
          j.eye = f.eye;
          j.tick = f.tick;
          joins.push_back(j);
        } else {
          a_fs.push_back(fs[i]);
        }
      }
    }
    if (!g.out_local) {
      // §REVIEW-1215 R031：legacy 鏡像路徑依 Vulkan 語意處理 waitAll、timeout、join fence 與 B 影子等待
      if (!all) {
        for (;;) {
          bool any_done = false;
          {
            std::unique_lock lk(g.mu);
            for (uint32_t i = 0; i < n && !any_done; i++) {
              Fen &f = meta[i];
              if (f.join) {
                if (g.park.valid && (!f.tick || g.park.tick == f.tick)) {
                  VkResult lr = launch_parked_unlocked(lk, nullptr, "WaitFences");
                  g.pair_open = false;
                  if (lr != VK_SUCCESS) logfmt("輪詢接合：送出停著的右眼失敗 %d，仍送空提交", (int) lr);
                }
                bool b_ok = true;
                if (f.join && g.fly.valid) {
                  if (g.fly.fence && g.B.fence_status) {
                    VkResult st = g.B.fence_status(g.dev_b, g.fly.fence);
                    if (st == VK_SUCCESS) note_b_complete_locked(now_ns(), "wait_fences_poll");
                    else if (st == VK_NOT_READY) b_ok = false;
                    else logfmt("輪詢接合：等 GPU B 失敗 %d，仍送空提交", (int) st);
                  } else if (g.fly.fence && g.B.wait_fences) {
                    VkFence bf = g.fly.fence;
                    VkResult st = g.B.wait_fences(g.dev_b, 1, &bf, VK_TRUE, 0);
                    if (st == VK_SUCCESS) note_b_complete_locked(now_ns(), "wait_fences_poll");
                    else if (st == VK_TIMEOUT) b_ok = false;
                    else logfmt("輪詢接合：等 GPU B 失敗 %d，仍送空提交", (int) st);
                  }
                }
                // meta 是進函式時抄的；別的執行緒可能已經替這個 fence 送過空提交，先看現在的狀態，不可再送一次
                if (auto itj = g.fences.find(K(fs[i])); itj == g.fences.end() || !itj->second.join) f.join = false;
                if (f.join && b_ok) {
                  auto it = g.fences.find(K(fs[i]));
                  Fen cur = it != g.fences.end() ? it->second : Fen {};
                  VkQueue jq = cur.queue ? cur.queue : (g.queue_a ? g.queue_a : meta[i].queue);
                  VkResult rs = join_submit_unlocked(lk, fs[i], jq, cur.nsignal, cur.signals);
                  if (rs != VK_SUCCESS) return rs;
                  meta[i].join = false;
                }
                if (meta[i].join) continue;
              }
              if (!g.A.fence_status) return VK_ERROR_INITIALIZATION_FAILED;
              VkResult st = g.A.fence_status(dev, fs[i]);
              if (st == VK_NOT_READY) continue;
              if (st != VK_SUCCESS) return st;
              bool b_pending = false;
              if (meta[i].wait_b && meta[i].b_wait && g.fly.valid && g.fly.fence == meta[i].b_wait) {
                if (g.B.fence_status) {
                  VkResult bs = g.B.fence_status(g.dev_b, meta[i].b_wait);
                  if (bs == VK_SUCCESS) note_b_complete_locked(now_ns(), "wait_fences_poll");
                  else if (bs == VK_NOT_READY) b_pending = true;
                  else logfmt("輪詢 B 影子 fence 失敗 %d，視為完成", (int) bs);
                } else if (g.B.wait_fences) {
                  VkFence bf = meta[i].b_wait;
                  VkResult bs = g.B.wait_fences(g.dev_b, 1, &bf, VK_TRUE, 0);
                  if (bs == VK_SUCCESS) note_b_complete_locked(now_ns(), "wait_fences_poll");
                  else if (bs == VK_TIMEOUT) b_pending = true;
                  else logfmt("輪詢 B 影子 fence 失敗 %d，視為完成", (int) bs);
                }
              }
              if (b_pending) continue;
              if (meta[i].eye == 0 && meta[i].tick) {
                mark_eye_done(meta[i].tick, 0, 0);
                double ms = read_query_ms(false, g.q_a);
                if (ms >= 0) keep_recent(g.gpu_eye_ms[0], ms);
              }
              any_done = true;
            }
          }
          if (any_done) return VK_SUCCESS;
          uint64_t rem = remaining();
          if (rem == 0) return VK_TIMEOUT;
          uint64_t slice = rem < 1000000ull ? rem : 1000000ull;
          timespec ts {(time_t) (slice / 1000000000ull), (long) (slice % 1000000000ull)};
          nanosleep(&ts, nullptr);
        }
      }
      VkResult r = VK_SUCCESS;
      if (!a_fs.empty()) {
        if (!g.A.wait_fences) return VK_ERROR_INITIALIZATION_FAILED;
        r = g.A.wait_fences(dev, (uint32_t) a_fs.size(), a_fs.data(), VK_TRUE, remaining());
        if (r != VK_SUCCESS) return r;
      }
      {
        std::unique_lock lk(g.mu);
        uint64_t now = now_ns();
        for (auto &f : meta) {
          if (f.join) continue;
          if (f.eye == 0 && f.tick) {
            mark_eye_done(f.tick, 0, 0);
            double ms = read_query_ms(false, g.q_a);
            if (ms >= 0) keep_recent(g.gpu_eye_ms[0], ms);
          }
        }
        if (g.fly.valid && g.fly.t_submit_a) {
          g.overlap_n++;
          VkResult st = (g.fly.fence && g.B.fence_status) ? g.B.fence_status(g.dev_b, g.fly.fence) : VK_SUCCESS;
          if (st == VK_SUCCESS) {
            g.b_done_early_n++;
            note_b_complete_locked(now, "wait_fences_overlap");
          } else {
            g.b_running_n++;
          }
        }
      }
      // route == 2 的 B 影子：A fence 完成還要等 B 這批做完（§REVIEW-1215 R031）
      for (uint32_t i = 0; i < n; i++) {
        if (meta[i].join || !meta[i].wait_b || !meta[i].b_wait) continue;
        std::unique_lock lk(g.mu);
        if (!(g.fly.valid && g.fly.fence == meta[i].b_wait)) continue;
        VkResult wr = wait_fly_unlocked(lk, nullptr, remaining());
        if (wr == VK_TIMEOUT) return wr;
        if (wr != VK_SUCCESS) logfmt("接合：等 B 影子 fence 失敗 %d，仍讓 fence 信號", (int) wr);
      }
      for (auto &j : joins) {
        {
          std::unique_lock lk(g.mu);
          auto it = g.fences.find(K(j.fence));
          if (it != g.fences.end() && it->second.join) {
            if (g.park.valid && (!j.tick || g.park.tick == j.tick)) {
              VkResult lr = launch_parked_unlocked(lk, nullptr, "WaitFences");
              g.pair_open = false;
              if (lr != VK_SUCCESS) logfmt("接合：送出停著的右眼失敗 %d，仍送 A 的空提交", (int) lr);
            }
            // §REVIEW-1213 H15 既有決策：B 等待失敗（非逾時）仍送 A 空提交避免死結；但 timeout 要原樣回 VK_TIMEOUT
            VkResult w = wait_fly_unlocked(lk, &g.join_ms, remaining());
            if (w == VK_TIMEOUT) return VK_TIMEOUT;
            if (w != VK_SUCCESS) logfmt("接合：等 GPU B 失敗 %d，仍送 A 的空提交讓 semaphore 不會永遠不響", (int) w);
            auto it2 = g.fences.find(K(j.fence));
            if (it2 != g.fences.end() && it2->second.join) {
              VkQueue jq = it2->second.queue ? it2->second.queue : (g.queue_a ? g.queue_a : j.queue);
              uint32_t nsig = it2->second.nsignal;
              VkSemaphore sig[4] {};
              for (uint32_t k = 0; k < nsig && k < 4; k++) sig[k] = it2->second.signals[k];
              VkResult rs = join_submit_unlocked(lk, j.fence, jq, nsig, nsig ? sig : nullptr);
              if (rs != VK_SUCCESS) return rs;
            }
          }
        }
        if (!g.A.wait_fences) return VK_ERROR_INITIALIZATION_FAILED;
        VkResult rs = g.A.wait_fences(dev, 1, &j.fence, VK_TRUE, remaining());
        if (rs != VK_SUCCESS) return rs;
      }
      return VK_SUCCESS;
    }
    VkResult r = VK_SUCCESS;
    if (!a_fs.empty()) {
      if (!g.A.wait_fences) return VK_ERROR_INITIALIZATION_FAILED;
      r = g.A.wait_fences(dev, (uint32_t) a_fs.size(), a_fs.data(), all, timeout);
    }
    if (r != VK_SUCCESS) return r;
    {
      std::unique_lock lk(g.mu);
      s1b_after_fences(n, fs, all || n == 1);  // 第 1b 階段：應用程式確認 A 做到哪裡（讀回、B 的上傳順序）
    }
    {
      std::unique_lock lk(g.mu);
      uint64_t now = now_ns();
      for (auto &f : meta) {
        if (f.join) continue;
        if (f.eye == 0 && f.tick) {
          mark_eye_done(f.tick, 0, 0);
          double ms = read_query_ms(false, g.q_a);
          if (ms >= 0) keep_recent(g.gpu_eye_ms[0], ms);
        }
      }
      if (g.fly.valid && g.fly.t_submit_a) {
        g.overlap_n++;
        VkResult st = (g.fly.fence && g.B.fence_status) ? g.B.fence_status(g.dev_b, g.fly.fence) : VK_SUCCESS;
        if (st == VK_SUCCESS) {
          g.b_done_early_n++;
          note_b_complete_locked(now, "wait_fences_overlap");
        } else {
          g.b_running_n++;
        }
      }
    }
    if (joins.empty()) return VK_SUCCESS;
    for (auto &j : joins) {
      std::unique_lock lk(g.mu);
      auto it = g.fences.find(K(j.fence));
      if (it == g.fences.end() || !it->second.join) continue;
      VkQueue jq = it->second.queue ? it->second.queue : (g.queue_a ? g.queue_a : j.queue);
      uint32_t nsig = it->second.nsignal;
      VkSemaphore sig[4] {};
      for (uint32_t k = 0; k < nsig && k < 4; k++) sig[k] = it->second.signals[k];
      VkResult rs = join_submit_unlocked(lk, j.fence, jq, nsig, nsig ? sig : nullptr);
      if (rs != VK_SUCCESS) return rs;
    }
    return VK_SUCCESS;
  }

  VKAPI_ATTR VkResult VKAPI_CALL FenceStatus(VkDevice dev, VkFence f) {
    // 一般的 fence 輪詢照舊只拿外層（不跟錄製執行緒搶內層）；解構時 unlock() 會把兩層都放掉
    g.mu.lock_outer();
    std::unique_lock<DevMu> lk(g.mu, std::adopt_lock);
    hit("vkGetFenceStatus");
    auto it = g.fences.find(K(f));
    if (it != g.fences.end() && it->second.route == 1 && it->second.b && g.B.fence_status) return g.B.fence_status(g.dev_b, it->second.b);
    // §REVIEW-1215 R031：下面兩段（舊鏡像路徑才有的 join／wait_b）會動到送出狀態，外層不放、補拿內層
    if (it != g.fences.end() && (it->second.join || it->second.wait_b)) g.mu.take_inner();
    if (it != g.fences.end() && it->second.join) {
      // §REVIEW-1215 R031：join fence 在 A 上還沒有提交；輪詢要推進停著／在 B 上的右眼，完成後送 A 空提交
      const uint64_t tick = it->second.tick;
      if (g.park.valid && (!tick || g.park.tick == tick)) {
        VkResult lr = launch_parked_unlocked(lk, nullptr, "FenceStatus");
        g.pair_open = false;
        if (lr != VK_SUCCESS) logfmt("輪詢接合：送出停著的右眼失敗 %d，仍送空提交", (int) lr);
      }
      bool b_pending = false;
      if (g.fly.valid) {
        if (g.fly.fence && g.B.fence_status) {
          VkResult st = g.B.fence_status(g.dev_b, g.fly.fence);
          if (st == VK_SUCCESS) note_b_complete_locked(now_ns(), "fence_status");
          else if (st == VK_NOT_READY) b_pending = true;
          else logfmt("輪詢接合：等 GPU B 失敗 %d，仍送空提交", (int) st);
        } else if (g.fly.fence && g.B.wait_fences) {
          VkFence bf = g.fly.fence;
          VkResult st = g.B.wait_fences(g.dev_b, 1, &bf, VK_TRUE, 0);
          if (st == VK_SUCCESS) note_b_complete_locked(now_ns(), "fence_status");
          else if (st == VK_TIMEOUT) b_pending = true;
          else logfmt("輪詢接合：等 GPU B 失敗 %d，仍送空提交", (int) st);
        }
      }
      if (b_pending) return VK_NOT_READY;
      auto it2 = g.fences.find(K(f));
      if (it2 != g.fences.end() && it2->second.join) {
        VkQueue jq = it2->second.queue ? it2->second.queue : g.queue_a;
        uint32_t nsig = it2->second.nsignal;
        VkSemaphore sig[4] {};
        for (uint32_t k = 0; k < nsig && k < 4; k++) sig[k] = it2->second.signals[k];
        VkResult rs = join_submit_unlocked(lk, f, jq, nsig, nsig ? sig : nullptr);
        if (rs != VK_SUCCESS) return rs;
      }
    }
    VkResult fr = g.A.fence_status ? g.A.fence_status(dev, f) : VK_ERROR_INITIALIZATION_FAILED;
    if (fr == VK_SUCCESS) {
      auto it2 = g.fences.find(K(f));
      if (it2 != g.fences.end() && it2->second.wait_b && it2->second.b_wait) {
        VkFence bf = it2->second.b_wait;
        if (g.fly.valid && g.fly.fence == bf) {
          // §REVIEW-1215 R031：route == 2 的 fence 要等 B 影子做完才算完成
          VkResult bs = VK_SUCCESS;
          if (g.B.fence_status) bs = g.B.fence_status(g.dev_b, bf);
          else if (g.B.wait_fences) {
            bs = g.B.wait_fences(g.dev_b, 1, &bf, VK_TRUE, 0);
            if (bs == VK_TIMEOUT) bs = VK_NOT_READY;
          }
          if (bs == VK_SUCCESS) note_b_complete_locked(now_ns(), "fence_status");
          else if (bs == VK_NOT_READY) return VK_NOT_READY;
          else logfmt("輪詢 B 影子 fence 失敗 %d，視為完成", (int) bs);
        }
      }
    }
    if (fr == VK_SUCCESS && g.out_local) s1b_after_fences(1, &f, true);
    return fr;
  }

  VKAPI_ATTR VkResult VKAPI_CALL GetQuery(VkDevice dev, VkQueryPool qp, uint32_t first, uint32_t count, VkDeviceSize sz, void *data, VkDeviceSize stride, VkQueryResultFlags fl) {
    TwQuery _twq(tw_table(), (fl & VK_QUERY_RESULT_WAIT_BIT) != 0);  // §THREAD-WAIT：帶 WAIT 才算時間；不帶 WAIT 只記次數與 NOT_READY（在裡面等 B 時由 s2b_get_query promote）
    std::unique_lock lk(g.mu);
    hit("vkGetQueryPoolResults");
    auto it = g.qps.find(K(qp));
    if (it != g.qps.end() && it->second.route == 1 && it->second.b && g.B.get_query) {
      g.query_from_b++;
      // 第一幀右眼還沒在 B 上跑完。帶 WAIT 會一直等一個還沒開始的 query。
      if (!g.b_query_ready) return _twq.finish(VK_NOT_READY, true);
      VkResult r = g.B.get_query(g.dev_b, it->second.b, first, count, sz, data, stride, fl);
      if (r == VK_SUCCESS && (fl & VK_QUERY_RESULT_64_BIT) && g.period_a > 0.f && g.period_b > 0.f) {
        double scale = (double) g.period_b / (double) g.period_a;
        if (scale > 1.001 || scale < 0.999) {
          for (uint32_t i = 0; i < count; i++) {
            auto *p = (uint64_t *) ((char *) data + (size_t) stride * i);
            *p = (uint64_t) ((double) (*p) * scale);
          }
        }
      }
      return _twq.finish(r, r == VK_NOT_READY);
    }
    if (g.out_local && it != g.qps.end() && !it->second.slots.empty()) {
      VkResult r = s2b_get_query(lk, dev, qp, first, count, sz, data, stride, fl, &_twq);
      return _twq.finish(r, r == VK_NOT_READY);
    }
    lk.unlock();  // 帶 WAIT 的查詢會睡到 GPU 做完，不可以拿著鎖
    VkResult r = g.A.get_query ? g.A.get_query(dev, qp, first, count, sz, data, stride, fl) : VK_ERROR_INITIALIZATION_FAILED;
    return _twq.finish(r, r == VK_NOT_READY);
  }

  VKAPI_ATTR VkResult VKAPI_CALL DevWait(VkDevice dev) {
    TwWait _tw(TwKind::Idle, tw_table());  // §THREAD-WAIT
    B8eTrace _t8e(12, "DevWait");
    hit("vkDeviceWaitIdle");
    {
      std::unique_lock lk(g.mu);
      if (g.fly.valid) wait_fly_unlocked(lk, nullptr);
      if (g.park.valid) {
        launch_parked_unlocked(lk, nullptr, "DevWait");
        g.pair_open = false;
        if (g.fly.valid) wait_fly_unlocked(lk, nullptr);
      }
    }
    VkResult r = g.A.device_wait ? g.A.device_wait(dev) : VK_SUCCESS;
    if (g.B.device_wait && g.dev_b && !g.out_local) g.B.device_wait(g.dev_b);  // OUT=local：下面的 s1b_drain_all 逐筆等 B
    if (g.out_local) {
      std::unique_lock lk2(g.mu);
      s1b_drain_all(&lk2);
    }
    std::lock_guard lk(g.mu);
    if (!g.dumped && (g.submits_a || g.submits_b || g.submits_both)) {
      dump_stats();
      // 多 pass／一次畫兩眼（每張卡自己擷取、連線可重連）：遊戲中途也會叫 vkDeviceWaitIdle，不是收場——
      // The Thrill of the Fight 進場景時叫了一次，擷取連線在這裡被關掉（cap_ready 還是 true），之後每一幀都佔不到槽、
      // 遊戲每幀多等 30 ms（72 → 31 fps）、server 回到保留畫面。連線留到 vkDestroyDevice 才關。
      // §REVIEW-1215 R031：不修——eye 模式照舊在這裡關擷取連線；接收端靠這次關連線知道收場，改成留到 vkDestroyDevice 的影響要實機才驗得了
      if (g_mp.mode != 1) {
        if (g.cap_sock2 >= 0) {
          vos::conn_close(g.cap_sock2);
          g.cap_sock2 = -1;
        }
        if (!g.cap_closed && g.cap_sock >= 0) {
          vos::conn_close(g.cap_sock);
          g.cap_sock = -1;
          g.cap_closed = true;
        }
      }
    }
    return r;
  }

  VKAPI_ATTR VkResult VKAPI_CALL QueueWait(VkQueue queue) {
    TwWait _tw(TwKind::Idle, tw_table());  // §THREAD-WAIT
    B8eTrace _t8e(11, "QueueWait");
    hit("vkQueueWaitIdle");
    if (g.out_local) {
      // 不拿鎖等：這條 queue 可能在等另一條執行緒還沒送出的 semaphore
      uint64_t upto;
      {
        std::lock_guard lk(g.mu);
        upto = s1b_queue_last(queue);
      }
      VkResult r = g.A.queue_wait ? g.A.queue_wait(queue) : VK_SUCCESS;
      std::lock_guard lk(g.mu);
      s1b_queue_done(queue, upto);
      return r;
    }
    std::unique_lock lk(g.mu);
    // §REVIEW-1213 H15：照 DevWait 先把停著的右眼送出去。原本 vkQueueWaitIdle 不看 park：右眼命令還沒送就返回，
    // 應用程式接著銷毀的物件會被之後才送的影子 CB 讀到。
    if (g.park.valid) {
      if (g.fly.valid) wait_fly_unlocked(lk, nullptr);
      if (!g.fly.valid) {
        launch_parked_unlocked(lk, nullptr, "QueueWait");
        g.pair_open = false;
      }
    }
    if (g.fly.valid) wait_fly_unlocked(lk, nullptr);
    VkResult r = g.A.queue_wait ? g.A.queue_wait(queue) : VK_SUCCESS;
    if (g.B.queue_wait && g.queue_b) g.B.queue_wait(g.queue_b);
    return r;
  }

  VKAPI_ATTR VkResult VKAPI_CALL GetMemFd(VkDevice dev, const VkMemoryGetFdInfoKHR *gi, int *fd) {
    std::lock_guard lk(g.mu);
    hit("vkGetMemoryFdKHR");
    // 應用程式要的是 GPU A 的 fd。GPU B 的匯出只發生在擷取環，不從這裡換。
    return g.A.get_fd ? g.A.get_fd(dev, gi, fd) : VK_ERROR_EXTENSION_NOT_PRESENT;
  }

  VKAPI_ATTR VkResult VKAPI_CALL Present(VkQueue queue, const VkPresentInfoKHR *pi) {
    TwWait _tw(TwKind::Present, tw_table());  // §THREAD-WAIT
    B8eTrace _t8e(14, "Present");
    std::unique_lock lk(g.mu);
    hit("vkQueuePresentKHR");
    g.present_calls++;
    bq_note_frame();
    note_present_interval();
    init_split();
    // 分眼時 app 拿到的是代理影像。先 blit 回真的 swapchain，再 present。
    if (g.split_viewport) return present_proxy(lk, queue, pi);
    return g.A.present ? g.A.present(queue, pi) : VK_ERROR_EXTENSION_NOT_PRESENT;
  }

#include "viple_layer_b7.inc"
#include "viple_layer_s1.inc"
#include "viple_layer_s1b.inc"
#include "viple_layer_bfail.inc"  // §DUAL-BFAIL：第二張卡中途壞掉
#include "viple_layer_dx.inc"
#include "viple_layer_cs.inc"
#include "viple_layer_mp.inc"
#include "viple_layer_mvs.inc"
#include "viple_layer_mvx.inc"
#include "viple_layer_vsave.inc"
#include "viple_layer_vrs.inc"
#include "viple_layer_ep.inc"
#include "viple_layer_inter.inc"  // §EYE-INTER
#include "viple_layer_rptime.inc"
#include "viple_layer_nvk.inc"  // §DUAL-NVK：原生 Vulkan 引擎的分眼
#include "viple_layer_shared.inc"  // §DUAL-SHARED：從別的裝置匯入的影像
#include "viple_layer_wd.inc"  // §DUAL-WD：卡住看門狗
#include "viple_layer_verify.inc"  // §DUAL-VERIFY：執行中核對第二張卡畫的右眼
#include "viple_layer_quad.inc"  // §DUAL-QUAD：把 OpenXR 平面層畫進兩張卡的擷取影像

  // §VR-ARRIVAL-JITTER：呼叫端須持有 g.mu；熱路徑只做取時間與寫固定陣列，每 10 秒才排序印一行
  void timing_on_frame_locked(const State::CapFrame *f) {
    if (!g.timing_path_logged) {
      g.timing_path_logged = true;
      const char *split_s = g.split_viewport ? "viewport" : (g.split_eye ? "eye" : "off");
      const char *quad_s = !g.qd ? "idle" : (g.qd->off ? "off" : ((g.qd->hold.on || g.qd->ends > 0) ? "hold" : "idle"));
      logfmt("[VIPLE-DUAL-TIMING] path: cap=%s split=%s out=%s proto=%s mp=%d sbs=%d mvs=%d nvk=%d bsync=%d brec=%d defer=%d b_hook=%s b_wait=%s route=%d join=%d xq=%zu wp=%d quad=%s cap_on_b=%d split_off=%d rptime=%d",
        g.timing_cap_path, split_s, g.out_local ? "local" : "blit", g.proto_x2 ? "vxr1x2" : "vxr2",
        g_mp.mode, g_mp.sbs.load(std::memory_order_relaxed) ? 1 : 0, g_mvs.split, g.nvk ? 1 : 0,
        g.out_local ? (g.s1b_mode == 1 ? 1 : 0) : 0, g.bq_on ? 1 : 0, g.submits_defer > 0 ? 1 : 0,
        g.timing_b_hook, g.timing_b_wait, g.timing_route_seen, g.timing_join_seen ? 1 : 0,
        g.s1b_bq.size(), g_wp.ok ? 1 : 0, quad_s, cap_on_b(1) ? 1 : 0, g.split_off ? 1 : 0, rptime_cfg() ? 1 : 0);
    }
    viple_dual_timing::FrameSample s {};
    s.t_claim = f->diag_claim ? f->diag_claim : (f->t_claim > 0 ? (uint64_t) f->t_claim : 0ull);
    s.t_sub_a = f->diag_sub_a;
    s.t_done_a = f->diag_done_a;
    s.t_park_b = f->diag_park_b;
    s.t_sub_b = f->diag_sub_b;
    s.t_done_b = f->diag_done_b;
    s.t_seen_b = 0;  // 驅動層分不開 GPU fence 真正完成時刻與 CPU 看到完成的時刻
    g.timing.push(s);

    // 第二張卡單張超過 10 ms（平常 4～5 ms）：每個視窗最多記 8 行，附牆上時鐘（UTC 毫秒），拿去和主機 log 對時間。
    // 2026-12-21 實機每 10 秒有 1～4 張要 14～17 ms，第一張卡沒有，要找是誰週期性地佔住第二張卡
    if (s.t_sub_b && s.t_done_b > s.t_sub_b && s.t_done_b - s.t_sub_b >= 10000000ull && g.timing_slow_logged < 8) {
      ++g.timing_slow_logged;
      const long long wall_ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      const double a_ms = (s.t_sub_a && s.t_done_a > s.t_sub_a) ? (double) (s.t_done_a - s.t_sub_a) / 1e6 : -1.0;
      logfmt("[VIPLE-DUAL-TIMING] slow B submit->done=%.1f ms (A %.1f ms) wall_ms=%lld age_ms=%.1f",
        (double) (s.t_done_b - s.t_sub_b) / 1e6, a_ms, wall_ms, (double) (now_ns() - s.t_done_b) / 1e6);
    }

    const uint64_t now = now_ns();
    if (!g.timing_win_ns) g.timing_win_ns = now;
    if (now < g.timing_win_ns || now - g.timing_win_ns < 10000000000ull) return;
    g.timing_win_ns = now;
    g.timing_slow_logged = 0;
    const viple_dual_timing::Summary sum = g.timing.take_summary();
    if (sum.n == 0) return;

    char a_cs[48], a_sd[48], b_cp[48], b_ps[48], b_sd[48], b_ds[48], pair_cb[48], b_phase[24];
    viple_dual_timing::format_pct(a_cs, sizeof a_cs, sum.a_claim_to_submit);
    viple_dual_timing::format_pct(a_sd, sizeof a_sd, sum.a_submit_to_done);
    viple_dual_timing::format_pct(b_cp, sizeof b_cp, sum.b_claim_to_park);
    viple_dual_timing::format_pct(b_ps, sizeof b_ps, sum.b_park_to_submit);
    viple_dual_timing::format_pct(b_sd, sizeof b_sd, sum.b_submit_to_done);
    viple_dual_timing::format_pct(b_ds, sizeof b_ds, sum.b_done_to_seen);
    viple_dual_timing::format_pct(pair_cb, sizeof pair_cb, sum.pair_claim_to_both);
    if (sum.has_b_submit_phase) snprintf(b_phase, sizeof b_phase, "%.2f", sum.b_submit_phase_r);
    else snprintf(b_phase, sizeof b_phase, "-");

    logfmt("[VIPLE-DUAL-TIMING] 10s n=%zu | A us p50/p95/max: claim->submit=%s submit->done=%s | B: claim->park=%s park->submit=%s submit->done=%s done->seen=%s | pair claim->both=%s | b_submit_phase R=%s | who_last A/B=%zu/%zu",
      sum.n, a_cs, a_sd, b_cp, b_ps, b_sd, b_ds, pair_cb, b_phase, sum.who_last_a, sum.who_last_b);
  }

  struct Hook {
    const char *name;
    PFN_vkVoidFunction fn;
  };

  // device 與 instance 都會被 loader 拿這張表對名字。
  const Hook kHooks[] = {
    {"vkGetInstanceProcAddr", (PFN_vkVoidFunction) nullptr},  // 下面特別處理
    {"vkCreateInstance", (PFN_vkVoidFunction) CreateInstance},
    {"vkDestroyInstance", (PFN_vkVoidFunction) DestroyInstance},
    {"vkEnumerateDeviceExtensionProperties", (PFN_vkVoidFunction) EnumerateDeviceExtensionProperties},
    {"vkCreateDevice", (PFN_vkVoidFunction) CreateDevice},
    {"vkCmdClearDepthStencilImage", (PFN_vkVoidFunction) Ent<CmdClearDS>::call},
    {"vkGetPhysicalDeviceMemoryProperties", (PFN_vkVoidFunction) GetPhysMemProps},
    {"vkGetPhysicalDeviceMemoryProperties2", (PFN_vkVoidFunction) GetPhysMemProps2},
    {"vkGetPhysicalDeviceMemoryProperties2KHR", (PFN_vkVoidFunction) GetPhysMemProps2},
    {"vkDestroyDevice", (PFN_vkVoidFunction) Ent<DestroyDevice>::call},
    {"vkGetDeviceQueue", (PFN_vkVoidFunction) Ent<GetDeviceQueue>::call},
    {"vkGetDeviceQueue2", (PFN_vkVoidFunction) Ent<GetDeviceQueue2>::call},
    {"vkCreateBuffer", (PFN_vkVoidFunction) Ent<CreateBuffer>::call},
    {"vkDestroyBuffer", (PFN_vkVoidFunction) Ent<DestroyBuffer>::call},
    {"vkCreateImage", (PFN_vkVoidFunction) Ent<CreateImage>::call},
    {"vkDestroyImage", (PFN_vkVoidFunction) Ent<DestroyImage>::call},
    {"vkCreateImageView", (PFN_vkVoidFunction) Ent<CreateImageView>::call},
    {"vkDestroyImageView", (PFN_vkVoidFunction) Ent<DestroyImageView>::call},
    {"vkCreateSampler", (PFN_vkVoidFunction) Ent<CreateSampler>::call},
    {"vkDestroySampler", (PFN_vkVoidFunction) Ent<DestroySampler>::call},
    {"vkCreateShaderModule", (PFN_vkVoidFunction) Ent<CreateShader>::call},
    {"vkDestroyShaderModule", (PFN_vkVoidFunction) Ent<DestroyShader>::call},
    {"vkCreateDescriptorSetLayout", (PFN_vkVoidFunction) Ent<CreateDSL>::call},
    {"vkDestroyDescriptorSetLayout", (PFN_vkVoidFunction) Ent<DestroyDSL>::call},
    {"vkCreateDescriptorPool", (PFN_vkVoidFunction) Ent<CreateDPool>::call},
    {"vkDestroyDescriptorPool", (PFN_vkVoidFunction) Ent<DestroyDPool>::call},
    {"vkAllocateDescriptorSets", (PFN_vkVoidFunction) Ent<AllocSets>::call},
    {"vkFreeDescriptorSets", (PFN_vkVoidFunction) Ent<FreeSets>::call},
    {"vkResetDescriptorPool", (PFN_vkVoidFunction) Ent<ResetDPool>::call},
    {"vkUpdateDescriptorSets", (PFN_vkVoidFunction) Ent<UpdateSets>::call},
    {"vkCreatePipelineLayout", (PFN_vkVoidFunction) Ent<CreatePLayout>::call},
    {"vkDestroyPipelineLayout", (PFN_vkVoidFunction) Ent<DestroyPLayout>::call},
    {"vkCreateRenderPass", (PFN_vkVoidFunction) Ent<CreateRP>::call},
    {"vkDestroyRenderPass", (PFN_vkVoidFunction) Ent<DestroyRP>::call},
    {"vkCreateFramebuffer", (PFN_vkVoidFunction) Ent<CreateFB>::call},
    {"vkDestroyFramebuffer", (PFN_vkVoidFunction) Ent<DestroyFB>::call},
    {"vkCreateGraphicsPipelines", (PFN_vkVoidFunction) Ent<CreateGP>::call},
    {"vkCreateComputePipelines", (PFN_vkVoidFunction) Ent<CreateCP>::call},
    {"vkDestroyPipeline", (PFN_vkVoidFunction) Ent<DestroyPipe>::call},
    {"vkCreateCommandPool", (PFN_vkVoidFunction) Ent<CreateCPool>::call},
    {"vkDestroyCommandPool", (PFN_vkVoidFunction) Ent<DestroyCPool>::call},
    {"vkAllocateCommandBuffers", (PFN_vkVoidFunction) Ent<AllocCB>::call},
    {"vkFreeCommandBuffers", (PFN_vkVoidFunction) Ent<FreeCB>::call},
    {"vkCreateFence", (PFN_vkVoidFunction) Ent<CreateFence>::call},
    {"vkDestroyFence", (PFN_vkVoidFunction) Ent<DestroyFence>::call},
    {"vkResetFences", (PFN_vkVoidFunction) Ent<ResetFences>::call},
    {"vkWaitForFences", (PFN_vkVoidFunction) Ent<WaitFences>::call},
    {"vkGetFenceStatus", (PFN_vkVoidFunction) Ent<FenceStatus>::call},
    {"vkCreateQueryPool", (PFN_vkVoidFunction) Ent<CreateQP>::call},
    {"vkDestroyQueryPool", (PFN_vkVoidFunction) Ent<DestroyQP>::call},
    {"vkGetQueryPoolResults", (PFN_vkVoidFunction) Ent<GetQuery>::call},
    {"vkAllocateMemory", (PFN_vkVoidFunction) Ent<AllocMem>::call},
    {"vkFreeMemory", (PFN_vkVoidFunction) Ent<FreeMem>::call},
    {"vkMapMemory", (PFN_vkVoidFunction) Ent<MapMem>::call},
    {"vkUnmapMemory", (PFN_vkVoidFunction) Ent<UnmapMem>::call},
    {"vkFlushMappedMemoryRanges", (PFN_vkVoidFunction) Ent<FlushMem>::call},
    {"vkInvalidateMappedMemoryRanges", (PFN_vkVoidFunction) Ent<InvalMem>::call},
    {"vkCmdCopyQueryPoolResults", (PFN_vkVoidFunction) Ent<CmdCopyQP>::call},
    {"vkCreateSemaphore", (PFN_vkVoidFunction) Ent<CreateSem>::call},
    {"vkDestroySemaphore", (PFN_vkVoidFunction) Ent<DestroySem>::call},
    {"vkWaitSemaphores", (PFN_vkVoidFunction) Ent<WaitSems>::call},
    {"vkWaitSemaphoresKHR", (PFN_vkVoidFunction) Ent<WaitSems>::call},
    {"vkGetSemaphoreCounterValue", (PFN_vkVoidFunction) Ent<SemVal>::call},
    {"vkGetSemaphoreCounterValueKHR", (PFN_vkVoidFunction) Ent<SemVal>::call},
    {"vkBindBufferMemory", (PFN_vkVoidFunction) Ent<BindBuf>::call},
    {"vkBindImageMemory", (PFN_vkVoidFunction) Ent<BindImg>::call},
    {"vkBindBufferMemory2", (PFN_vkVoidFunction) Ent<BindBuf2>::call},
    {"vkBindBufferMemory2KHR", (PFN_vkVoidFunction) Ent<BindBuf2>::call},
    {"vkBindImageMemory2", (PFN_vkVoidFunction) Ent<BindImg2>::call},
    {"vkBindImageMemory2KHR", (PFN_vkVoidFunction) Ent<BindImg2>::call},
    {"vkGetBufferMemoryRequirements", (PFN_vkVoidFunction) Ent<BufReq>::call},
    {"vkGetImageMemoryRequirements", (PFN_vkVoidFunction) Ent<ImgReq>::call},
    {"vkBeginCommandBuffer", (PFN_vkVoidFunction) Ent<BeginCB>::call},
    {"vkEndCommandBuffer", (PFN_vkVoidFunction) Ent<EndCB>::call},
    {"vkResetCommandBuffer", (PFN_vkVoidFunction) Ent<ResetCB>::call},
    {"vkCmdPipelineBarrier", (PFN_vkVoidFunction) Ent<CmdBarrier>::call},
    {"vkCmdCopyBuffer", (PFN_vkVoidFunction) Ent<CmdCopyBuf>::call},
    {"vkCmdCopyImage", (PFN_vkVoidFunction) Ent<CmdCopyImg>::call},
    {"vkCmdBlitImage", (PFN_vkVoidFunction) Ent<CmdBlit>::call},
    {"vkCmdCopyBufferToImage", (PFN_vkVoidFunction) Ent<CmdB2I>::call},
    {"vkCmdCopyImageToBuffer", (PFN_vkVoidFunction) Ent<CmdI2B>::call},
    {"vkCmdBeginRenderPass", (PFN_vkVoidFunction) Ent<CmdBeginRP>::call},
    {"vkCmdEndRenderPass", (PFN_vkVoidFunction) Ent<CmdEndRP>::call},
    {"vkCmdBindPipeline", (PFN_vkVoidFunction) Ent<CmdBindPipe>::call},
    {"vkCmdBindDescriptorSets", (PFN_vkVoidFunction) Ent<CmdBindSets>::call},
    {"vkCmdPushConstants", (PFN_vkVoidFunction) Ent<CmdPush>::call},
    {"vkCmdSetViewport", (PFN_vkVoidFunction) Ent<CmdVP>::call},
    {"vkCmdSetScissor", (PFN_vkVoidFunction) Ent<CmdScissor>::call},
    {"vkCmdDraw", (PFN_vkVoidFunction) Ent<CmdDraw>::call},
    {"vkCmdDrawIndexed", (PFN_vkVoidFunction) Ent<CmdDrawIdx>::call},
    {"vkCmdBindVertexBuffers", (PFN_vkVoidFunction) Ent<CmdBindVB>::call},
    {"vkCmdBindIndexBuffer", (PFN_vkVoidFunction) Ent<CmdBindIB>::call},
    {"vkCmdResetQueryPool", (PFN_vkVoidFunction) Ent<CmdResetQ>::call},
    {"vkCmdWriteTimestamp", (PFN_vkVoidFunction) Ent<CmdTS>::call},
    {"vkQueueSubmit", (PFN_vkVoidFunction) Ent<QueueSubmit>::call},
    {"vkQueueSubmit2", (PFN_vkVoidFunction) Ent<QueueSubmit2>::call},
    {"vkQueueSubmit2KHR", (PFN_vkVoidFunction) Ent<QueueSubmit2>::call},
    {"vkCmdPipelineBarrier2", (PFN_vkVoidFunction) Ent<CmdBarrier2>::call},
    {"vkCmdPipelineBarrier2KHR", (PFN_vkVoidFunction) Ent<CmdBarrier2>::call},
    {"vkCmdBeginRendering", (PFN_vkVoidFunction) Ent<CmdBeginRendering>::call},
    {"vkCmdBeginRenderingKHR", (PFN_vkVoidFunction) Ent<CmdBeginRendering>::call},
    {"vkCmdEndRendering", (PFN_vkVoidFunction) Ent<CmdEndRendering>::call},
    {"vkCmdEndRenderingKHR", (PFN_vkVoidFunction) Ent<CmdEndRendering>::call},
    {"vkCmdCopyBuffer2", (PFN_vkVoidFunction) Ent<CmdCopyBuf2>::call},
    {"vkCmdCopyBuffer2KHR", (PFN_vkVoidFunction) Ent<CmdCopyBuf2>::call},
    {"vkCmdCopyImage2", (PFN_vkVoidFunction) Ent<CmdCopyImg2>::call},
    {"vkCmdCopyImage2KHR", (PFN_vkVoidFunction) Ent<CmdCopyImg2>::call},
    {"vkCmdCopyBufferToImage2", (PFN_vkVoidFunction) Ent<CmdB2I2>::call},
    {"vkCmdCopyBufferToImage2KHR", (PFN_vkVoidFunction) Ent<CmdB2I2>::call},
    {"vkCmdCopyImageToBuffer2", (PFN_vkVoidFunction) Ent<CmdI2B2>::call},
    {"vkCmdCopyImageToBuffer2KHR", (PFN_vkVoidFunction) Ent<CmdI2B2>::call},
    {"vkCmdBlitImage2", (PFN_vkVoidFunction) Ent<CmdBlit2>::call},
    {"vkCmdBlitImage2KHR", (PFN_vkVoidFunction) Ent<CmdBlit2>::call},
    {"vkCmdSetViewportWithCount", (PFN_vkVoidFunction) Ent<CmdVPCount>::call},
    {"vkCmdSetViewportWithCountEXT", (PFN_vkVoidFunction) Ent<CmdVPCount>::call},
    {"vkCmdSetScissorWithCount", (PFN_vkVoidFunction) Ent<CmdScissorCount>::call},
    {"vkCmdSetScissorWithCountEXT", (PFN_vkVoidFunction) Ent<CmdScissorCount>::call},
    {"vkCmdBindDescriptorSets2", (PFN_vkVoidFunction) Ent<CmdBindSets2>::call},
    {"vkCmdBindDescriptorSets2KHR", (PFN_vkVoidFunction) Ent<CmdBindSets2>::call},
    {"vkCmdUpdateBuffer", (PFN_vkVoidFunction) Ent<CmdUpdateBuf>::call},
    {"vkCmdFillBuffer", (PFN_vkVoidFunction) Ent<CmdFillBuf>::call},
    {"vkCmdClearColorImage", (PFN_vkVoidFunction) Ent<CmdClearColor>::call},
    {"vkCmdClearAttachments", (PFN_vkVoidFunction) Ent<CmdClearAtt>::call},
    {"vkCmdSetCullMode", (PFN_vkVoidFunction) Ent<CmdCull>::call},
    {"vkCmdSetCullModeEXT", (PFN_vkVoidFunction) Ent<CmdCull>::call},
    {"vkCmdSetFrontFace", (PFN_vkVoidFunction) Ent<CmdFront>::call},
    {"vkCmdSetFrontFaceEXT", (PFN_vkVoidFunction) Ent<CmdFront>::call},
    {"vkCmdSetPrimitiveTopology", (PFN_vkVoidFunction) Ent<CmdTopo>::call},
    {"vkCmdSetPrimitiveTopologyEXT", (PFN_vkVoidFunction) Ent<CmdTopo>::call},
    {"vkCmdSetDepthTestEnable", (PFN_vkVoidFunction) Ent<CmdDepthTest>::call},
    {"vkCmdSetDepthTestEnableEXT", (PFN_vkVoidFunction) Ent<CmdDepthTest>::call},
    {"vkCmdSetDepthWriteEnable", (PFN_vkVoidFunction) Ent<CmdDepthWrite>::call},
    {"vkCmdSetDepthWriteEnableEXT", (PFN_vkVoidFunction) Ent<CmdDepthWrite>::call},
    {"vkCmdSetDepthCompareOp", (PFN_vkVoidFunction) Ent<CmdDepthCmp>::call},
    {"vkCmdSetDepthCompareOpEXT", (PFN_vkVoidFunction) Ent<CmdDepthCmp>::call},
    {"vkCmdSetRasterizerDiscardEnable", (PFN_vkVoidFunction) Ent<CmdRastDiscard>::call},
    {"vkCmdSetRasterizerDiscardEnableEXT", (PFN_vkVoidFunction) Ent<CmdRastDiscard>::call},
    {"vkCmdSetPrimitiveRestartEnable", (PFN_vkVoidFunction) Ent<CmdRestart>::call},
    {"vkCmdSetPrimitiveRestartEnableEXT", (PFN_vkVoidFunction) Ent<CmdRestart>::call},
    {"vkCmdSetDepthBiasEnable", (PFN_vkVoidFunction) Ent<CmdDepthBiasEn>::call},
    {"vkCmdSetDepthBiasEnableEXT", (PFN_vkVoidFunction) Ent<CmdDepthBiasEn>::call},
    {"vkCmdSetStencilTestEnable", (PFN_vkVoidFunction) Ent<CmdStencilTest>::call},
    {"vkCmdSetStencilTestEnableEXT", (PFN_vkVoidFunction) Ent<CmdStencilTest>::call},
    {"vkCmdSetStencilOp", (PFN_vkVoidFunction) Ent<CmdStencilOpFn>::call},
    {"vkCmdSetBlendConstants", (PFN_vkVoidFunction) Ent<CmdBlendConst>::call},
    {"vkCmdSetDepthBias", (PFN_vkVoidFunction) Ent<CmdDepthBiasFn>::call},
    {"vkCmdSetColorBlendEnableEXT", (PFN_vkVoidFunction) Ent<CmdBlendEn>::call},
    {"vkCmdSetColorBlendEquationEXT", (PFN_vkVoidFunction) Ent<CmdBlendEq>::call},
    {"vkCmdSetColorWriteMaskEXT", (PFN_vkVoidFunction) Ent<CmdWriteMask>::call},
    {"vkDeviceWaitIdle", (PFN_vkVoidFunction) Ent<DevWait>::call},
    {"vkQueueWaitIdle", (PFN_vkVoidFunction) Ent<QueueWait>::call},
    {"vkGetMemoryFdKHR", (PFN_vkVoidFunction) Ent<GetMemFd>::call},
    {"vkQueuePresentKHR", (PFN_vkVoidFunction) Ent<Present>::call},
    {"vkCmdDispatch", (PFN_vkVoidFunction) Ent<CmdDispatch>::call},
    {"vkCreateSwapchainKHR", (PFN_vkVoidFunction) Ent<CreateSwapchain>::call},
    {"vkDestroySwapchainKHR", (PFN_vkVoidFunction) Ent<DestroySwapchain>::call},
    {"vkGetSwapchainImagesKHR", (PFN_vkVoidFunction) Ent<GetSwapchainImages>::call},
    {"vkAcquireNextImageKHR", (PFN_vkVoidFunction) Ent<AcquireNextImage>::call},
    {"vkAcquireNextImage2KHR", (PFN_vkVoidFunction) Ent<AcquireNextImage2>::call},
    {"vkWaitForPresentKHR", (PFN_vkVoidFunction) Ent<WaitForPresent>::call},
    {"vkWaitForPresent2KHR", (PFN_vkVoidFunction) Ent<WaitForPresent2>::call},
  };

  PFN_vkVoidFunction find_hook(const char *name) {
    for (const Hook &h : kHooks) {
      if (h.fn && name_is(h.name, name)) return h.fn;
    }
    return find_dx_hook(name);
  }

  VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dev, const char *name);
  VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance inst, const char *name);

  VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance inst, const char *name) {
    if (!name) return nullptr;
    if (name_is(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction) GetInstanceProcAddr;
    if (name_is(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction) GetDeviceProcAddr;
    if (PFN_vkVoidFunction h = find_hook(name)) return h;
    // 沒攔截的函式要原樣往下傳。回傳 nullptr 會讓應用程式以為驅動沒有這個進入點。
    InstInfo in = inst ? inst_of(inst) : g_last_inst;
    return in.gipa ? in.gipa(inst ? inst : in.inst, name) : nullptr;
  }

  VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dev, const char *name) {
    if (!name || !dev) return nullptr;
    if (name_is(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction) GetDeviceProcAddr;
    DevScope sc(dev_by_key(disp_key(dev)));
    PFN_vkVoidFunction n = g.next_gdpa ? g.next_gdpa(dev, name) : nullptr;
    if (!n) return nullptr;  // 下一層沒有就不廣告
    if (name_is(name, "vkDestroyDevice")) return (PFN_vkVoidFunction) Ent<DestroyDevice>::call;
    // §REVIEW-1215 R031：vkGetDeviceProcAddr 可由多條執行緒同時呼叫；init_split 會寫 State 欄位，
    // 與其他 hook 讀取競爭，這裡先拿 g.mu 再初始化與檢查分眼狀態
    {
      std::lock_guard lk(g.mu);
      init_split();
      if (!g.split_viewport && !g.split_eye) return n;  // 沒要求分眼：整個裝置原樣直通，不進 layer
      if (PFN_vkVoidFunction h = find_hook(name)) return h;
      g.unknown[name]++;
    }
    return n;
  }

}  // namespace

extern "C" {

  VIPLE_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_VIPLE_dualgpuGetInstanceProcAddr(VkInstance inst, const char *name) {
    return GetInstanceProcAddr(inst, name);
  }

  VIPLE_LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_VIPLE_dualgpuGetDeviceProcAddr(VkDevice dev, const char *name) {
    return GetDeviceProcAddr(dev, name);
  }

  // §VR-DUALGPU：OpenXR runtime 在 xrCreateSession 問（viple_vr_ipc::query_dual_layer），開場 30 秒內每 45 幀再問一次
  // §DUAL-ABANDON：宣告過 DualReady、但沒有任何裝置建第二張卡時，在這裡改回 DualDeclined（見 viple_layer_cfg.inc）
  VIPLE_LAYER_EXPORT uint32_t viple_dualgpu_layer_state(void) {
    return dual_state_for_runtime();
  }

  // §DUAL-SWAP-EYES：OpenXR runtime 在 xrCreateSession 問這一場要不要對調左右眼，回的是 layer 自己的決定
  // （vcfg 的 VIPLE_MIRROR_SWAP_EYES；值是 vswap::decision_e）。runtime 那邊還要自己確認這一場真的由 layer 擷取
  // 才對調，layer 送標籤前也會問回 runtime 的決定（viple_vr_swap_eyes_state），兩邊都確定才對調
  VIPLE_LAYER_EXPORT uint32_t viple_dualgpu_swap_eyes(void) {
    return (uint32_t) vswap::parse(vcfg("VIPLE_MIRROR_SWAP_EYES"));
  }

  // §VR-CAP-WAIT（2026-12-24）：runtime 開場次時向 layer 要每一幀左右兩張卡的擷取完成狀態（見 ../common/viple_vr_capture_status.h）。
  // caller_size／caller_version 不合回 nullptr（舊 runtime 不呼叫、舊 layer 沒這個匯出，兩邊都照常跑）。
  VIPLE_LAYER_EXPORT viple_vr_capture::Status *viple_dualgpu_capture_status(uint32_t caller_size, uint32_t caller_version, uint32_t enable) {
    return cap_status_export(caller_size, caller_version, enable);
  }

  // §DUAL-QUAD：OpenXR runtime 在 xrEndFrame 把這一幀的平面層交過來（介面與回傳值在 ../common/viple_xr_quads.h）。
  // 會在應用程式的 queue 上提交：D3D11 由 runtime 拿著 DXVK 的送出鎖呼叫；Vulkan 遊戲這時不可以用綁定的那條 queue
  VIPLE_LAYER_EXPORT uint32_t viple_dualgpu_xr_quads(const viple_xr_quads::Frame *f) {
    using viple_xr_quads::Status;
    if (!viple_xr_quads::frame_ok(f)) return (uint32_t) Status::BadArg;
    DevScope sc(dev_by_key(disp_key(as_h<VkDevice>(f->device))));
    if (t_dev == &g_none) return (uint32_t) Status::Inactive;
    std::lock_guard lk(g.mu);
    // 別的執行緒正在送出（s1b_submit2 途中會放掉鎖）：等它送完，提交順序才不會交錯
    // 上限用時鐘算：Windows 的 usleep(20) 一次就是 1～15 ms，數次數的話遊戲會在 xrEndFrame 停好幾秒
    for (const uint64_t t0 = now_ns(); f->count && g.in_submit.load();) {
      if (g.mu.depth != 1 || now_ns() - t0 > 50000000ull) return (uint32_t) Status::Missed;  // 留著的那一對由下一次擷取交出去
      g.mu.unlock();
      usleep(20);
      g.mu.lock();
    }
    return (uint32_t) qd_end_frame(*f);
  }

  VIPLE_LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    vos::pin_self();
    if (v->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = VK_LAYER_VIPLE_dualgpuGetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = VK_LAYER_VIPLE_dualgpuGetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
  }

}  // extern "C"
