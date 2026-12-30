/**
 * @file src/platform/linux/wayland.h
 * @brief Declarations for Wayland capture.
 */
#pragma once

// standard includes
#include <bitset>
#include <cstdint>
#include <vector>

#ifdef SUNSHINE_BUILD_WAYLAND
  #include <linux-dmabuf-unstable-v1.h>
  #include <wlr-screencopy-unstable-v1.h>
  #include <xdg-output-unstable-v1.h>
#endif

// local includes
#include "graphics.h"
#include "wlr_gbm_pick.h"

/**
 * The classes defined in this macro block should only be used by
 * cpp files whose compilation depends on SUNSHINE_BUILD_WAYLAND
 */
#ifdef SUNSHINE_BUILD_WAYLAND

namespace wl {
  using display_internal_t = util::safe_ptr<wl_display, wl_display_disconnect>;

  class frame_t {
  public:
    frame_t();
    void destroy();

    egl::surface_descriptor_t sd;
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
  };

  /// 擷取緩衝所在顯示卡的 DRM 節點（記住的候選；還沒擷取過就用等一下會先試的那張）。
  /// 給編碼器選同一張卡：兩張 NVIDIA 時另一張匯不進這個 dmabuf。查不到回 0。
  std::uint64_t capture_node_rdev();

  class dmabuf_t {
  public:
    enum status_e {
      WAITING,  ///< Waiting for a frame
      READY,  ///< Frame is ready
      REINIT,  ///< Reinitialize the frame
      GBM_NEXT,  ///< 這個候選被拒絕了，下一輪直接以同一個請求重發（不交付、不等格線）
      GBM_RETRY,  ///< 全部 GBM 候選都失敗：等到 gbm_retry_at()（至少 1 秒後）才從頭重來這一張
    };

    dmabuf_t();
    ~dmabuf_t();

    dmabuf_t(dmabuf_t &&) = delete;
    dmabuf_t(const dmabuf_t &) = delete;
    dmabuf_t &operator=(const dmabuf_t &) = delete;
    dmabuf_t &operator=(dmabuf_t &&) = delete;

    /**
     * @brief 發出一個新的擷取請求（capture_output）。
     * @param with_damage 版本 >= 2 時改用 copy_with_damage：合成器等到有 damage 才複製並回 ready；
     *        版本檢查在這裡用 wl_proxy_get_version 再把一次，低版本一律退回普通 copy。
     * 請求會跨呼叫保留在 pending_frame_，逾時不重發；要取消（游標開關改變、保險、結束）
     * 呼叫 cancel_pending()，不可在還有 pending 時直接再 listen 一次。
     */
    void listen(zwlr_screencopy_manager_v1 *screencopy_manager, zwp_linux_dmabuf_v1 *dmabuf_interface, wl_output *output, bool blend_cursor = false, bool with_damage = false);

    /// 取消等待中的請求：destroy frame 並收拾還沒用到的 wl_buffer／gbm_bo。
    /// 取消後才到的 buffer_params_created 會被世代編號判為過期並安全忽略（buffer 直接 destroy）。
    void cancel_pending();

    bool has_pending() const {
      return pending_frame_ != nullptr;
    }

    bool pending_with_damage() const {
      return pending_with_damage_;
    }

    /// GBM 全部候選失敗後、下一輪從頭重試的最早時刻（失敗後至少間隔 1 秒，不可連續重試洗 log）
    std::chrono::steady_clock::time_point gbm_retry_at() const {
      return gbm_retry_at_;
    }

    /// 到期重來時呼叫：重新列舉 render node 並從頭建候選清單（記住的候選已在失敗時清掉）
    void reset_gbm_picker();
    static void buffer_params_created(void *data, struct zwp_linux_buffer_params_v1 *params, struct wl_buffer *wl_buffer);
    static void buffer_params_failed(void *data, struct zwp_linux_buffer_params_v1 *params);
    void buffer(zwlr_screencopy_frame_v1 *frame, std::uint32_t format, std::uint32_t width, std::uint32_t height, std::uint32_t stride);
    void linux_dmabuf(zwlr_screencopy_frame_v1 *frame, std::uint32_t format, std::uint32_t width, std::uint32_t height);
    void buffer_done(zwlr_screencopy_frame_v1 *frame);
    void flags(zwlr_screencopy_frame_v1 *frame, std::uint32_t flags);
    void damage(zwlr_screencopy_frame_v1 *frame, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height);
    void ready(zwlr_screencopy_frame_v1 *frame, std::uint32_t tv_sec_hi, std::uint32_t tv_sec_lo, std::uint32_t tv_nsec);
    void failed(zwlr_screencopy_frame_v1 *frame);

