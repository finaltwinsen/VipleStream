/**
 * @file src/platform/linux/wayland.cpp
 * @brief Definitions for Wayland capture.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ios>
#include <mutex>
#include <optional>
#include <string>

// platform includes
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-util.h>
#include <xf86drm.h>

// local includes
#include "flat_mv_gpu_hint.h"
#include "graphics.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/round_robin.h"
#include "src/utility.h"
#include "wayland.h"

extern const wl_interface wl_output_interface;

using namespace std::literals;

// Disable warning for converting incompatible functions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wpmf-conversions"

namespace wl {

  // Helper to call C++ method from wayland C callback
  template<class T, class Method, Method m, class... Params>
  static auto classCall(void *data, Params... params) -> decltype(((*reinterpret_cast<T *>(data)).*m)(params...)) {
    return ((*reinterpret_cast<T *>(data)).*m)(params...);
  }

#define CLASS_CALL(c, m) classCall<c, decltype(&c::m), &c::m>

  // Define buffer params listener
  static const struct zwp_linux_buffer_params_v1_listener params_listener = {
    .created = dmabuf_t::buffer_params_created,
    .failed = dmabuf_t::buffer_params_failed
  };

  // VipleStream §K.1: route libwayland's internal log (default writes to
  // stderr → mixes with our journald output, plus on display EPIPE the
  // default handler doesn't propagate cleanly back to capture loop) into
  // boost::log so messages land in our normal log file with structured
  // levels.  Install once before first wl_display_connect.
  static void wl_log_to_boost(const char *fmt, va_list args) {
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, args);
    // libwayland appends '\n' — strip for cleaner log lines.
    auto len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
      buf[--len] = '\0';
    }
    BOOST_LOG(warning) << "[libwayland] "sv << buf;
  }

  static std::once_flag wl_log_handler_installed;

  // §WLR-GBM：成功過的候選要跨擷取階段沿用（重新建 display 也不重試前面失敗過的組合），
  // 所以記在 process 層級，跟 dmabuf 物件的壽命無關。
  static std::mutex remembered_gbm_mutex;
  static std::optional<wlr_gbm_pick::candidate_t> remembered_gbm_candidate;
  // 全部候選失敗的錯誤只印一次（直到有候選成功為止），避免每 2 ms 重試洗 log。
  static std::atomic<bool> gbm_failure_reported {false};

  static std::optional<wlr_gbm_pick::candidate_t> process_remembered_gbm() {
    std::scoped_lock lock(remembered_gbm_mutex);
    return remembered_gbm_candidate;
  }

  static void forget_process_remembered_gbm() {
    std::scoped_lock lock(remembered_gbm_mutex);
    remembered_gbm_candidate.reset();
  }

  /// 記住成功的候選；換成新的才印一行選定行（同一個候選每場重印只是噪音）
  static void remember_gbm_candidate(const wlr_gbm_pick::candidate_t &candidate, std::uint64_t modifier, int planes) {
    bool changed = false;
    {
      std::scoped_lock lock(remembered_gbm_mutex);
      changed = !remembered_gbm_candidate || *remembered_gbm_candidate != candidate;
      if (changed) {
        remembered_gbm_candidate = candidate;
      }
    }
    if (changed) {
      BOOST_LOG(info) << "[VIPLE-WLR-DMABUF] node="sv << candidate.node_path << " linear="sv << (candidate.linear ? 1 : 0)
                      << " modifier=0x"sv << std::hex << modifier << std::dec << " planes="sv << planes;
    }
    gbm_failure_reported.store(false, std::memory_order_relaxed);
  }

  /// 全部候選失敗：只印第一次，之後等成功了才再有資格印
  static void report_gbm_failure_once() {
    if (!gbm_failure_reported.exchange(true, std::memory_order_relaxed)) {
      BOOST_LOG(error) << "[VIPLE-WLR-GBM] all GBM buffer candidates failed; retrying in 1 s"sv;
    }
  }

  int display_t::init(const char *display_name) {
    std::call_once(wl_log_handler_installed, []() {
      wl_log_set_handler_client(wl_log_to_boost);
    });

    if (!display_name) {
      display_name = std::getenv("WAYLAND_DISPLAY");
    }

    if (!display_name) {
      BOOST_LOG(error) << "[wayland] Environment variable WAYLAND_DISPLAY has not been defined"sv;
      return -1;
    }

    display_internal.reset(wl_display_connect(display_name));
    if (!display_internal) {
      BOOST_LOG(error) << "[wayland] Couldn't connect to Wayland display: "sv << display_name;
      return -1;
    }

    BOOST_LOG(info) << "[wayland] Found display ["sv << display_name << ']';

    return 0;
  }

  void display_t::roundtrip() {
    wl_display_roundtrip(display_internal.get());
  }

  /**
   * @brief Waits up to the specified timeout to dispatch new events on the wl_display.
   * @param timeout The timeout in milliseconds.
   * @return `events` if events were dispatched, `timeout` if the wait simply
   *         expired, `error` if the connection is dead. The three are kept
   *         separate so callers can reinit on a dead display instead of
   *         spinning on timeouts forever (§REVIEW-1215 SV-R010)。
   */
  display_t::dispatch_e display_t::dispatch(std::chrono::milliseconds timeout) {
    // VipleStream §K.1: detect fatal display error early.  When the
    // compositor closes the socket (e.g. portal session ended after
    // streaming client disconnect), wl_display_get_error returns
    // non-zero and any further wl_display_* call would either re-fire
    // libwayland's "Error reading events from display: Broken pipe"
    // log line or block.  Bail out so callers can trigger reinit
    // instead of looping on a dead display.
    if (auto err = wl_display_get_error(display_internal.get()); err != 0) {
      BOOST_LOG(warning) << "[wayland] display fatal error ("sv << err << "): connection lost"sv;
      return dispatch_e::error;
    }

    // Check if any events are queued already. If not, flush
    // outgoing events, and prepare to wait for readability.
    if (wl_display_prepare_read(display_internal.get()) == 0) {
      if (wl_display_flush(display_internal.get()) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(display_internal.get());
        BOOST_LOG(warning) << "[wayland] display flush failed errno="sv << errno;
        return dispatch_e::error;
      }

      // Wait for an event to come in
      struct pollfd pfd = {};
      pfd.fd = wl_display_get_fd(display_internal.get());
      pfd.events = POLLIN;
      const auto polled = poll(&pfd, 1, static_cast<int>(timeout.count()));
      if (polled == 1 && (pfd.revents & POLLIN)) {
        // Read the new event(s)
        if (wl_display_read_events(display_internal.get()) < 0) {
          BOOST_LOG(warning) << "[wayland] read_events failed errno="sv << errno;
          return dispatch_e::error;
        }
      } else if (polled == 0) {
        // 真的等滿逾時：合成器還在，只是這一輪沒事件。
        wl_display_cancel_read(display_internal.get());
        return dispatch_e::timeout;
      } else if (polled < 0 && errno == EINTR) {
        // 被訊號打斷不是錯誤也不是合成器死了，當成這一輪逾時讓呼叫端重問。
        wl_display_cancel_read(display_internal.get());
        return dispatch_e::timeout;
      } else {
        // poll 其他錯誤，或 socket 已掛（POLLHUP／POLLERR 沒 POLLIN）：連線已死，
        // 不可裝成逾時，否則呼叫端會在死連線上無限空轉。
        wl_display_cancel_read(display_internal.get());
        BOOST_LOG(warning) << "[wayland] poll failed polled="sv << polled << " revents="sv << pfd.revents << " errno="sv << errno;
        return dispatch_e::error;
      }
    }

    // Dispatch any existing or new pending events
    if (wl_display_dispatch_pending(display_internal.get()) < 0) {
      BOOST_LOG(warning) << "[wayland] dispatch_pending failed errno="sv << errno;
      return dispatch_e::error;
    }
    return dispatch_e::events;
  }

  wl_registry *display_t::registry() {
    return wl_display_get_registry(display_internal.get());
  }

  inline monitor_t::monitor_t(wl_output *output):
      output {output},
      wl_listener {
        &CLASS_CALL(monitor_t, wl_geometry),
        &CLASS_CALL(monitor_t, wl_mode),
        &CLASS_CALL(monitor_t, wl_done),
        &CLASS_CALL(monitor_t, wl_scale),
      },
      xdg_listener {
        &CLASS_CALL(monitor_t, xdg_position),
        &CLASS_CALL(monitor_t, xdg_size),
        &CLASS_CALL(monitor_t, xdg_done),
        &CLASS_CALL(monitor_t, xdg_name),
        &CLASS_CALL(monitor_t, xdg_description)
      } {
  }

  inline void monitor_t::xdg_name(zxdg_output_v1 *, const char *name) {
    this->name = name;

    BOOST_LOG(info) << "[wayland] Name: "sv << this->name;
  }

  void monitor_t::xdg_description(zxdg_output_v1 *, const char *description) {
    this->description = description;

    BOOST_LOG(info) << "[wayland] Found monitor: "sv << this->description;
  }

  void monitor_t::xdg_position(zxdg_output_v1 *, std::int32_t x, std::int32_t y) {
    viewport.offset_x = x;
    viewport.offset_y = y;

    BOOST_LOG(info) << "[wayland] Offset: "sv << x << 'x' << y;
  }

  void monitor_t::xdg_size(zxdg_output_v1 *, std::int32_t width, std::int32_t height) {
    viewport.logical_width = width;
    viewport.logical_height = height;
    BOOST_LOG(info) << "[wayland] Logical size: "sv << width << 'x' << height;
  }

  void monitor_t::wl_mode(
    wl_output *wl_output,
    std::uint32_t flags,
    std::int32_t width,
    std::int32_t height,
    std::int32_t refresh
  ) {
    // §REVIEW-1215 R010：只有 WL_OUTPUT_MODE_CURRENT 是目前模式；其他模式（合成器較晚送出）不可覆寫解析度。
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) {
      return;
    }
    viewport.width = width;
    viewport.height = height;
    refresh_mhz = refresh;  // §VIEW-PHASE 第二輪：mode 事件本來就帶更新率，順手留下來

    BOOST_LOG(info) << "[wayland] Resolution: "sv << width << 'x' << height;
  }

  void monitor_t::listen(zxdg_output_manager_v1 *output_manager) {
    auto xdg_output = zxdg_output_manager_v1_get_xdg_output(output_manager, output);
    zxdg_output_v1_add_listener(xdg_output, &xdg_listener, this);
    wl_output_add_listener(output, &wl_listener, this);
  }

  interface_t::interface_t() noexcept
      :
      screencopy_manager {nullptr},
      dmabuf_interface {nullptr},
      output_manager {nullptr},
      listener {
        &CLASS_CALL(interface_t, add_interface),
        &CLASS_CALL(interface_t, del_interface)
      } {
  }

  void interface_t::listen(wl_registry *registry) {
    wl_registry_add_listener(registry, &listener, this);
  }

  void interface_t::add_interface(
    wl_registry *registry,
    std::uint32_t id,
    const char *interface,
    std::uint32_t version
  ) {
    BOOST_LOG(debug) << "[wayland] Available interface: "sv << interface << '(' << id << ") version "sv << version;

    if (!std::strcmp(interface, wl_output_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      monitors.emplace_back(
        std::make_unique<monitor_t>(
          (wl_output *) wl_registry_bind(registry, id, &wl_output_interface, std::min<std::uint32_t>(version, 2))
        )
      );
    } else if (!std::strcmp(interface, zxdg_output_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      output_manager = (zxdg_output_manager_v1 *) wl_registry_bind(registry, id, &zxdg_output_manager_v1_interface, std::min<std::uint32_t>(version, 3));

      this->interface[XDG_OUTPUT] = true;
    } else if (!std::strcmp(interface, zwlr_screencopy_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      screencopy_manager = (zwlr_screencopy_manager_v1 *) wl_registry_bind(registry, id, &zwlr_screencopy_manager_v1_interface, std::min<std::uint32_t>(version, 3));

      this->interface[WLR_EXPORT_DMABUF] = true;
    } else if (!std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      dmabuf_interface = (zwp_linux_dmabuf_v1 *) wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, std::min<std::uint32_t>(version, 3));

      this->interface[LINUX_DMABUF] = true;
    }
  }

  void interface_t::del_interface(wl_registry *registry, uint32_t id) {
    BOOST_LOG(info) << "[wayland] Delete: "sv << id;
  }

  // §WLR-GBM：列出所有 render node（舊版只取第一個能開的，NVIDIA 在那個 node 上建不出 LINEAR 緩衝就永遠失敗）
  static std::vector<std::string> list_render_nodes() {
    std::vector<std::string> nodes;
    drmDevice *devices[16];
    const int n = drmGetDevices2(0, devices, 16);
    if (n <= 0) {
      return nodes;
    }
    for (int i = 0; i < n; i++) {
      if (devices[i] && (devices[i]->available_nodes & (1 << DRM_NODE_RENDER))) {
        if (const auto *path = devices[i]->nodes[DRM_NODE_RENDER]; path && *path) {
          nodes.emplace_back(path);
        }
      }
    }
    drmFreeDevices(devices, n);
    return nodes;
  }

  std::vector<std::string> dmabuf_t::render_node_paths() {
    return list_render_nodes();
  }

  std::uint64_t capture_node_rdev() {
    if (const auto remembered = process_remembered_gbm()) {
      return platf::flat_mv_hint::rdev_of_path(remembered->node_path.c_str());
    }
    const auto nodes = list_render_nodes();
    return nodes.empty() ? platf::flat_mv_hint::k_none : platf::flat_mv_hint::rdev_of_path(nodes.front().c_str());
  }

  void dmabuf_t::cleanup_gbm_device() {
    if (gbm_device) {
      gbm_device_destroy(gbm_device);
      gbm_device = nullptr;
    }
    if (drm_fd >= 0) {
      close(drm_fd);
      drm_fd = -1;
    }
    current_gbm_node_.clear();
  }

  bool dmabuf_t::ensure_gbm_device(const std::string &node_path) {
    if (gbm_device && current_gbm_node_ == node_path) {
      return true;
    }
    // 換 node：呼叫時保證沒有活著的 current_bo（失敗的候選已收掉），舊 device 直接關。
    cleanup_gbm_device();
    const int fd = open(node_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      return false;
    }
    auto *device = gbm_create_device(fd);
    if (!device) {
      close(fd);
      return false;
    }
    gbm_device = device;
    drm_fd = fd;
    current_gbm_node_ = node_path;
    return true;
  }

  void dmabuf_t::init_gbm_picker() {
    gbm_picker_.reset(render_node_paths(), process_remembered_gbm());
    gbm_picker_ready_ = true;
  }

  void dmabuf_t::reset_gbm_picker() {
    init_gbm_picker();
    if (status == GBM_RETRY || status == GBM_NEXT) {
      status = READY;
    }
  }

  void dmabuf_t::exhaust_gbm_candidates() {
    ++generation_;
    destroy_pending_frame();
    cleanup_abandoned_buffer();
    pending_with_damage_ = false;
    // 記住的那個剛才也失敗了：清掉，1 秒後從頭試全部候選，而不是又從它開始。
    forget_process_remembered_gbm();
    gbm_retry_at_ = std::chrono::steady_clock::now() + 1s;
    status = GBM_RETRY;
    report_gbm_failure_once();
  }

  // Cleanup GBM
  void dmabuf_t::cleanup_gbm() {
    if (current_bo) {
      gbm_bo_destroy(current_bo);
      current_bo = nullptr;
    }

    if (current_wl_buffer) {
      wl_buffer_destroy(current_wl_buffer);
      current_wl_buffer = nullptr;
    }
  }

  dmabuf_t::dmabuf_t():
      status {READY},
      frames {},
      current_frame {&frames[0]},
      listener {
        &CLASS_CALL(dmabuf_t, buffer),
        &CLASS_CALL(dmabuf_t, flags),
        &CLASS_CALL(dmabuf_t, ready),
        &CLASS_CALL(dmabuf_t, failed),
        &CLASS_CALL(dmabuf_t, damage),
        &CLASS_CALL(dmabuf_t, linux_dmabuf),
        &CLASS_CALL(dmabuf_t, buffer_done),
      } {
  }

  void dmabuf_t::destroy_pending_frame() {
    if (pending_frame_) {
      zwlr_screencopy_frame_v1_destroy(pending_frame_);
      pending_frame_ = nullptr;
    }
  }

  void dmabuf_t::cleanup_abandoned_buffer() {
    if (buffer_in_flight_) {
      // fd 已存進 next frame 又沒被交付：取消或失敗時由這裡關掉，不可跟著 wl_buffer 一起漏（或跟交付的那張搶同一個 fd）。
      get_next_frame()->destroy();
      buffer_in_flight_ = false;
    }
    cleanup_gbm();
  }

  void dmabuf_t::fail_current_frame() {
    ++generation_;
    destroy_pending_frame();
    cleanup_abandoned_buffer();
    pending_with_damage_ = false;
    status = REINIT;
  }

  void dmabuf_t::take_params_ctx(params_ctx_t *ctx) {
    const auto it = std::find(params_ctxs_.begin(), params_ctxs_.end(), ctx);
    if (it != params_ctxs_.end()) {
      params_ctxs_.erase(it);
    }
    delete ctx;
  }

  void dmabuf_t::cancel_pending() {
    // 世代先換：取消之後才到的 buffer_params_created 會被判為過期，只 destroy buffer 不碰這一張。
    ++generation_;
    destroy_pending_frame();
    cleanup_abandoned_buffer();
    pending_with_damage_ = false;
    if (status == WAITING || status == GBM_NEXT) {
      status = READY;
    }
    // GBM_RETRY 不清：重試時刻還沒到就結束這一場，下一場仍要等到那時才重來。
  }

  // Start capture
  void dmabuf_t::listen(
    zwlr_screencopy_manager_v1 *screencopy_manager,
    zwp_linux_dmabuf_v1 *dmabuf_interface,
    wl_output *output,
    bool blend_cursor,
    bool with_damage
  ) {
    // §REVIEW-1215 R010 已修：逾時就把這張留著等（pending_frame_），下一輪不再發一張新的，
    // 所以不會有兩個請求共用 current_wl_buffer／current_bo。真的要換才 cancel_pending()，
    // 而且每個 frame／params 回呼都先對 pending 與世代，舊回呼一律忽略。
    if (pending_frame_) {
      cancel_pending();
    }
    ++generation_;
    this->dmabuf_interface = dmabuf_interface;
    // Reset state
    shm_info.supported = false;
    dmabuf_info.supported = false;

    // 綁定的版本低於 2 沒有 copy_with_damage，即使呼叫端想用也退回普通 copy
    const bool wants_damage = with_damage && screencopy_manager &&
                              wl_proxy_get_version(reinterpret_cast<wl_proxy *>(screencopy_manager)) >= 2;

    // Create new frame
    auto frame = zwlr_screencopy_manager_v1_capture_output(
      screencopy_manager,
      blend_cursor ? 1 : 0,
      output
    );
    if (!frame) {
      BOOST_LOG(error) << "[wayland] capture_output returned no frame"sv;
      pending_with_damage_ = false;
      status = REINIT;
      return;
    }

    // Store frame data pointer for callbacks
    zwlr_screencopy_frame_v1_set_user_data(frame, this);

    // Add listener
    zwlr_screencopy_frame_v1_add_listener(frame, &listener, this);

    pending_frame_ = frame;
    pending_with_damage_ = wants_damage;
    buffer_in_flight_ = false;
    status = WAITING;
  }

  dmabuf_t::~dmabuf_t() {
    // 還在等回呼的 params 上下文由這裡收：合成器已斷線時它們不會再回來，
    // 留著只有漏記憶體；cancel_pending() 已把世代換掉，晚到的回呼（若還有機會被派送）也只會被判過期。
    cancel_pending();
    for (auto *ctx : params_ctxs_) {
      delete ctx;
    }
    params_ctxs_.clear();
    cleanup_gbm();

    for (auto &frame : frames) {
      frame.destroy();
    }

    cleanup_gbm_device();
  }

  // Buffer format callback
  void dmabuf_t::buffer(
    zwlr_screencopy_frame_v1 *frame,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t stride
  ) {
    if (!is_current_frame(frame)) {
      return;  // 已取消的舊請求：格式資訊不可蓋掉現在這張的
    }
    shm_info.supported = true;
    shm_info.format = format;
    shm_info.width = width;
    shm_info.height = height;
    shm_info.stride = stride;
  }

  // DMA-BUF format callback
  void dmabuf_t::linux_dmabuf(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t format,
    std::uint32_t width,
    std::uint32_t height
  ) {
    if (!is_current_frame(frame)) {
      return;
    }
    dmabuf_info.supported = true;
    dmabuf_info.format = format;
    dmabuf_info.width = width;
    dmabuf_info.height = height;
  }

  // Flags callback
  void dmabuf_t::flags(zwlr_screencopy_frame_v1 *frame, std::uint32_t flags) {
    if (!is_current_frame(frame)) {
      return;
    }
    y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
    BOOST_LOG(verbose) << "Frame flags: "sv << flags << (y_invert ? " (y_invert)" : "");
  }

  // DMA-BUF creation helper
  // §WLR-GBM：候選清單逐個在這裡同步試（開 node 失敗、建不出緩衝、plane 不合規格就換下一個，
  // 同一個 node 先試完 LINEAR 與非 LINEAR 才換 node）；這裡成功只代表本機建得出，
  // 合成器若以 buffer_params_failed 拒絕再換下一個並重新請求這一張。全部試完才進 GBM_RETRY，
  // 等至少 1 秒後由迴圈從頭重來，而且錯誤只印一次，不可像以前每張失敗就 REINIT 重來洗版。
  void dmabuf_t::create_and_copy_dmabuf(zwlr_screencopy_frame_v1 *frame) {
    if (!is_current_frame(frame)) {
      return;
    }
    if (!gbm_picker_ready_) {
      init_gbm_picker();
    }

    struct plane_info_t {
      int fd = -1;
      std::uint32_t stride = 0;
      std::uint32_t offset = 0;
    };

    while (const auto candidate = gbm_picker_.current()) {
      if (!ensure_gbm_device(candidate->node_path)) {
        gbm_picker_.advance_on_failure();
        continue;
      }

      const auto use_flags = candidate->linear ? (GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR) : GBM_BO_USE_RENDERING;
      auto *bo = gbm_bo_create(gbm_device, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, use_flags);
      if (!bo) {
        gbm_picker_.advance_on_failure();
        continue;
      }

      // NVIDIA 壓縮格式可能不只一個 plane；sd 只放得下 4 個，不合規格就當這個候選不可用，換下一個試
      const auto planes = gbm_bo_get_plane_count(bo);
      if (planes < 1 || planes > 4) {
        gbm_bo_destroy(bo);
        gbm_picker_.advance_on_failure();
        continue;
      }

      std::array<plane_info_t, 4> plane_infos {};
      bool planes_ok = true;
      for (int i = 0; i < planes; ++i) {
        plane_infos[i].fd = gbm_bo_get_fd_for_plane(bo, i);
        plane_infos[i].stride = gbm_bo_get_stride_for_plane(bo, i);
        plane_infos[i].offset = gbm_bo_get_offset(bo, i);
        if (plane_infos[i].fd < 0) {
          planes_ok = false;
          break;
        }
      }
      if (!planes_ok) {
        for (const auto &plane : plane_infos) {
          if (plane.fd >= 0) {
            close(plane.fd);
          }
        }
        gbm_bo_destroy(bo);
        gbm_picker_.advance_on_failure();
        continue;
      }

      const auto modifier = gbm_bo_get_modifier(bo);
      current_bo = bo;
      attempt_candidate_ = *candidate;
      attempt_modifier_ = modifier;
      attempt_planes_ = planes;

      // Store every plane in the surface descriptor for later use
      auto *next_frame = get_next_frame();
      next_frame->destroy();
      for (int i = 0; i < planes; ++i) {
        next_frame->sd.fds[i] = plane_infos[i].fd;
        next_frame->sd.pitches[i] = plane_infos[i].stride;
        next_frame->sd.offsets[i] = plane_infos[i].offset;
      }
      next_frame->sd.modifier = modifier;
      buffer_in_flight_ = true;

      // Create linux-dmabuf buffer：每個 plane 都要 add（plane 欄位是索引，modifier 每個 plane 共用同一顆）
      auto *params = zwp_linux_dmabuf_v1_create_params(dmabuf_interface);
      for (int i = 0; i < planes; ++i) {
        zwp_linux_buffer_params_v1_add(params, plane_infos[i].fd, i, plane_infos[i].offset, plane_infos[i].stride, modifier >> 32, modifier & 0xffffffff);
      }

      // Add listener for buffer creation：資料帶上下文與世代，不直接帶 frame（取消後 frame 已 destroy）
      auto *ctx = new params_ctx_t {this, frame, generation_};
      params_ctxs_.push_back(ctx);
      zwp_linux_buffer_params_v1_add_listener(params, &params_listener, ctx);

      // Create Wayland buffer (async - callback will handle copy)
      zwp_linux_buffer_params_v1_create(params, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, 0);
      return;
    }

    exhaust_gbm_candidates();
  }

  // Buffer done callback - time to create buffer
  void dmabuf_t::buffer_done(zwlr_screencopy_frame_v1 *frame) {
    if (!is_current_frame(frame)) {
      return;  // 已取消的舊請求：不可再替它建緩衝（會跟現在這張共用 current_bo）
    }
    auto next_frame = get_next_frame();

    // Prefer DMA-BUF if supported
    if (dmabuf_info.supported && dmabuf_interface) {
      // Store format info first
      next_frame->sd.fourcc = dmabuf_info.format;
      next_frame->sd.width = dmabuf_info.width;
      next_frame->sd.height = dmabuf_info.height;

      // Create and start copy
      create_and_copy_dmabuf(frame);
    } else if (shm_info.supported) {
      // SHM fallback would go here
      BOOST_LOG(warning) << "[wayland] SHM capture not implemented"sv;
      fail_current_frame();
    } else {
      BOOST_LOG(error) << "[wayland] No supported buffer types"sv;
      fail_current_frame();
    }
  }

  // Buffer params created callback
  void dmabuf_t::buffer_params_created(
    void *data,
    struct zwp_linux_buffer_params_v1 *params,
    struct wl_buffer *buffer
  ) {
    auto *ctx = static_cast<params_ctx_t *>(data);
    auto *self = ctx->self;
    const auto frame = ctx->frame;
    const auto generation = ctx->generation;
    self->take_params_ctx(ctx);

    zwp_linux_buffer_params_v1_destroy(params);

    if (!self->is_current_frame(frame) || generation != self->generation_) {
      // 取消後才到：這一張已經不用了，新建的 buffer 直接收掉，不可拿去 copy，更不可蓋掉現在這張的 wl_buffer。
      if (buffer) {
        wl_buffer_destroy(buffer);
      }
      return;
    }

    // Store for cleanup
    self->current_wl_buffer = buffer;

    // 合成器接受這顆緩衝了：這個候選記住下來（換擷取階段也沿用），不等到 ready 才記，
    // 因為選定與否的判定點就是合成器肯收；寫進 process 記住值，換成新的才印一行選定行。
    self->gbm_picker_.note_success();
    remember_gbm_candidate(self->attempt_candidate_, self->attempt_modifier_, self->attempt_planes_);

    // Start the actual copy（這一張是用 copy_with_damage 發的就等 damage，合成器才會送 damage＋ready）
    if (self->pending_with_damage_) {
      zwlr_screencopy_frame_v1_copy_with_damage(self->pending_frame_, buffer);
    } else {
      zwlr_screencopy_frame_v1_copy(self->pending_frame_, buffer);
    }
  }

  // Buffer params failed callback
  void dmabuf_t::buffer_params_failed(
    void *data,
    struct zwp_linux_buffer_params_v1 *params
  ) {
    auto *ctx = static_cast<params_ctx_t *>(data);
    auto *self = ctx->self;
    const auto frame = ctx->frame;
    const auto generation = ctx->generation;
    self->take_params_ctx(ctx);

    zwp_linux_buffer_params_v1_destroy(params);

    if (!self->is_current_frame(frame) || generation != self->generation_) {
      return;  // 過期的失敗：現在這張的緩衝不可被收掉
    }

    // 這個候選被合成器拒絕：收掉它，換下一個候選並由迴圈重新請求這一張（GBM_NEXT）；
    // 換完就沒了才進 GBM_RETRY。單一候選被拒只記 debug——錯誤要等全部失敗、只印一次，不可每張洗版。
    BOOST_LOG(debug) << "[wayland] buffer params rejected for node="sv << self->attempt_candidate_.node_path
                     << " linear="sv << (self->attempt_candidate_.linear ? 1 : 0) << "; trying the next GBM candidate"sv;
    self->cleanup_abandoned_buffer();
    self->destroy_pending_frame();
    self->pending_with_damage_ = false;
    ++self->generation_;
    if (self->gbm_picker_.advance_on_failure()) {
      self->status = GBM_NEXT;
    } else {
      self->exhaust_gbm_candidates();
    }
  }

  // Ready callback
  void dmabuf_t::ready(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t tv_sec_hi,
    std::uint32_t tv_sec_lo,
    std::uint32_t tv_nsec
  ) {
    if (!is_current_frame(frame)) {
      return;  // 已取消的舊請求：frame 已 destroy，不可再 destroy 一次，也不可把現在這張標成 ready
    }
    // Frame is ready for use, GBM buffer now contains screen content
    current_frame->destroy();
    current_frame = get_next_frame();

    std::uint64_t sec = (std::uint64_t(tv_sec_hi) << 32) | tv_sec_lo;
    auto ready_ts = std::chrono::seconds(sec) + std::chrono::nanoseconds(tv_nsec);
    current_frame->frame_timestamp = std::chrono::steady_clock::time_point {
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(ready_ts)
    };

    // Keep the GBM buffer alive but destroy the Wayland objects
    if (current_wl_buffer) {
      wl_buffer_destroy(current_wl_buffer);
      current_wl_buffer = nullptr;
    }

    cleanup_gbm();

    buffer_in_flight_ = false;
    ++generation_;
    destroy_pending_frame();
    pending_with_damage_ = false;
    status = READY;
  }

  // Failed callback
  void dmabuf_t::failed(zwlr_screencopy_frame_v1 *frame) {
    if (!is_current_frame(frame)) {
      return;
    }
    BOOST_LOG(error) << "[wayland] Frame capture failed"sv;

    fail_current_frame();
  }

  // Only called if using zwlr_screencopy_frame_v1_copy_with_damage()
  void dmabuf_t::damage(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t x,
    std::uint32_t y,
    std::uint32_t width,
    std::uint32_t height
  ) {
    if (!is_current_frame(frame)) {
      return;
    }
    // damage 的內容由合成器在複製時用掉，ready 會跟著到；這支只做在場確認，不存區域。
  };

  void frame_t::destroy() {
    for (auto x = 0; x < 4; ++x) {
      if (sd.fds[x] >= 0) {
        close(sd.fds[x]);

        sd.fds[x] = -1;
      }
    }
  }

  frame_t::frame_t() {
    // File descriptors aren't open
    std::fill_n(sd.fds, 4, -1);
  };

  std::vector<std::unique_ptr<monitor_t>> monitors(const char *display_name) {
    display_t display;

    if (display.init(display_name)) {
      return {};
    }

    interface_t interface;
    interface.listen(display.registry());

    display.roundtrip();

    if (!interface[interface_t::XDG_OUTPUT]) {
      BOOST_LOG(error) << "[wayland] Missing Wayland wire XDG_OUTPUT"sv;
      return {};
    }

    for (auto &monitor : interface.monitors) {
      if (interface.output_manager && monitor) {
        monitor->listen(interface.output_manager);
      }
    }

    display.roundtrip();

    return std::move(interface.monitors);
  }

  static bool validate() {
    display_t display;

    return display.init() == 0;
  }

  int init() {
    static bool validated = validate();

    return !validated;
  }

}  // namespace wl

#pragma GCC diagnostic pop