    frame_t *get_next_frame() {
      return current_frame == &frames[0] ? &frames[1] : &frames[0];
    }

    status_e status;
    std::array<frame_t, 2> frames;
    frame_t *current_frame;
    zwlr_screencopy_frame_v1_listener listener;
    bool y_invert {false};

  private:
    /// buffer_params 的回呼上下文：資料是這個不是 frame 本身。
    /// frame 取消後就 destroy 了，回呼再到時若還解參考 frame 物件會出事；
    /// 所以帶著世代編號等回呼自己來對，過期就只 destroy 新建的 buffer。
    struct params_ctx_t {
      dmabuf_t *self;
      zwlr_screencopy_frame_v1 *frame;  ///< 只存指標值做比對，不可解參考（取消後可能已 destroy）
      std::uint64_t generation;
    };

    /// 列出所有 render node 的路徑（順序照 drmGetDevices2）
    std::vector<std::string> render_node_paths();

    /// 確保 gbm_device 是這個 node 的（需要換 node 時先收舊的；呼叫時不可有活著的 current_bo）
    bool ensure_gbm_device(const std::string &node_path);
    void cleanup_gbm_device();

    /// 依 process 記住的成功候選建 picker（第一次建緩衝時呼叫）
    void init_gbm_picker();

    /// 全部候選都失敗收尾：清掉 process 記住的候選、status = GBM_RETRY 並設定重試時刻，只印一次錯誤
    void exhaust_gbm_candidates();

    void cleanup_gbm();
    void create_and_copy_dmabuf(zwlr_screencopy_frame_v1 *frame);

    /// frame 還在 pending 且世代沒換過才算數（§REVIEW-1215 R010 的舊請求回呼不採納）
    bool is_current_frame(zwlr_screencopy_frame_v1 *frame) const {
      return frame != nullptr && frame == pending_frame_;
    }

    /// destroy 並清掉 pending_frame_（沒有 pending 時是 no-op）
    void destroy_pending_frame();

    /// 收拾這一張已建立的緩衝（next frame 的 fd、gbm_bo、wl_buffer）；還沒建立時是 no-op
    void cleanup_abandoned_buffer();

    /// 這一張直接失敗收尾：世代換代、destroy frame、收緩衝、status = REINIT
    void fail_current_frame();

    /// 從 params_ctxs_ 摘掉並 delete ctx（回呼進來時呼叫，delete 後呼叫端不可再碰 ctx）
    void take_params_ctx(params_ctx_t *ctx);

    zwlr_screencopy_frame_v1 *pending_frame_ {nullptr};
    bool pending_with_damage_ {false};
    bool buffer_in_flight_ {false};  ///< 已把 fd 存進 next frame、gbm_bo 還活著
    std::uint64_t generation_ {0};
    std::vector<params_ctx_t *> params_ctxs_;  ///< 還沒等到 created／failed 回呼的 params（取消後可能不只一個）

    zwp_linux_dmabuf_v1 *dmabuf_interface {nullptr};

    struct {
      bool supported {false};
      std::uint32_t format;
      std::uint32_t width;
      std::uint32_t height;
      std::uint32_t stride;
    } shm_info;

    struct {
      bool supported {false};
      std::uint32_t format;
      std::uint32_t width;
      std::uint32_t height;
    } dmabuf_info;

    struct gbm_device *gbm_device {nullptr};
    int drm_fd {-1};
    std::string current_gbm_node_;  ///< gbm_device 現在開著的 node 路徑（空＝還沒開）
    struct gbm_bo *current_bo {nullptr};
    struct wl_buffer *current_wl_buffer {nullptr};

    wlr_gbm_pick::picker_t gbm_picker_;
    bool gbm_picker_ready_ {false};
    std::chrono::steady_clock::time_point gbm_retry_at_ {};
    /// 正在等 params 回呼的那個候選（成功時拿來記住並印選定行）
    wlr_gbm_pick::candidate_t attempt_candidate_;
    std::uint64_t attempt_modifier_ {0};
    int attempt_planes_ {0};
  };

  class monitor_t {
  public:
    explicit monitor_t(wl_output *output);

    monitor_t(monitor_t &&) = delete;
    monitor_t(const monitor_t &) = delete;
    monitor_t &operator=(const monitor_t &) = delete;
    monitor_t &operator=(monitor_t &&) = delete;

    void listen(zxdg_output_manager_v1 *output_manager);
    void xdg_name(zxdg_output_v1 *, const char *name);
    void xdg_description(zxdg_output_v1 *, const char *description);
    void xdg_position(zxdg_output_v1 *, std::int32_t x, std::int32_t y);
    void xdg_size(zxdg_output_v1 *, std::int32_t width, std::int32_t height);

    void xdg_done(zxdg_output_v1 *) {}

    void wl_geometry(wl_output *wl_output, std::int32_t x, std::int32_t y, std::int32_t physical_width, std::int32_t physical_height, std::int32_t subpixel, const char *make, const char *model, std::int32_t transform) {}

    void wl_mode(wl_output *wl_output, std::uint32_t flags, std::int32_t width, std::int32_t height, std::int32_t refresh);

    void wl_done(wl_output *wl_output) {}

    void wl_scale(wl_output *wl_output, std::int32_t factor) {}

    wl_output *output;
    std::string name;
    std::string description;
    // §REVIEW-1215 R010：沒有收到 mode／position 事件時也要是 0，不能留六個不定值。
    platf::touch_port_t viewport {};
    std::int32_t refresh_mhz = 0;  ///< §VIEW-PHASE 第二輪：wl_mode 送來的更新率（mHz），0＝還沒收到
    wl_output_listener wl_listener;
    zxdg_output_v1_listener xdg_listener;
  };

  class interface_t {
    struct bind_t {
      std::uint32_t id;
      std::uint32_t version;
    };

  public:
    enum interface_e {
      XDG_OUTPUT,  ///< xdg-output
      WLR_EXPORT_DMABUF,  ///< screencopy manager
      LINUX_DMABUF,  ///< linux-dmabuf protocol
      MAX_INTERFACES,  ///< Maximum number of interfaces
    };

    interface_t() noexcept;

    interface_t(interface_t &&) = delete;
    interface_t(const interface_t &) = delete;
    interface_t &operator=(const interface_t &) = delete;
    interface_t &operator=(interface_t &&) = delete;

    void listen(wl_registry *registry);

    bool operator[](interface_e bit) const {
      return interface[bit];
    }

    std::vector<std::unique_ptr<monitor_t>> monitors;
    zwlr_screencopy_manager_v1 *screencopy_manager {nullptr};
    zwp_linux_dmabuf_v1 *dmabuf_interface {nullptr};
    zxdg_output_manager_v1 *output_manager {nullptr};

  private:
    void add_interface(wl_registry *registry, std::uint32_t id, const char *interface, std::uint32_t version);
    void del_interface(wl_registry *registry, uint32_t id);

    std::bitset<MAX_INTERFACES> interface;
    wl_registry_listener listener;
  };

  class display_t {
  public:
    /**
     * @brief Initialize display.
     * If display_name == nullptr -> display_name = std::getenv("WAYLAND_DISPLAY")
     * @param display_name The name of the display.
     * @return 0 on success, -1 on failure.
     */
    int init(const char *display_name = nullptr);

    // Roundtrip with Wayland connection
    void roundtrip();

    /// dispatch 的結果：逾時與連線已死一定要分開，
    /// 呼叫端把斷線當逾時只會空轉重試，永遠不會 reinit（§REVIEW-1215 SV-R010）。
    enum class dispatch_e {
      events,  ///< 有派送事件（本輪可能已讓 frame ready／failed）
      timeout,  ///< 等滿 timeout 沒有事件，連線還好
      error,  ///< 連線已死或讀寫失敗，呼叫端應回 error／reinit
    };

    // Wait up to the timeout to read and dispatch new events
    dispatch_e dispatch(std::chrono::milliseconds timeout);

    // Get the registry associated with the display
    // No need to manually free the registry
    wl_registry *registry();

    inline display_internal_t::pointer get() {
      return display_internal.get();
    }

  private:
    display_internal_t display_internal;
  };

  std::vector<std::unique_ptr<monitor_t>> monitors(const char *display_name = nullptr);
  int init();
}  // namespace wl
#else

struct wl_output;
struct zxdg_output_manager_v1;

namespace wl {
  class monitor_t {
  public:
    monitor_t(wl_output *output);

    monitor_t(monitor_t &&) = delete;
    monitor_t(const monitor_t &) = delete;
    monitor_t &operator=(const monitor_t &) = delete;
    monitor_t &operator=(monitor_t &&) = delete;

    void listen(zxdg_output_manager_v1 *output_manager);

    wl_output *output;
    std::string name;
    std::string description;
    // §REVIEW-1215 R010：沒有收到 mode／position 事件時也要是 0，不能留六個不定值。
    platf::touch_port_t viewport {};
    std::int32_t refresh_mhz = 0;  ///< §VIEW-PHASE 第二輪：wl_mode 送來的更新率（mHz），0＝還沒收到
  };

  inline std::vector<std::unique_ptr<monitor_t>> monitors(const char *display_name = nullptr) {
    return {};
  }

  inline int init() {
    return -1;
  }
}  // namespace wl
#endif
