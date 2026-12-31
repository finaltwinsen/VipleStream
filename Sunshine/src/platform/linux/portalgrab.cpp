/**
 * @file src/platform/linux/portalgrab.cpp
 * @brief Definitions for XDG portal grab.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <string.h>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// lib includes
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <libdrm/drm_fourcc.h>
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>
#include <spa/pod/builder.h>

// local includes
#include "src/platform/linux/capture_delay.h"
#include "src/platform/linux/compositor_gpu.h"
#include "src/platform/linux/portal_buffer.h"
#include "src/platform/linux/portal_output_watch.h"
#include "src/platform/linux/portal_pace.h"
#include "cuda.h"
#include "drm_broker.h"
#include "graphics.h"
#include "misc.h"
#include "probe_identity.h"
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
  #include "kwin_vdisplay.h"
  #include "src/fruc_display_learn.h"
#endif
#include "src/cursor_visibility.h"  // §CLIENT-CURSOR：clock_ms（selector 與快照時間同一顆鐘）
#include "src/globals.h"            // §CLIENT-CURSOR：client_cursor_suppressed
#include "src/kwin_cursor_stream.h"  // §CLIENT-CURSOR（Linux／KWin 虛擬螢幕）
#include "src/main.h"
#include "src/platform/common.h"
#include "src/video.h"
#include "vaapi.h"
#include "vulkan_encode.h"
#include "wayland.h"

#if !defined(__FreeBSD__)
  // platform includes
  #include <sys/capability.h>
  #include <sys/prctl.h>
#endif

namespace {
  // Buffer and limit constants
  constexpr int SPA_POD_BUFFER_SIZE = 4096;
  constexpr int MAX_PARAMS = 200;
  constexpr int MAX_DMABUF_FORMATS = 200;
  constexpr int MAX_DMABUF_MODIFIERS = 200;

  // Portal configuration constants
  constexpr uint32_t SOURCE_TYPE_MONITOR = 1;
  constexpr uint32_t CURSOR_MODE_EMBEDDED = 2;

  constexpr uint32_t PERSIST_FORGET = 0;
  constexpr uint32_t PERSIST_WHILE_RUNNING = 1;
  constexpr uint32_t PERSIST_UNTIL_REVOKED = 2;

  constexpr uint32_t TYPE_KEYBOARD = 1;
  constexpr uint32_t TYPE_POINTER = 2;
  constexpr uint32_t TYPE_TOUCHSCREEN = 4;

  // Portal D-Bus interface names and paths
  constexpr const char *PORTAL_NAME = "org.freedesktop.portal.Desktop";
  constexpr const char *PORTAL_PATH = "/org/freedesktop/portal/desktop";
  constexpr const char *REMOTE_DESKTOP_IFACE = "org.freedesktop.portal.RemoteDesktop";
  constexpr const char *SCREENCAST_IFACE = "org.freedesktop.portal.ScreenCast";
  constexpr const char *REQUEST_IFACE = "org.freedesktop.portal.Request";

  constexpr const char REQUEST_PREFIX[] = "/org/freedesktop/portal/desktop/request/";
  constexpr const char SESSION_PREFIX[] = "/org/freedesktop/portal/desktop/session/";
}  // namespace

using namespace std::literals;

namespace portal {
  // Forward declarations
  class session_cache_t;

  class restore_token_t {
  public:
    static std::string get() {
      return *token_;
    }

    static void set(std::string_view value) {
      *token_ = value;
    }

    static bool empty() {
      return token_->empty();
    }

    static void load() {
      std::ifstream file(get_file_path());
      if (file.is_open()) {
        std::getline(file, *token_);
        if (!token_->empty()) {
          BOOST_LOG(info) << "Loaded portal restore token from disk"sv;
        }
      }
    }

    static void save() {
      if (token_->empty()) {
        return;
      }
      std::ofstream file(get_file_path());
      if (file.is_open()) {
        file << *token_;
        BOOST_LOG(info) << "Saved portal restore token to disk"sv;
      } else {
        BOOST_LOG(warning) << "Failed to save portal restore token"sv;
      }
    }

  private:
    static inline const std::unique_ptr<std::string> token_ = std::make_unique<std::string>();

    static std::string get_file_path() {
      return platf::appdata().string() + "/portal_token";
    }
  };

  /**
   * @brief §PORTAL-DENY-BACKOFF: remember that the user cancelled the portal permission dialog.
   *
   * The capture re-init loop retries a failed display every ~200 ms, so without this a
   * "Deny" brings the dialog straight back.  After a cancel (response code 1) we do not
   * ask again for 30 s, doubling per consecutive cancel up to 10 min; a granted session resets it.
   */
  class user_cancel_t {
  public:
    static void note(std::string_view step) {
      std::scoped_lock lock(mtx_);
      const auto delay = std::min<std::chrono::seconds>(30s * (1 << std::min(count_, 5)), 10min);
      ++count_;
      until_ = std::chrono::steady_clock::now() + delay;
      reported_ = false;
      BOOST_LOG(warning) << "[VIPLE-PORTAL] permission dialog cancelled by the user ("sv << step
                         << ") - not asking again for "sv << delay.count() << " s"sv;
    }

    static bool blocked() {
      std::scoped_lock lock(mtx_);
      const auto now = std::chrono::steady_clock::now();
      if (now >= until_) {
        return false;
      }
      if (!reported_) {
        reported_ = true;
        BOOST_LOG(info) << "[VIPLE-PORTAL] skipping portal request, user cancelled "sv
                        << std::chrono::duration_cast<std::chrono::seconds>(until_ - now).count() << " s before the retry window ends"sv;
      }
      return true;
    }

    static void clear() {
      std::scoped_lock lock(mtx_);
      count_ = 0;
      until_ = {};
    }

  private:
    static inline std::mutex mtx_;
    static inline int count_ = 0;
    static inline std::chrono::steady_clock::time_point until_ {};
    static inline bool reported_ = false;
  };

  struct format_map_t {
    uint64_t fourcc;
    int32_t pw_format;
  };

  static constexpr std::array<format_map_t, 3> format_map = {{
    {DRM_FORMAT_ARGB8888, SPA_VIDEO_FORMAT_BGRA},
    {DRM_FORMAT_XRGB8888, SPA_VIDEO_FORMAT_BGRx},
    {0, 0},
  }};

  struct dbus_response_t {
    GMainLoop *loop = nullptr;
    GVariant *response = nullptr;
    GDBusConnection *conn = nullptr;
    guint subscription_id = 0;
    std::string request_path;  // 目前訂閱的 Request 路徑

    dbus_response_t() = default;
    dbus_response_t(const dbus_response_t &) = delete;
    dbus_response_t &operator=(const dbus_response_t &) = delete;

    // 還沒開始等就放棄（呼叫失敗）時也要取消訂閱：callback 的 user_data 指向這個物件
    ~dbus_response_t() {
      if (subscription_id != 0 && conn != nullptr) {
        g_dbus_connection_signal_unsubscribe(conn, subscription_id);
      }
    }
  };

  // §REVIEW-1223 U1：連 portal 期間，這個執行緒的 D-Bus 訊號只在自己的 GMainContext 派送（做法同 keep_awake.cpp）。
  // 用全域預設的那一個時，常駐圖示的主執行緒也會派送：Response 可能在這裡開始等之前就被它處理掉，之後的等待就不會結束
  class private_context_t {
  public:
    private_context_t():
        context(g_main_context_new()) {
      g_main_context_push_thread_default(context);
    }

    ~private_context_t() {
      g_main_context_pop_thread_default(context);
      g_main_context_unref(context);
    }

    private_context_t(const private_context_t &) = delete;
    private_context_t &operator=(const private_context_t &) = delete;

    GMainContext *get() const {
      return context;
    }

  private:
    GMainContext *context;
  };

  struct shared_state_t {
    std::atomic<int> negotiated_width {0};
    std::atomic<int> negotiated_height {0};
    std::atomic<bool> stream_dead {false};
  };

  struct stream_data_t {
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_video_info format;
    struct pw_buffer *current_buffer = nullptr;
    uint64_t drm_format;
    std::shared_ptr<shared_state_t> shared;
    std::mutex frame_mutex;
    std::condition_variable frame_cv;
    std::uint32_t pool_buffers = 0;  ///< 這條串流現在有幾個緩衝（add_buffer／remove_buffer 數的，只有 PipeWire 執行緒碰）
    bool mem_path_logged = false;  ///< 這次協商之後，記憶體緩衝走哪一種已經寫進 log（同上，只有 PipeWire 執行緒碰）
    size_t local_stride = 0;
    bool frame_ready = false;
    std::chrono::steady_clock::time_point arrived_at {};  ///< §PORTAL-PACE：手上這張畫面到達的時刻（frame_mutex）
    portal_pace::arrivals_t arrivals;  ///< §PORTAL-PACE：每一張到達的時刻，算更新週期（frame_mutex）
    // Two distinct memory pools
    std::vector<uint8_t> buffer_a;
    std::vector<uint8_t> buffer_b;
    // Points to the buffer currently owned by fill_img
    std::vector<uint8_t> *front_buffer;
    // Points to the buffer currently being written by on_process
    std::vector<uint8_t> *back_buffer;
    // 記憶體緩衝有兩種走法（portal_buffer.h 的 may_hold）：緩衝夠多時跟 DMA-BUF 一樣留在 current_buffer，下一張到了才還，
    // fill_img 直接從它複製（整張只複製一次）；太少時走下面這組，mem_frame 是 true。
    // §REVIEW-1103：這一組在 on_process 複製完就還給 PipeWire，fill_img 不可再讀那個 spa_buffer
    // （chunk／metadata 可能已被下一幀覆寫），需要的欄位先存在這裡。
    bool mem_frame = false;
    size_t mem_size = 0;
    std::optional<uint64_t> mem_seq;
    std::optional<uint64_t> mem_pts;
    std::optional<uint32_t> mem_flags;
    std::optional<bool> mem_damage;
    // §SRV-CAP-PORTAL（2026-12-13）：PipeWire 執行緒這一側的計數（capture() 每 10 秒取走歸零，印 [VIPLE-PORTAL-CAP]）。
    // 用來分開「合成器送來的新畫面就這麼多」與「送來了但擷取端沒拿到」：
    // pw_buffers＝dequeue 到的張數、pw_drained＝同一次 on_process 裡被更新的一張取代而直接還回去的、
    // pw_unconsumed＝上一張還沒被 capture 拿走就被新的一張蓋掉的（這兩種都是擷取端沒看到的畫面）。
    std::atomic<std::uint32_t> st_process {0};
    std::atomic<std::uint32_t> st_buffers {0};
    std::atomic<std::uint32_t> st_drained {0};
    std::atomic<std::uint32_t> st_unconsumed {0};
    // §CLIENT-CURSOR（Linux／KWin）：B（metadata 串流）專用。is_meta 的那份 stream_data 才用下面幾項，
    // A 永遠走原本的路徑（image_wanted 恆 true、張數統計算法與以前相同）。
    bool is_meta = false;
    /// 目前這一條的影像是不是「現在要用的」：擷取執行緒依 selector 每圈設定（目前來源或等待中的目標才 true）。
    /// false 時 on_process 只讀游標 meta 就把 buffer 還回去，不設定 frame_ready、不記到達時刻、不叫醒等畫面的那邊。
    std::atomic<bool> image_wanted {true};
    std::atomic<bool> alive {false};        ///< PipeWire 狀態到過 STREAMING（B 快照的 alive 判準，見 misc.h）
    std::atomic<bool> paused_by_us {false};  ///< 自己 set_active(false) 停的（§CLIENT-CURSOR 換到 B 後停 A）：PAUSED 不算斷線，不寫 stream_dead
    std::atomic<bool> meta_failed {false};  ///< B 到過 ERROR／UNCONNECTED（開 B 時等它活過來的時候判失敗用）
    kwin_cursor_stream::merger_t cursor_merger;  ///< 只在 PipeWire 執行緒碰（on_process 合併、發布快照同一條執行緒）
    // 發布快照時的座標（set_meta_geometry 寫，開 B 後到 destroy_meta_stream 為止不變；只在 meta 那份有意義）
    int snap_offset_x = 0;
    int snap_offset_y = 0;
    int snap_display_w = 0;
    int snap_display_h = 0;
    int snap_env_w = 0;
    int snap_env_h = 0;
    bool snap_sole_output = false;

    stream_data_t():
        front_buffer(&buffer_a),
        back_buffer(&buffer_b) {}
  };

  struct dmabuf_format_info_t {
    int32_t format;
    uint64_t *modifiers;
    int n_modifiers;
  };

  class dbus_t {
  public:
    ~dbus_t() noexcept {
      try {
        close_current_session();
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Standard exception caught in ~dbus_t: "sv << e.what();
      } catch (...) {
        BOOST_LOG(error) << "Unknown exception caught in ~dbus_t"sv;
      }

      if (screencast_proxy) {
        g_clear_object(&screencast_proxy);
      }
      if (remote_desktop_proxy) {
        g_clear_object(&remote_desktop_proxy);
      }
      if (conn) {
        g_clear_object(&conn);
      }
    }

    int init() {
      restore_token_t::load();

      conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
      if (!conn) {
        return -1;
      }
      remote_desktop_proxy = g_dbus_proxy_new_sync(conn, G_DBUS_PROXY_FLAGS_NONE, nullptr, PORTAL_NAME, PORTAL_PATH, REMOTE_DESKTOP_IFACE, nullptr, nullptr);
      if (!remote_desktop_proxy) {
        return -1;
      }
      screencast_proxy = g_dbus_proxy_new_sync(conn, G_DBUS_PROXY_FLAGS_NONE, nullptr, PORTAL_NAME, PORTAL_PATH, SCREENCAST_IFACE, nullptr, nullptr);
      if (!screencast_proxy) {
        return -1;
      }

      return 0;
    }

    bool finalize_portal_security() {
#if !defined(__FreeBSD__)
      BOOST_LOG(debug) << "Finalizing Portal security: dropping capabilities and resetting dumpable"sv;

      cap_t caps = cap_get_proc();
      if (!caps) {
        BOOST_LOG(error) << "Failed to get process capabilities"sv;
        return false;
      }

      std::array<cap_value_t, 2> effective_list {CAP_SYS_ADMIN, CAP_SYS_NICE};
      std::array<cap_value_t, 2> permitted_list {CAP_SYS_ADMIN, CAP_SYS_NICE};

      // §REVIEW-1215 R008：cap_set_flag／cap_set_proc 失敗時原本照樣設定 PR_SET_DUMPABLE=1 繼續執行；
      // 改成回報失敗並中止 portal 初始化。
      if (cap_set_flag(caps, CAP_EFFECTIVE, effective_list.size(), effective_list.data(), CAP_CLEAR) != 0 ||
          cap_set_flag(caps, CAP_PERMITTED, permitted_list.size(), permitted_list.data(), CAP_CLEAR) != 0) {
        BOOST_LOG(error) << "Failed to prepare capability changes: "sv << std::strerror(errno);
        cap_free(caps);
        return false;
      }

      if (cap_set_proc(caps) != 0) {
        BOOST_LOG(error) << "Failed to prune capabilities: "sv << std::strerror(errno);
        cap_free(caps);
        return false;
      }
      cap_free(caps);

  #ifdef SUNSHINE_BUILD_DRM
      // §DRM-BROKER：走 portal 就用不到 KMS。偵測擷取來源時通常已經結束它，這裡再確認一次。
      // 小行程有自己的 PR_SET_DUMPABLE，下面改的只有主行程。
      platf::drm_broker::shutdown("portal capture");
  #endif

      // Reset dumpable AFTER the caps have been pruned to ensure the Portal can
      // access /proc/pid/root.
      if (prctl(PR_SET_DUMPABLE, 1) != 0) {
        BOOST_LOG(error) << "Failed to set PR_SET_DUMPABLE: "sv << std::strerror(errno);
      }
#endif
      return true;
    }

    int connect_to_portal() {
      private_context_t context;
      g_autoptr(GMainLoop) loop = g_main_loop_new(context.get(), FALSE);
      g_autofree gchar *session_path = nullptr;
      g_autofree gchar *session_token = nullptr;
      create_session_path(conn, nullptr, &session_token);

      // Drop CAP_SYS_ADMIN and set DUMPABLE flag to allow XDG /root access
      // §REVIEW-1215 R008：降權失敗就中止，不可帶著 CAP_SYS_ADMIN 又設成 dumpable 繼續連 portal。
      if (!finalize_portal_security()) {
        BOOST_LOG(error) << "Failed to finalize portal security; aborting portal connection"sv;
        return -1;
      }

      // Try combined RemoteDesktop + ScreenCast session first
      bool use_screencast_only = !try_remote_desktop_session(loop, &session_path, session_token);

      // Fall back to ScreenCast-only if RemoteDesktop failed
      if (use_screencast_only && try_screencast_only_session(loop, &session_path) < 0) {
        return -1;
      }

      if (start_portal_session(loop, session_path, pipewire_node, width, height, use_screencast_only) < 0) {
        return -1;
      }

      if (open_pipewire_remote(session_path, pipewire_fd) < 0) {
        return -1;
      }

      return 0;
    }

    // Try to create a combined RemoteDesktop + ScreenCast session
    // Returns true on success, false if should fall back to ScreenCast-only
    bool try_remote_desktop_session(GMainLoop *loop, gchar **session_path, const gchar *session_token) {
      if (create_portal_session(loop, session_path, session_token, false) < 0) {
        return false;
      }

      if (select_remote_desktop_devices(loop, *session_path) < 0) {
        BOOST_LOG(warning) << "RemoteDesktop.SelectDevices failed, falling back to ScreenCast-only mode"sv;
        // §REVIEW-1215 R008：退回 ScreenCast-only 前先關閉已建立的 RemoteDesktop session，
        // 否則新的 session 會覆寫 session_handle，舊 session 留在 portal 直到行程結束。
        close_current_session();
        g_free(*session_path);
        *session_path = nullptr;
        return false;
      }

      if (select_screencast_sources(loop, *session_path, false) < 0) {
        BOOST_LOG(warning) << "ScreenCast.SelectSources failed with RemoteDesktop session, trying ScreenCast-only mode"sv;
        // §REVIEW-1215 R008：同上，先關閉舊 session 再退回 ScreenCast-only。
        close_current_session();
        g_free(*session_path);
        *session_path = nullptr;
        return false;
      }

      return true;
    }

    // Create a ScreenCast-only session
    int try_screencast_only_session(GMainLoop *loop, gchar **session_path) {
      g_autofree gchar *new_session_token = nullptr;
      create_session_path(conn, nullptr, &new_session_token);
      if (create_portal_session(loop, session_path, new_session_token, true) < 0) {
        return -1;
      }
      if (select_screencast_sources(loop, *session_path, true) < 0) {
        g_free(*session_path);
        *session_path = nullptr;
        return -1;
      }
      return 0;
    }

    int pipewire_fd;
    int pipewire_node;
    int width;
    int height;

  private:
    GDBusConnection *conn;
    GDBusProxy *screencast_proxy;
    GDBusProxy *remote_desktop_proxy;
    std::string session_handle;

    int create_portal_session(GMainLoop *loop, gchar **session_path_out, const gchar *session_token, bool use_screencast) {
      GDBusProxy *proxy = use_screencast ? screencast_proxy : remote_desktop_proxy;
      const char *session_type = use_screencast ? "ScreenCast" : "RemoteDesktop";

      dbus_response_t response;
      g_autofree gchar *request_token = nullptr;
      dbus_response_prepare(&response, loop, conn, &request_token);

      GVariantBuilder builder;
      g_variant_builder_init(&builder, G_VARIANT_TYPE("(a{sv})"));
      g_variant_builder_open(&builder, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&builder, "{sv}", "handle_token", g_variant_new_string(request_token));
      g_variant_builder_add(&builder, "{sv}", "session_handle_token", g_variant_new_string(session_token));
      g_variant_builder_close(&builder);

      g_autoptr(GError) err = nullptr;
      g_autoptr(GVariant) reply = g_dbus_proxy_call_sync(proxy, "CreateSession", g_variant_builder_end(&builder), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);

      if (err) {
        BOOST_LOG(error) << "Could not create "sv << session_type << " session: "sv << err->message;
        return -1;
      }

      dbus_response_follow_handle(&response, reply);

      g_autoptr(GVariant) create_response = dbus_response_wait(&response);

      if (!create_response) {
        BOOST_LOG(error) << session_type << " CreateSession: no response received"sv;
        return -1;
      }

      guint32 response_code;
      g_autoptr(GVariant) results = nullptr;
      g_variant_get(create_response, "(u@a{sv})", &response_code, &results);

      BOOST_LOG(debug) << session_type << " CreateSession response_code: "sv << response_code;

      if (response_code != 0) {
        BOOST_LOG(error) << session_type << " CreateSession failed with response code: "sv << response_code;
        if (response_code == 1) {
          user_cancel_t::note("CreateSession");
        }
        return -1;
      }

      g_autoptr(GVariant) session_handle_v = g_variant_lookup_value(results, "session_handle", nullptr);
      if (!session_handle_v) {
        BOOST_LOG(error) << session_type << " CreateSession: session_handle not found in response"sv;
        return -1;
      }

      if (g_variant_is_of_type(session_handle_v, G_VARIANT_TYPE_VARIANT)) {
        g_autoptr(GVariant) inner = g_variant_get_variant(session_handle_v);
        *session_path_out = g_strdup(g_variant_get_string(inner, nullptr));
      } else {
        *session_path_out = g_strdup(g_variant_get_string(session_handle_v, nullptr));
      }

      BOOST_LOG(debug) << session_type << " CreateSession: got session handle: "sv << *session_path_out;
      // Save it for the destructor to use during cleanup
      if (!session_handle.empty() && session_handle != *session_path_out) {
        close_current_session();
      }
      this->session_handle = *session_path_out;
      return 0;
    }

    void close_current_session() {
      if (!conn || session_handle.empty()) {
        return;
      }
      g_autoptr(GError) err = nullptr;
      // This is a blocking C call; it won't throw, but we wrap for safety
      g_dbus_connection_call_sync(
        conn,
        "org.freedesktop.portal.Desktop",
        session_handle.c_str(),
        "org.freedesktop.portal.Session",
        "Close",
        nullptr,
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        nullptr,
        &err
      );

      if (err) {
        BOOST_LOG(warning) << "Failed to explicitly close portal session: "sv << err->message;
      } else {
        BOOST_LOG(debug) << "Explicitly closed portal session: "sv << session_handle;
      }
      session_handle.clear();
    }

    int select_remote_desktop_devices(GMainLoop *loop, const gchar *session_path) {
      dbus_response_t response;
      g_autofree gchar *request_token = nullptr;
      dbus_response_prepare(&response, loop, conn, &request_token);

      GVariantBuilder builder;
      g_variant_builder_init(&builder, G_VARIANT_TYPE("(oa{sv})"));
      g_variant_builder_add(&builder, "o", session_path);
      g_variant_builder_open(&builder, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&builder, "{sv}", "handle_token", g_variant_new_string(request_token));
      g_variant_builder_add(&builder, "{sv}", "types", g_variant_new_uint32(TYPE_KEYBOARD | TYPE_POINTER | TYPE_TOUCHSCREEN));
      g_variant_builder_add(&builder, "{sv}", "persist_mode", g_variant_new_uint32(PERSIST_UNTIL_REVOKED));
      if (!restore_token_t::empty()) {
        g_variant_builder_add(&builder, "{sv}", "restore_token", g_variant_new_string(restore_token_t::get().c_str()));
      }
      g_variant_builder_close(&builder);

      g_autoptr(GError) err = nullptr;
      g_autoptr(GVariant) reply = g_dbus_proxy_call_sync(remote_desktop_proxy, "SelectDevices", g_variant_builder_end(&builder), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);

      if (err) {
        BOOST_LOG(error) << "Could not select devices: "sv << err->message;
        return -1;
      }

      dbus_response_follow_handle(&response, reply);

      g_autoptr(GVariant) devices_response = dbus_response_wait(&response);

      if (!devices_response) {
        BOOST_LOG(error) << "SelectDevices: no response received"sv;
        return -1;
      }

      guint32 response_code;
      g_variant_get(devices_response, "(u@a{sv})", &response_code, nullptr);
      BOOST_LOG(debug) << "SelectDevices response_code: "sv << response_code;

      if (response_code != 0) {
        BOOST_LOG(error) << "SelectDevices failed with response code: "sv << response_code;
        if (response_code == 1) {
          user_cancel_t::note("SelectDevices");
        }
        return -1;
      }

      return 0;
    }

    int select_screencast_sources(GMainLoop *loop, const gchar *session_path, bool persist) {
      dbus_response_t response;
      g_autofree gchar *request_token = nullptr;
      dbus_response_prepare(&response, loop, conn, &request_token);

      GVariantBuilder builder;
      g_variant_builder_init(&builder, G_VARIANT_TYPE("(oa{sv})"));
      g_variant_builder_add(&builder, "o", session_path);
      g_variant_builder_open(&builder, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&builder, "{sv}", "handle_token", g_variant_new_string(request_token));
      g_variant_builder_add(&builder, "{sv}", "types", g_variant_new_uint32(SOURCE_TYPE_MONITOR));
      g_variant_builder_add(&builder, "{sv}", "cursor_mode", g_variant_new_uint32(CURSOR_MODE_EMBEDDED));
      if (persist) {
        g_variant_builder_add(&builder, "{sv}", "persist_mode", g_variant_new_uint32(PERSIST_UNTIL_REVOKED));
        if (!restore_token_t::empty()) {
          g_variant_builder_add(&builder, "{sv}", "restore_token", g_variant_new_string(restore_token_t::get().c_str()));
        }
      }
      g_variant_builder_close(&builder);

      g_autoptr(GError) err = nullptr;
      g_autoptr(GVariant) reply = g_dbus_proxy_call_sync(screencast_proxy, "SelectSources", g_variant_builder_end(&builder), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
      if (err) {
        BOOST_LOG(error) << "Could not select sources: "sv << err->message;
        return -1;
      }

      dbus_response_follow_handle(&response, reply);

      g_autoptr(GVariant) sources_response = dbus_response_wait(&response);

      if (!sources_response) {
        BOOST_LOG(error) << "SelectSources: no response received"sv;
        return -1;
      }

      guint32 response_code;
      g_variant_get(sources_response, "(u@a{sv})", &response_code, nullptr);
      BOOST_LOG(debug) << "SelectSources response_code: "sv << response_code;

      if (response_code != 0) {
        BOOST_LOG(error) << "SelectSources failed with response code: "sv << response_code;
        if (response_code == 1) {
          user_cancel_t::note("SelectSources");
        }
        return -1;
      }

      return 0;
    }

    int start_portal_session(GMainLoop *loop, const gchar *session_path, int &out_pipewire_node, int &out_width, int &out_height, bool use_screencast) {
      GDBusProxy *proxy = use_screencast ? screencast_proxy : remote_desktop_proxy;
      const char *session_type = use_screencast ? "ScreenCast" : "RemoteDesktop";

      dbus_response_t response;
      g_autofree gchar *request_token = nullptr;
      dbus_response_prepare(&response, loop, conn, &request_token);

      GVariantBuilder builder;
      g_variant_builder_init(&builder, G_VARIANT_TYPE("(osa{sv})"));
      g_variant_builder_add(&builder, "o", session_path);
      g_variant_builder_add(&builder, "s", "");  // parent_window
      g_variant_builder_open(&builder, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&builder, "{sv}", "handle_token", g_variant_new_string(request_token));
      g_variant_builder_close(&builder);

      g_autoptr(GError) err = nullptr;
      g_autoptr(GVariant) reply = g_dbus_proxy_call_sync(proxy, "Start", g_variant_builder_end(&builder), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
      if (err) {
        BOOST_LOG(error) << "Could not start "sv << session_type << " session: "sv << err->message;
        return -1;
      }

      dbus_response_follow_handle(&response, reply);

      g_autoptr(GVariant) start_response = dbus_response_wait(&response);

      if (!start_response) {
        BOOST_LOG(error) << session_type << " Start: no response received"sv;
        return -1;
      }

      guint32 response_code;
      g_autoptr(GVariant) dict = nullptr;
      g_autoptr(GVariant) streams = nullptr;
      g_variant_get(start_response, "(u@a{sv})", &response_code, &dict);

      BOOST_LOG(debug) << session_type << " Start response_code: "sv << response_code;

      if (response_code != 0) {
        BOOST_LOG(error) << session_type << " Start failed with response code: "sv << response_code;
        if (response_code == 1) {
          user_cancel_t::note("Start");
        }
        return -1;
      }

      streams = g_variant_lookup_value(dict, "streams", G_VARIANT_TYPE("a(ua{sv})"));
      if (!streams) {
        BOOST_LOG(error) << session_type << " Start: no streams in response"sv;
        return -1;
      }
      user_cancel_t::clear();

      if (const gchar *new_token = nullptr; g_variant_lookup(dict, "restore_token", "s", &new_token) && new_token && new_token[0] != '\0' && restore_token_t::get() != new_token) {
        restore_token_t::set(new_token);
        restore_token_t::save();
      }

      GVariantIter iter;
      g_variant_iter_init(&iter, streams);
      bool found_stream = false;
      while (true) {
        guint32 node = 0;
        // §REVIEW-1215 R008：value 要在每次迭代各自持有，否則 @a{sv} 覆寫上一筆時會洩漏前一個 variant。
        g_autoptr(GVariant) value = nullptr;
        if (!g_variant_iter_next(&iter, "(u@a{sv})", &node, &value)) {
          break;
        }
        found_stream = true;
        int stream_width = 0;
        int stream_height = 0;
        // §REVIEW-1215 R008：streams 是空的才算失敗（見迴圈後）。size 是選填屬性，缺了或不合理時照原本留 0，
        // 實際尺寸由 PipeWire 協商出來的格式接手；在這裡擋掉會讓不回報 size 的 portal 後端完全不能擷取。
        if (!value || !g_variant_lookup(value, "size", "(ii)", &stream_width, &stream_height) || stream_width <= 0 || stream_height <= 0) {
          BOOST_LOG(warning) << session_type << " Start: stream reports no valid size - leaving it to the negotiated format"sv;
          stream_width = 0;
          stream_height = 0;
        }
        out_pipewire_node = static_cast<int>(node);
        out_width = stream_width;
        out_height = stream_height;
      }
      // §REVIEW-1223 U1（上游 Sunshine 85253dff）：不修——上游在這裡清掉存檔的授權再重新詢問。主機常常無人在場，桌面暫時沒有螢幕時
      // 也可能走到這裡，清掉之後要有人到主機前按同意才接得回去；維持失敗後重試，授權真的失效時由使用者重新選一次
      if (!found_stream) {
        BOOST_LOG(error) << session_type << " Start: streams list is empty"sv;
        return -1;
      }

      return 0;
    }

    int open_pipewire_remote(const gchar *session_path, int &fd) {
      fd = -1;
      g_autoptr(GUnixFDList) fd_list = nullptr;
      g_autoptr(GVariant) msg = g_variant_ref_sink(g_variant_new("(oa{sv})", session_path, nullptr));

      g_autoptr(GError) err = nullptr;
      g_autoptr(GVariant) reply = g_dbus_proxy_call_with_unix_fd_list_sync(screencast_proxy, "OpenPipeWireRemote", msg, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &fd_list, nullptr, &err);
      if (err || reply == nullptr) {
        BOOST_LOG(error) << "Could not open pipewire remote: "sv << (err ? err->message : "no reply");
        return -1;
      }

      if (!g_variant_is_of_type(reply, G_VARIANT_TYPE("(h)"))) {
        BOOST_LOG(error) << "Could not open pipewire remote: unexpected reply type"sv;
        return -1;
      }
      int fd_handle = -1;
      g_variant_get(reply, "(h)", &fd_handle);
      if (!fd_list) {
        BOOST_LOG(error) << "Could not open pipewire remote: no fd list in reply"sv;
        return -1;
      }
      // §REVIEW-1215 R008：g_unix_fd_list_get() 失敗會回 -1，原本沒檢查就回報成功，之後 fcntl 才以 EBADF 失敗。
      g_autoptr(GError) fd_err = nullptr;
      int new_fd = g_unix_fd_list_get(fd_list, fd_handle, &fd_err);
      if (new_fd < 0) {
        BOOST_LOG(error) << "Could not get pipewire remote FD: "sv << (fd_err ? fd_err->message : std::strerror(errno));
        return -1;
      }
      fd = new_fd;
      return 0;
    }

    static void on_response_received_cb([[maybe_unused]] GDBusConnection *connection, [[maybe_unused]] const gchar *sender_name, [[maybe_unused]] const gchar *object_path, [[maybe_unused]] const gchar *interface_name, [[maybe_unused]] const gchar *signal_name, GVariant *parameters, gpointer user_data) {
      auto *response = static_cast<dbus_response_t *>(user_data);
      if (response->response == nullptr) {
        response->response = g_variant_ref_sink(parameters);
      }
      g_main_loop_quit(response->loop);
    }

    static gchar *get_sender_string(GDBusConnection *conn) {
      gchar *sender = g_strdup(g_dbus_connection_get_unique_name(conn) + 1);
      gchar *dot;
      while ((dot = strstr(sender, ".")) != nullptr) {
        *dot = '_';
      }
      return sender;
    }

    static void create_request_path(GDBusConnection *conn, gchar **out_path, gchar **out_token) {
      static uint32_t request_count = 0;

      request_count++;

      if (out_token) {
        *out_token = g_strdup_printf("Sunshine%u", request_count);
      }
      if (out_path) {
        g_autofree gchar *sender = get_sender_string(conn);
        *out_path = g_strdup(std::format("{}{}{}{}", REQUEST_PREFIX, sender, "/Sunshine", request_count).c_str());
      }
    }

    static void create_session_path(GDBusConnection *conn, gchar **out_path, gchar **out_token) {
      static uint32_t session_count = 0;

      session_count++;

      if (out_token) {
        *out_token = g_strdup_printf("Sunshine%u", session_count);
      }

      if (out_path) {
        g_autofree gchar *sender = get_sender_string(conn);
        *out_path = g_strdup(std::format("{}{}{}{}", SESSION_PREFIX, sender, "/Sunshine", session_count).c_str());
      }
    }

    static void dbus_response_init(struct dbus_response_t *response, GMainLoop *loop, GDBusConnection *conn, const char *request_path) {
      response->loop = loop;
      response->response = nullptr;
      response->conn = conn;
      response->request_path = request_path;
      response->subscription_id = g_dbus_connection_signal_subscribe(conn, PORTAL_NAME, REQUEST_IFACE, "Response", request_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_response_received_cb, response, nullptr);
      // §REVIEW-1215 R008：不修——Response 要等使用者在桌面的授權對話框上按下去，加逾時會在使用者不在時判定失敗、對話框還留在畫面上，下一次又跳一個。
    }

    // §REVIEW-1223 U1（上游 Sunshine 010f9564）：送出請求之前就先訂閱 Response。portal 可能在回覆呼叫之後不到 1 毫秒就送出
    // Response，等回覆到了才訂閱會漏掉它，而這裡的等待沒有逾時，就一直等下去。路徑可以由 handle_token 先算出來
    // （org.freedesktop.portal.Request 的規定）。
    static void dbus_response_prepare(dbus_response_t *response, GMainLoop *loop, GDBusConnection *conn, gchar **out_token) {
      g_autofree gchar *request_path = nullptr;
      create_request_path(conn, &request_path, out_token);
      dbus_response_init(response, loop, conn, request_path);
    }

    // portal 回的路徑和先算的不同時（xdg-desktop-portal 0.9 以前不照 handle_token 命名）改訂閱它回的那一個，行為同以前
    static void dbus_response_follow_handle(dbus_response_t *response, GVariant *reply) {
      const gchar *request_path = nullptr;
      g_variant_get(reply, "(&o)", &request_path);
      if (response->request_path != request_path) {
        g_dbus_connection_signal_unsubscribe(response->conn, response->subscription_id);
        dbus_response_init(response, response->loop, response->conn, request_path);
      }
    }

    static GVariant *dbus_response_wait(struct dbus_response_t *response) {
      g_main_loop_run(response->loop);
      // §REVIEW-1215 R008：等待結束（成功、逾時或失敗）都要取消訊號訂閱，否則 callback 的 user_data 會指向已離開作用域的堆疊物件。
      if (response->subscription_id != 0 && response->conn != nullptr) {
        g_dbus_connection_signal_unsubscribe(response->conn, response->subscription_id);
        response->subscription_id = 0;
      }
      return response->response;
    }
  };

  /**
   * @brief Singleton cache for portal session data.
   *
   * This prevents creating multiple portal sessions during encoder probing,
   * which would show multiple screen recording indicators in the system tray.
   */
  class session_cache_t {
  public:
    static session_cache_t &instance();

    /**
     * @brief Get or create a portal session.
     *
     * If a cached session exists and is valid, returns the cached data.
     * Otherwise, creates a new session and caches it.
     *
     * @return 0 on success, -1 on failure
     */
    int get_or_create_session(int &pipewire_fd, int &pipewire_node, int &width, int &height) {
      std::scoped_lock lock(mutex_);

      if (valid_) {
        // Return cached session data
        pipewire_fd = fcntl(pipewire_fd_, F_DUPFD_CLOEXEC, 0);
        if (pipewire_fd < 0) {
          BOOST_LOG(error) << "Failed to duplicate cached pipewire FD: "sv << std::strerror(errno);
          return -1;
        }
        pipewire_node = pipewire_node_;
        width = width_;
        height = height_;
        BOOST_LOG(debug) << "Reusing cached portal session"sv;
        return 0;
      }

      // Create new session
      if (user_cancel_t::blocked()) {
        return -1;
      }
      dbus_ = std::make_unique<dbus_t>();
      if (dbus_->init() < 0) {
        return -1;
      }
      if (dbus_->connect_to_portal() < 0) {
        dbus_.reset();
        return -1;
      }

      // Cache the session data
      pipewire_fd_ = dbus_->pipewire_fd;
      pipewire_node_ = dbus_->pipewire_node;
      width_ = dbus_->width;
      height_ = dbus_->height;
      valid_ = true;

      // Return to caller (duplicate FD so each caller has their own)
      pipewire_fd = fcntl(pipewire_fd_, F_DUPFD_CLOEXEC, 0);
      if (pipewire_fd < 0) {
        BOOST_LOG(error) << "Failed to duplicate new pipewire FD: "sv << std::strerror(errno);
        return -1;
      }
      pipewire_node = pipewire_node_;
      width = width_;
      height = height_;

      BOOST_LOG(debug) << "Created new portal session (cached)"sv;
      return 0;
    }

    /**
     * @brief Invalidate the cached session.
     *
     * Call this when the session becomes invalid (e.g., on error).
     */
    void invalidate() noexcept {
      try {
        std::scoped_lock lock(mutex_);
        if (valid_) {
          BOOST_LOG(debug) << "Invalidating cached portal session"sv;
          if (pipewire_fd_ >= 0) {
            close(pipewire_fd_);
            pipewire_fd_ = -1;
          }

          dbus_.reset();

          valid_ = false;
        }
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Exception during session invalidation: "sv << e.what();
      } catch (...) {
        BOOST_LOG(error) << "Unknown error during session invalidation"sv;
      }
    }

    bool is_maxframerate_failed() const {
      return maxframerate_failed_;
    }

    void set_maxframerate_failed() {
      maxframerate_failed_ = true;
    }

  private:
    session_cache_t() = default;

    ~session_cache_t() {
      if (pipewire_fd_ >= 0) {
        close(pipewire_fd_);
      }
    }

    // Prevent copying
    session_cache_t(const session_cache_t &) = delete;
    session_cache_t &operator=(const session_cache_t &) = delete;

    std::mutex mutex_;
    std::unique_ptr<dbus_t> dbus_;
    int pipewire_fd_ = -1;
    int pipewire_node_ = 0;
    int width_ = 0;
    int height_ = 0;
    bool valid_ = false;
    bool maxframerate_failed_ = false;
  };

  session_cache_t &session_cache_t::instance() {
    alignas(session_cache_t) static std::array<std::byte, sizeof(session_cache_t)> storage;
    static auto instance_ = new (storage.data()) session_cache_t();
    return *instance_;
  }

  class pipewire_t {
  public:
    pipewire_t():
        loop(pw_thread_loop_new("Pipewire thread", nullptr)) {
      meta_data.is_meta = true;  // §CLIENT-CURSOR：第二條是 metadata 串流 B
      pw_thread_loop_start(loop);
    }

    ~pipewire_t() {
      if (loop) {
        pw_thread_loop_stop(loop);
      }
      cleanup_stream();

      pw_thread_loop_lock(loop);

      if (core) {
        pw_core_disconnect(core);
        core = nullptr;
      }
      if (context) {
        pw_context_destroy(context);
        context = nullptr;
      }

      pw_thread_loop_unlock(loop);

      if (fd >= 0) {
        close(fd);
      }
      pw_thread_loop_destroy(loop);
    }

    std::mutex &frame_mutex() {
      return stream_data.frame_mutex;
    }

    std::condition_variable &frame_cv() {
      return stream_data.frame_cv;
    }

    bool is_frame_ready() const {
      return stream_data.frame_ready;
    }

    void set_frame_ready(bool ready) {
      stream_data.frame_ready = ready;
    }

    // §CLIENT-CURSOR：A/B 兩條各看各的（meta=true 看 B）。原本上面四個是 A 的別名，行為不變。
    std::mutex &frame_mutex_for(bool meta) {
      return meta ? meta_data.frame_mutex : stream_data.frame_mutex;
    }

    std::condition_variable &frame_cv_for(bool meta) {
      return meta ? meta_data.frame_cv : stream_data.frame_cv;
    }

    bool is_frame_ready_for(bool meta) const {
      return meta ? meta_data.frame_ready : stream_data.frame_ready;
    }

    void set_frame_ready_for(bool meta, bool ready) {
      if (meta) {
        meta_data.frame_ready = ready;
      } else {
        stream_data.frame_ready = ready;
      }
    }

    stream_data_t &meta_data_ref() {
      return meta_data;
    }

    stream_data_t &stream_data_ref() {
      return stream_data;
    }

    /// §PORTAL-PACE：重新估合成器的更新週期。hz＝已知的更新率（KWin 虛擬螢幕），不知道給 0。A、B 都重估（換來源時 pacer 不拿舊估計）。
    void reset_arrivals(double hz) {
      {
        std::scoped_lock lock(stream_data.frame_mutex);
        stream_data.arrivals.reset(hz);
      }
      {
        std::scoped_lock lock(meta_data.frame_mutex);
        meta_data.arrivals.reset(hz);
      }
    }

    /// §PORTAL-PACE：合成器的更新週期；0＝不知道或到達時刻不規律。meta＝看 B 那一條（只在 B 是目前來源時用，見任務「張數統計只看目前用的那一條」）。
    std::chrono::nanoseconds refresh_period_for(bool meta) {
      auto &d = meta ? meta_data : stream_data;
      std::scoped_lock lock(d.frame_mutex);
      return d.arrivals.period();
    }

    std::chrono::nanoseconds refresh_period() {
      return refresh_period_for(false);
    }

    /// §SRV-CAP-PORTAL：取走 PipeWire 執行緒的計數並歸零（process, buffers, drained, unconsumed）。
    /// §CLIENT-CURSOR：A＋B 加起來取——B 的 buffer 只有被當成目前影像時才計數（on_process 的門檻），
    /// 所以加總剛好是「目前用的那一條」的張數，不會被 B 的背景 buffer 沖淡。
    std::array<std::uint32_t, 4> take_pw_stats() {
      return {stream_data.st_process.exchange(0, std::memory_order_relaxed) + meta_data.st_process.exchange(0, std::memory_order_relaxed),
              stream_data.st_buffers.exchange(0, std::memory_order_relaxed) + meta_data.st_buffers.exchange(0, std::memory_order_relaxed),
              stream_data.st_drained.exchange(0, std::memory_order_relaxed) + meta_data.st_drained.exchange(0, std::memory_order_relaxed),
              stream_data.st_unconsumed.exchange(0, std::memory_order_relaxed) + meta_data.st_unconsumed.exchange(0, std::memory_order_relaxed)};
    }

    // ---------------- §CLIENT-CURSOR（KWin 虛擬螢幕雙串流 A/B） ----------------

    /// B 的快照座標（發布時填進 kwin_cursor_snapshot_t）：由擷取執行緒在開 B 之前寫好，之後到收尾為止不變，
    /// PipeWire 執行緒讀到的就是這一組。offset/env 從 display 拿（見 misc.cpp 的座標換算說明）。
    void set_meta_geometry(int offset_x, int offset_y, int display_w, int display_h, int env_w, int env_h, bool sole_output) {
      meta_data.snap_offset_x = offset_x;
      meta_data.snap_offset_y = offset_y;
      meta_data.snap_display_w = display_w;
      meta_data.snap_display_h = display_h;
      meta_data.snap_env_w = env_w;
      meta_data.snap_env_h = env_h;
      meta_data.snap_sole_output = sole_output;
    }

    /// B 的 zkde 世代（close 時對照）：存在這一層，收尾在 pw_stream 還給 PipeWire 之後才關 zkde stream（順序：先消費者、後生產者）。
    void set_meta_zkde_generation(std::uint64_t generation) {
      meta_zkde_generation_ = generation;
    }

    bool meta_alive() const {
      return meta_data.alive.load(std::memory_order_relaxed);
    }

    bool meta_failed() const {
      return meta_data.meta_failed.load(std::memory_order_relaxed);
    }

    /// pw_stream_set_active 必須在 thread loop 鎖裡呼叫（PipeWire 回呼自己那條執行緒也在這把鎖裡）。
    void set_stream_active(bool meta, bool active) {
      if (!loop) {
        return;
      }
      pw_thread_loop_lock(loop);
      auto *s = meta ? meta_data.stream : stream_data.stream;
      if (s) {
        (meta ? meta_data : stream_data).paused_by_us.store(!active, std::memory_order_relaxed);
        pw_stream_set_active(s, active);
      }
      pw_thread_loop_unlock(loop);
    }

    /// 擷取執行緒每圈把 selector 的結果同步過來（目前來源或等待中的目標才要影像）。false→true 那一刻清掉舊的 frame_ready，
    ///免得上一段期間留下的旗標被當成新來源的第一張。A 在沒有 B 的場次永遠 true，不會走到清旗標。
    void set_image_wanted(bool meta, bool wanted) {
      auto &d = meta ? meta_data : stream_data;
      if (d.image_wanted.exchange(wanted, std::memory_order_relaxed) == wanted || !wanted) {
        return;
      }
      std::scoped_lock lock(d.frame_mutex);
      d.frame_ready = false;
    }

    /// 只看這一條有沒有影像在等（pending 換來源時觀察目標串流用；frame_mutex 保護，任何執行緒可呼叫）。
    bool frame_ready_for(bool meta) {
      auto &d = meta ? meta_data : stream_data;
      std::scoped_lock lock(d.frame_mutex);
      return d.frame_ready;
    }

    /// 拆掉 B 的 pw_stream 並發布空快照（alive＝false）；zkde 那一條由呼叫端在這裡之後用世代關（見 set_meta_zkde_generation 的說明）。
    void destroy_meta_stream() {
      const std::uint64_t generation = meta_zkde_generation_;
      meta_zkde_generation_ = 0;
      const bool had_meta = meta_data.stream != nullptr;
      if (loop) {
        pw_thread_loop_lock(loop);
        {
          std::scoped_lock lock(meta_data.frame_mutex);
          meta_data.frame_ready = false;
          meta_data.current_buffer = nullptr;
          meta_data.mem_frame = false;
        }
        if (meta_data.stream) {
          pw_stream_destroy(meta_data.stream);
          meta_data.stream = nullptr;
        }
        meta_data.alive.store(false, std::memory_order_relaxed);
        pw_thread_loop_unlock(loop);
      }
      if (had_meta || generation != 0) {
        platf::publish_kwin_cursor_snapshot({});  // B 不在快照就是死的：取樣端走 KMS／unknown，不判過期
      }
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (generation != 0) {
        kwin_vdisplay::close_metadata_stream(generation);
      }
#else
      (void) generation;
#endif
    }

    /// §LINUX-VDISP：KWin 虛擬螢幕的串流不送 maxFramerate（KWin 給的是虛擬螢幕的更新率範圍，和 0/1 的範圍交集是空的，
    /// 第一次協商一定失敗）；更新率由虛擬螢幕的模式決定
    bool omit_max_framerate = false;

    // §REVIEW-1103：回傳是否連上 PipeWire（core 不是 NULL），連不上時呼叫端要讓 display 初始化失敗
    bool init(int stream_fd, int stream_node, std::shared_ptr<shared_state_t> shared_state) {
      fd = stream_fd;
      node = stream_node;
      stream_data.shared = std::move(shared_state);

      pw_thread_loop_lock(loop);

      context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
      if (context) {
        if (fd < 0) {
          // §LINUX-VDISP：KWin 虛擬螢幕的 node 在使用者自己的 PipeWire 上（不是 portal 交來的 fd）
          core = pw_context_connect(context, nullptr, 0);
        } else {
          int connect_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
          if (connect_fd >= 0) {
            core = pw_context_connect_fd(context, connect_fd, nullptr, 0);
          }
        }
        if (core) {
          pw_core_add_listener(core, &core_listener, &core_events, nullptr);
        }
      }

      const bool connected = core != nullptr;
      pw_thread_loop_unlock(loop);
      return connected;
    }

    void cleanup_stream() {
      // §CLIENT-CURSOR：B 先收（先發布空快照、關 zkde 在 destroy_meta_stream 裡做鎖外的那段），
      // 再收 A——順序照 A 原本「frame_mutex 停 fill_img → thread loop 鎖裡 pw_stream_destroy」，
      // 兩條串流的收尾不交錯（PipeWire 回呼只在 thread loop 鎖裡跑，銷毀期間不會再進 on_process）。
      destroy_meta_stream();
      if (loop && stream_data.stream) {
        pw_thread_loop_lock(loop);

        // 1. Lock the frame mutex to stop fill_img
        {
          std::scoped_lock lock(stream_data.frame_mutex);
          stream_data.frame_ready = false;
          stream_data.current_buffer = nullptr;
          stream_data.mem_frame = false;  // §REVIEW-1103
        }

        if (stream_data.stream) {
          pw_stream_destroy(stream_data.stream);
          stream_data.stream = nullptr;
        }

        pw_thread_loop_unlock(loop);
      }
      session_cache_t::instance().invalidate();
    }

    /// A（原本那條 embedded）：行為與以前逐字相同，只是改呼叫共用的 ensure_stream_for。
    void ensure_stream(const platf::mem_type_e mem_type, const uint32_t width, const uint32_t height, const uint32_t refresh_rate, const struct dmabuf_format_info_t *dmabuf_infos, const int n_dmabuf_infos, const bool display_is_nvidia) {
      (void) ensure_stream_for(stream_data, node, mem_type, width, height, refresh_rate, dmabuf_infos, n_dmabuf_infos, display_is_nvidia);
    }

    /// B（metadata）：跟 A 同一套格式協商（同一台輸出、同一批格式），只是 target 是 B 的 node、
    /// listener 綁在 meta_data 上（SPA_META_Cursor 的宣告在 on_param_changed 的 ack 裡，只加在 B）。
    bool ensure_meta_stream(const int target_node, const platf::mem_type_e mem_type, const uint32_t width, const uint32_t height, const uint32_t refresh_rate, const struct dmabuf_format_info_t *dmabuf_infos, const int n_dmabuf_infos, const bool display_is_nvidia) {
      return ensure_stream_for(meta_data, target_node, mem_type, width, height, refresh_rate, dmabuf_infos, n_dmabuf_infos, display_is_nvidia);
    }

    bool ensure_stream_for(stream_data_t &d, const int target_node, const platf::mem_type_e mem_type, const uint32_t width, const uint32_t height, const uint32_t refresh_rate, const struct dmabuf_format_info_t *dmabuf_infos, const int n_dmabuf_infos, const bool display_is_nvidia) {
      int connect_rc = -1;
      pw_thread_loop_lock(loop);
      const bool existed = d.stream != nullptr;  // 之前建過：這次沒 connect 但串流在，回 true（呼叫端在 capture() 重 ensure 時靠這個）
      // §REVIEW-1103：PipeWire 連不上時 core 是 NULL，pw_stream_new(NULL) 會崩潰；不建串流，capture 會等到逾時
      if (!d.stream && !core) {
        BOOST_LOG(error) << "PipeWire core is not connected; cannot create capture stream"sv;
      } else if (!d.stream) {
        struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", nullptr);

        d.pool_buffers = 0;
        d.stream = pw_stream_new(core, "Sunshine Video Capture", props);
        pw_stream_add_listener(d.stream, &d.stream_listener, &stream_events, &d);

        std::array<uint8_t, SPA_POD_BUFFER_SIZE> buffer;
        struct spa_pod_builder pod_builder = SPA_POD_BUILDER_INIT(buffer.data(), buffer.size());

        int n_params = 0;
        std::array<const struct spa_pod *, MAX_PARAMS> params;

        // Add preferred parameters for DMA-BUF with modifiers
        // Use DMA-BUF for VAAPI, Vulkan encode, or CUDA when the display GPU is NVIDIA.
        // When the compositor runs on another GPU, its DMA-BUFs cannot be imported into CUDA,
        // so we fall back to memory buffers in that case.
        // NVENC 的 mem_type 仍是 cuda，但沒編 SUNSHINE_BUILD_CUDA 時編碼端是軟體 sws，只讀 img->data。
        // 這時若協商成 DMA-BUF，data 是空的，sws_scale_frame 回 EINVAL，整路沒有畫面。
        bool cuda_can_import = false;
#ifdef SUNSHINE_BUILD_CUDA
        cuda_can_import = mem_type == platf::mem_type_e::cuda && display_is_nvidia;
#endif
        bool use_dmabuf = n_dmabuf_infos > 0 && (mem_type == platf::mem_type_e::vaapi ||
                                                 mem_type == platf::mem_type_e::vulkan ||
                                                 cuda_can_import);
        if (use_dmabuf) {
          for (int i = 0; i < n_dmabuf_infos; i++) {
            auto format_param = build_format_parameter(&pod_builder, width, height, refresh_rate, dmabuf_infos[i].format, dmabuf_infos[i].modifiers, dmabuf_infos[i].n_modifiers, !omit_max_framerate);
            params[n_params] = format_param;
            n_params++;
          }
        }

        // Add fallback for memptr
        for (const auto &fmt : format_map) {
          if (fmt.fourcc == 0) {
            break;
          }
          auto format_param = build_format_parameter(&pod_builder, width, height, refresh_rate, fmt.pw_format, nullptr, 0, !omit_max_framerate);
          params[n_params] = format_param;
          n_params++;
        }

        connect_rc = pw_stream_connect(d.stream, PW_DIRECTION_INPUT, target_node, (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params.data(), n_params);
      }
      pw_thread_loop_unlock(loop);
      return (existed || connect_rc == 0) && d.stream != nullptr;
    }

    static void close_img_fds(egl::img_descriptor_t *img_descriptor) {
      for (int &fd : img_descriptor->sd.fds) {
        if (fd >= 0) {
          close(fd);
          fd = -1;
        }
      }
    }

    static void fill_img_metadata(egl::img_descriptor_t *img_descriptor, struct spa_buffer *buf) {
      struct spa_meta_header *h = static_cast<struct spa_meta_header *>(
        spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h))
      );
      if (h) {
        img_descriptor->seq = h->seq;
        img_descriptor->pts = h->pts;
      }

      if (buf->n_datas > 0) {
        img_descriptor->pw_flags = buf->datas[0].chunk->flags;
      }

      struct spa_meta_region *damage = static_cast<struct spa_meta_region *>(
        spa_buffer_find_meta_data(buf, SPA_META_VideoDamage, sizeof(*damage))
      );
      // §REVIEW-1215 R008：保留三態：有 metadata 且 region 為空設 false、有 damage 設 true、沒有 metadata 才 nullopt。
      if (damage) {
        img_descriptor->pw_damage = damage->region.size.width > 0 && damage->region.size.height > 0;
      } else {
        img_descriptor->pw_damage = std::nullopt;
      }
    }

    static void fill_img_dmabuf(egl::img_descriptor_t *img_descriptor, struct spa_buffer *buf, const stream_data_t &d) {
      img_descriptor->sd.width = d.format.info.raw.size.width;
      img_descriptor->sd.height = d.format.info.raw.size.height;
      img_descriptor->sd.modifier = d.format.info.raw.modifier;
      img_descriptor->sd.fourcc = d.drm_format;
      for (int i = 0; i < MIN(buf->n_datas, 4); i++) {
        img_descriptor->sd.fds[i] = (buf->datas[i].fd >= 0) ? fcntl(buf->datas[i].fd, F_DUPFD_CLOEXEC, 0) : -1;
        img_descriptor->sd.pitches[i] = buf->datas[i].chunk->stride;
        img_descriptor->sd.offsets[i] = buf->datas[i].chunk->offset;
      }
    }

    /// A（原本）：fill_img_for(stream_data)；B 是目前來源時呼叫端改用 fill_img_for(meta_data)，
    /// 兩條的格式／緩衝欄位都在各自 stream_data 裡，複製邏輯共用一份。
    void fill_img(platf::img_t *img) {
      fill_img_for(img, stream_data);
    }

    void fill_img_for(platf::img_t *img, stream_data_t &d) {
      pw_thread_loop_lock(loop);
      std::scoped_lock lock(d.frame_mutex);

      if (d.shared && d.shared->stream_dead.load()) {
        img->data = nullptr;
        close_img_fds(static_cast<egl::img_descriptor_t *>(img));
        pw_thread_loop_unlock(loop);
        return;
      }

      // §REVIEW-1103：MemPtr 幀。原本 img->data 直接指向 front_buffer，PipeWire 執行緒兩幀後就會覆寫它
      // （resize 時還會重新配置而懸空），編碼端慢一點就讀到撕裂或已釋放的畫面；改成複製到這張 img 自己的緩衝。
      // 複製在 frame_mutex 內做，on_process 只在拿鎖時交換前後緩衝，所以 front_buffer 此時不會被寫。
      // §REVIEW-1224 P2-1：影像的時間是「到達的時刻」，不是拿到的時刻，等計時器的那段才算得進主機延遲與 RTP 時間戳。
      // 等到畫面與進來這裡之間可能又到了一張：拿走的就是最新那張，frame_ready 在這裡再清一次，同一張才不會下一輪又拿一次。
      if (d.mem_frame) {
        if (d.mem_size != 0) {
          auto *img_descriptor = static_cast<egl::img_descriptor_t *>(img);
          img_descriptor->frame_timestamp = d.arrived_at;
          d.frame_ready = false;
          if (d.mem_seq) {
            img_descriptor->seq = d.mem_seq;
          }
          if (d.mem_pts) {
            img_descriptor->pts = d.mem_pts;
          }
          img_descriptor->pw_flags = d.mem_flags;
          img_descriptor->pw_damage = d.mem_damage;

          auto &storage = img_storage[img];
          const size_t n = std::min(d.mem_size, d.front_buffer->size());
          if (storage.size() < n) {
            storage.resize(n);
          }
          std::memcpy(storage.data(), d.front_buffer->data(), n);
          img->data = storage.data();
          img->row_pitch = d.local_stride;
          if (d.format.info.raw.size.width > 0 && d.format.info.raw.size.height > 0) {
            img->width = d.format.info.raw.size.width;
            img->height = d.format.info.raw.size.height;
          }
        }
        pw_thread_loop_unlock(loop);
        return;
      }

      if (!d.current_buffer) {
        img->data = nullptr;
        pw_thread_loop_unlock(loop);
        return;
      }

      // DMA-BUF，或留在手上的記憶體緩衝：下一張到之前是我們的，合成器不會寫它；PipeWire 要收回時 on_remove_buffer 會先清掉指標，
      // 而那個回呼跟這裡都拿著 loop 的鎖，所以複製到一半時對映不會消失
      struct spa_buffer *buf = d.current_buffer->buffer;
      if (buf->datas[0].chunk->size != 0) {
        auto *img_descriptor = static_cast<egl::img_descriptor_t *>(img);
        img_descriptor->frame_timestamp = d.arrived_at;
        d.frame_ready = false;
        fill_img_metadata(img_descriptor, buf);
        if (buf->datas[0].type == SPA_DATA_DmaBuf) {
          fill_img_dmabuf(img_descriptor, buf, d);
          // §REVIEW-1203 F1：DMA-BUF 只在 VAAPI／Vulkan／可匯入的 CUDA 時協商，這些編碼端都直接用 fd，不讀 data。
          // 原本 MAP_BUFFERS 對到可讀位址時每一幀都整張複製（從 GPU 映射記憶體讀，很慢）；改成只有平面協力補幀
          // 匯入失敗、要過 CPU 像素（want_cpu_pixels）時才複製。複製要從 chunk->offset 開始。
          img_descriptor->cpu_pixels = img_descriptor->want_cpu_pixels && copy_pixels(img, buf->datas[0]);
          if (d.format.info.raw.size.width > 0 && d.format.info.raw.size.height > 0) {
            img->width = d.format.info.raw.size.width;
            img->height = d.format.info.raw.size.height;
          }
        } else if (copy_pixels(img, buf->datas[0])) {
          if (d.format.info.raw.size.width > 0 && d.format.info.raw.size.height > 0) {
            img->width = d.format.info.raw.size.width;
            img->height = d.format.info.raw.size.height;
          }
        }
      }

      pw_thread_loop_unlock(loop);
    }

  private:
    /// 把一個緩衝的像素整張複製到這張 img 自己的記憶體，data 與 row_pitch 指過去。讀不到（沒有對映、位置超出對映）回 false。
    /// 呼叫端拿著 loop 與 frame_mutex 兩把鎖
    bool copy_pixels(platf::img_t *img, const struct spa_data &d) {
      if (d.data == nullptr) {
        return false;
      }
      const auto range = portal_buffer::readable(d.chunk->offset, d.chunk->size, d.maxsize);
      if (range.size == 0) {
        return false;
      }
      auto &storage = img_storage[img];
      if (storage.size() < range.size) {
        storage.resize(range.size);
      }
      std::memcpy(storage.data(), static_cast<const uint8_t *>(d.data) + range.offset, range.size);
      img->data = storage.data();
      if (d.chunk->stride > 0) {
        img->row_pitch = d.chunk->stride;
      }
      return true;
    }

    struct pw_thread_loop *loop;
    struct pw_context *context = nullptr;  // §REVIEW-1103：原本未初始化，連線失敗時 core 是垃圾值而不是 NULL
    struct pw_core *core = nullptr;
    struct spa_hook core_listener;
    struct stream_data_t stream_data;
    /// §CLIENT-CURSOR：B（metadata 串流）的 stream_data 與發布快照用的座標（set_meta_geometry 寫入，開 B 後不變）。
    struct stream_data_t meta_data;
    std::uint64_t meta_zkde_generation_ = 0;  ///< B 的 zkde 世代（destroy_meta_stream 用它關 zkde 那一條，0＝沒有）
    // §REVIEW-1103：每張 img 自己的 MemPtr 畫面緩衝（img 來自固定的池，數量有限）
    std::unordered_map<const platf::img_t *, std::vector<uint8_t>> img_storage;
    // §PW-FD-INIT（2026-12-13）：原本沒有初始值。KWin 虛擬螢幕還在背景建立時（vpending）display 初始化提早 return，
    // init() 沒跑過，fd 是 0（make_shared 拿到的新記憶體），解構子的 close(fd) 就關掉 fd 0——不管那時 fd 0 是誰的。
    // 每次 /launch 的編碼器探測都會建一個這樣的 display 再丟掉：server 啟動時先關掉 stdin，之後拿到 fd 0 的
    // HTTPS 連線、PipeWire 的 epoll 等都會被關掉（client 看到 /launch 握手失敗＝「Server certificate mismatch (401)」）
    int fd = -1;
    int node = 0;

    static struct spa_pod *build_format_parameter(struct spa_pod_builder *b, uint32_t width, uint32_t height, uint32_t refresh_rate, int32_t format, uint64_t *modifiers, int n_modifiers, bool with_max_framerate) {
      struct spa_pod_frame object_frame;
      struct spa_pod_frame modifier_frame;
      std::array<struct spa_rectangle, 3> sizes;
      std::array<struct spa_fraction, 3> framerates;

      sizes[0] = SPA_RECTANGLE(width, height);  // Preferred
      sizes[1] = SPA_RECTANGLE(1, 1);
      sizes[2] = SPA_RECTANGLE(8192, 4096);

      framerates[0] = SPA_FRACTION(0, 1);  // default; we only want variable rate, thus bypassing compositor pacing
      framerates[1] = SPA_FRACTION(0, 1);  // min
      framerates[2] = SPA_FRACTION(0, 1);  // max

      spa_pod_builder_push_object(b, &object_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
      spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
      spa_pod_builder_add(b, SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
      spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), 0);
      spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&sizes[0], &sizes[1], &sizes[2]), 0);
      spa_pod_builder_add(b, SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&framerates[0]), 0);
      if (with_max_framerate && !session_cache_t::instance().is_maxframerate_failed()) {
        spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&framerates[0], &framerates[1], &framerates[2]), 0);
      }

      if (n_modifiers) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
        spa_pod_builder_push_choice(b, &modifier_frame, SPA_CHOICE_Enum, 0);

        // Preferred value, we pick the first modifier be the preferred one
        spa_pod_builder_long(b, modifiers[0]);
        for (uint32_t i = 0; i < n_modifiers; i++) {
          spa_pod_builder_long(b, modifiers[i]);
        }

        spa_pod_builder_pop(b, &modifier_frame);
      }

      return static_cast<struct spa_pod *>(spa_pod_builder_pop(b, &object_frame));
    }

    static void on_core_info_cb([[maybe_unused]] void *user_data, const struct pw_core_info *pw_info) {
      BOOST_LOG(info) << "Connected to pipewire version "sv << pw_info->version;
    }

    static void on_core_error_cb([[maybe_unused]] void *user_data, const uint32_t id, const int seq, [[maybe_unused]] int res, const char *message) {
      BOOST_LOG(info) << "Pipewire Error, id:"sv << id << " seq:"sv << seq << " message: "sv << message;
    }

    constexpr static const struct pw_core_events core_events = {
      .version = PW_VERSION_CORE_EVENTS,
      .info = on_core_info_cb,
      .error = on_core_error_cb,
    };

    static void on_stream_state_changed(void *user_data, enum pw_stream_state old, enum pw_stream_state state, const char *err_msg) {
      BOOST_LOG(debug) << "PipeWire stream state: " << pw_stream_state_as_string(old)
                       << " -> " << pw_stream_state_as_string(state);

      auto *d = static_cast<stream_data_t *>(user_data);

      // §CLIENT-CURSOR：B 的狀態只管 B 自己（alive／meta_failed＋清快照），不可以寫 A 的 shared->stream_dead
      // （那會讓 capture() 以為整場斷線、reinit 重建——B 死了整場照舊用 A 到就好）；
      // 也不可以因為 B 協商失敗就把 maxFramerate 全域記為失敗（那是 A 協商的退路，跟 B 無關）。
      const auto meta_died = [d]() {
        d->alive.store(false, std::memory_order_relaxed);
        d->meta_failed.store(true, std::memory_order_relaxed);
        {
          std::scoped_lock lock(d->frame_mutex);
          d->frame_ready = false;
          d->current_buffer = nullptr;
        }
        d->frame_cv.notify_all();
        platf::publish_kwin_cursor_snapshot({});
      };

      switch (state) {
        case PW_STREAM_STATE_STREAMING:
          d->alive.store(true, std::memory_order_relaxed);
          if (d->is_meta) {
            publish_meta_snapshot(d);  // 先發布 alive（has 可能還是 false）：取樣端在第一個游標 buffer 到之前回 unknown，不落到 KMS
          }
          break;
        case PW_STREAM_STATE_PAUSED:
          if (d->is_meta) {
            meta_died();
            break;
          }
          if (d->shared && old == PW_STREAM_STATE_STREAMING) {
            const bool by_us = d->paused_by_us.load(std::memory_order_relaxed);
            {
              std::scoped_lock lock(d->frame_mutex);
              d->frame_ready = false;
              if (!by_us) {
                d->current_buffer = nullptr;
                d->shared->stream_dead.store(true, std::memory_order_relaxed);
              }
              // 自己停的（換到 B 後停 A）：current_buffer 留著，重新 active 時新幀來了照原本流程還回去，不算斷線。
            }
            d->frame_cv.notify_all();
          }
          break;
        case PW_STREAM_STATE_ERROR:
          if (d->is_meta) {
            meta_died();
            break;
          }
          if (old != PW_STREAM_STATE_STREAMING && !session_cache_t::instance().is_maxframerate_failed()) {
            BOOST_LOG(warning) << "Negotiation failed, will retry without maxFramerate"sv;
            session_cache_t::instance().set_maxframerate_failed();
          }
          [[fallthrough]];
        case PW_STREAM_STATE_UNCONNECTED:
          if (d->is_meta) {
            meta_died();
            break;
          }
          if (d->shared && !d->paused_by_us.load(std::memory_order_relaxed)) {
            d->shared->stream_dead.store(true, std::memory_order_relaxed);
            d->frame_cv.notify_all();
          }
          break;
        default:
          break;
      }
    }

    /// §CLIENT-CURSOR（B）：一個 buffer 是不是「只有游標、沒有可用影像」。
    /// KWin 在游標變、畫面沒變時送了一個空的 buffer（chunk flags 有 SPA_CHUNK_FLAG_CORRUPTED、size 為 0）：
    /// 影像不可用，只可以借它的游標 meta。這種 buffer 不可以設定 frame_ready、不記到達時刻、不叫醒等畫面的那邊
    /// （否則靜止畫面會被游標晃動喚醒、白送重複幀）。A 沒有這種 buffer（游標畫在影像裡，影像永遠是真的），不套用。
    static bool buffer_is_cursor_only(struct pw_buffer *b) {
      if (b == nullptr || b->buffer == nullptr || b->buffer->n_datas == 0) {
        return true;
      }
      const struct spa_data &data0 = b->buffer->datas[0];
      if (data0.chunk == nullptr) {
        return true;
      }
      return data0.chunk->size == 0 || (data0.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) != 0;
    }

    /// §CLIENT-CURSOR（B）：讀一個 buffer 的 SPA_META_Cursor、複製圖（如果有）、交 merger 合併（只在 PipeWire 執行緒碰 merger）。
    /// 回 true＝這個 buffer 有 meta（呼叫端在 on_process 結束前發布快照）。
    /// 每個 dequeue 出來的 buffer 都要先叫它一次才可以還回去——圖只在變的那一個 buffer 給一次，
    /// 較舊的直接還回去的話圖就永遠少一張（任務明示）。bitmap 的範圍照 meta 本身的大小驗證，超出去就當作沒給圖
    /// （位置還是更新，圖沿用上一張）；格式不是 RGBA 就不認（KWin 送的就是 RGBA，多了別的也沒地方轉）。
    static bool apply_cursor_meta(struct stream_data_t *d, struct pw_buffer *b) {
      if (!d->is_meta || b == nullptr || b->buffer == nullptr) {
        return false;
      }
      struct spa_buffer *buf = b->buffer;
      auto *meta = static_cast<struct spa_meta_cursor *>(spa_buffer_find_meta_data(buf, SPA_META_Cursor, sizeof(struct spa_meta_cursor)));
      if (meta == nullptr) {
        return false;
      }
      kwin_cursor_stream::cursor_buffer_t in;
      in.has_meta = true;
      in.id = meta->id;
      if (in.id != 0) {
        in.pos_x = meta->position.x;
        in.pos_y = meta->position.y;
        in.hot_x = meta->hotspot.x;
        in.hot_y = meta->hotspot.y;
        if (meta->bitmap_offset != 0) {
          // meta 本身的大小：spa_buffer_find_meta_data 只給起始指標，大小要自己從 metas 裡找。
          std::uint32_t meta_size = 0;
          for (std::uint32_t i = 0; i < buf->n_metas; ++i) {
            if (buf->metas[i].type == SPA_META_Cursor) {
              meta_size = buf->metas[i].size;
              break;
            }
          }
          const std::uint32_t bitmap_at = meta->bitmap_offset;
          if (meta_size > 0 && bitmap_at >= sizeof(struct spa_meta_cursor) &&
              static_cast<std::uint64_t>(bitmap_at) + sizeof(struct spa_meta_bitmap) <= meta_size) {
            const auto *bmp = reinterpret_cast<const struct spa_meta_bitmap *>(reinterpret_cast<const std::uint8_t *>(meta) + bitmap_at);
            const std::uint32_t w = bmp->size.width;
            const std::uint32_t h = bmp->size.height;
            const std::uint32_t stride = bmp->stride;
            const std::uint64_t pixels_at = static_cast<std::uint64_t>(bitmap_at) + bmp->offset;
            if (bmp->format == SPA_VIDEO_FORMAT_RGBA && w > 0 && h > 0 &&
                w <= kwin_cursor_stream::kMaxBitmapDim && h <= kwin_cursor_stream::kMaxBitmapDim &&
                stride >= w * 4 && pixels_at + static_cast<std::uint64_t>(stride) * h <= meta_size) {
              const auto *pixels = reinterpret_cast<const std::uint8_t *>(meta) + pixels_at;
              auto copy = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(w) * h * 4);
              for (std::uint32_t y = 0; y < h; ++y) {
                std::memcpy(copy->data() + static_cast<std::size_t>(y) * w * 4, pixels + static_cast<std::size_t>(y) * stride,
                            static_cast<std::size_t>(w) * 4);
              }
              in.has_bitmap = true;
              in.bitmap_w = w;
              in.bitmap_h = h;
              in.bitmap = std::move(copy);
            }
          }
        }
      }
      d->cursor_merger.apply(in);
      return true;
    }

    /// §CLIENT-CURSOR（B）：把 merger 的最新狀態發布成行程層級快照（位置只在有 buffer 時才變，見 misc.h）。
    static void publish_meta_snapshot(struct stream_data_t *d) {
      const auto &m = d->cursor_merger.state();
      platf::kwin_cursor_snapshot_t snap;
      snap.has = m.has;
      snap.alive = d->alive.load(std::memory_order_relaxed);
      snap.visible = m.visible;
      snap.sole_output = d->snap_sole_output;
      snap.pos_x = m.pos_x;
      snap.pos_y = m.pos_y;
      snap.hot_x = m.hot_x;
      snap.hot_y = m.hot_y;
      snap.src_w = m.bitmap_w;
      snap.src_h = m.bitmap_h;
      snap.pixels = m.bitmap;
      snap.screen_offset_x = d->snap_offset_x;
      snap.screen_offset_y = d->snap_offset_y;
      snap.display_width = d->snap_display_w;
      snap.display_height = d->snap_display_h;
      snap.env_width = d->snap_env_w;
      snap.env_height = d->snap_env_h;
      snap.at_ms = cursor_visibility::clock_ms();
      platf::publish_kwin_cursor_snapshot(std::move(snap));
    }

    static void on_process(void *user_data) {
      const auto arrived = std::chrono::steady_clock::now();
      const auto d = static_cast<struct stream_data_t *>(user_data);
      struct pw_buffer *b = nullptr;

      // §CLIENT-CURSOR：這一輪要不要把影像留下來（擷取執行緒依 selector 設定；目前來源或等待中的目標才 true）。
      // 回呼開始時的快照就夠用：切換中途到的那一張按舊值處理（丟掉或留下），下一張就跟上，不會壞。
      // 沒有 B 的場次 A 恆 true，下面所有 wanted 的判斷都不改變原本路徑。
      const bool wanted = d->image_wanted.load(std::memory_order_relaxed);
      bool cursor_touched = false;
      bool b_counted = false;  // 手上這一個（被更新的一張取代之前）是不是有計入 §SRV-CAP-PORTAL 統計

      if (wanted) {
        d->st_process.fetch_add(1, std::memory_order_relaxed);  // §SRV-CAP-PORTAL（只算目前用的那一條，見下面）
      }

      // 1. Drain the queue: Always grab the most recent buffer
      while (struct pw_buffer *aux = pw_stream_dequeue_buffer(d->stream)) {
        // §CLIENT-CURSOR：B 的每個 buffer 先讀游標 meta 才可以還（apply_cursor_meta 在還之前）；
        // A 的 buffer 沒有 meta 可讀，這一步回 false、不影響原本流程。
        cursor_touched |= apply_cursor_meta(d, aux);
        // §SRV-CAP-PORTAL：只計目前用的那一條的影像張數——B 的游標 buffer（空影像）不計、
        // 不是目前來源的那一條整批不計（A 照舊全計：沒有 B 的場次 wanted 恆 true）。
        const bool counted = wanted && (!d->is_meta || !buffer_is_cursor_only(aux));
        if (counted) {
          d->st_buffers.fetch_add(1, std::memory_order_relaxed);
        }
        if (b) {
          pw_stream_queue_buffer(d->stream, b);  // Return the older, unused buffer
          if (b_counted) {
            d->st_drained.fetch_add(1, std::memory_order_relaxed);  // §SRV-CAP-PORTAL
          }
        }
        b = aux;
        b_counted = counted;
      }

      if (!b) {
        return;
      }

      // §CLIENT-CURSOR：這一輪看過游標就發布（只有位置變的那種 buffer 也要讓取樣端讀到新位置）。
      if (cursor_touched) {
        publish_meta_snapshot(d);
      }

      // §CLIENT-CURSOR：游標-only 的 buffer、或這一條現在不是要用的來源——影像不留、直接還回去，
      // 不設定 frame_ready、不記 arrivals（pacer 的到達統計）、不叫醒 frame_cv（不喚醒影像等待）。
      // A 在沒有 B 的場次 wanted 恆 true、也不會有 cursor-only，走不到這裡。
      if (!wanted || (d->is_meta && buffer_is_cursor_only(b))) {
        pw_stream_queue_buffer(d->stream, b);
        return;
      }

      if (!d->is_meta && b->buffer->datas[0].type != SPA_DATA_DmaBuf && !d->mem_path_logged) {
        d->mem_path_logged = true;
        BOOST_LOG(info) << "[VIPLE-PORTAL] system memory capture with "sv << d->pool_buffers << " buffers: "sv
                        << (portal_buffer::may_hold(d->pool_buffers) ? "each picture is copied once"sv : "too few to keep one, each picture is copied on arrival and again when taken"sv);
      }

      // 2. Fast Path: DMA-BUF，以及緩衝夠多時的記憶體緩衝——都不複製，留著這個 pw_buffer 到下一張到達才還
      if (b->buffer->datas[0].type == SPA_DATA_DmaBuf || (b->buffer->datas[0].data != nullptr && portal_buffer::may_hold(d->pool_buffers))) {
        std::scoped_lock lock(d->frame_mutex);
        if (d->current_buffer) {
          pw_stream_queue_buffer(d->stream, d->current_buffer);
        }
        d->current_buffer = b;
        d->mem_frame = false;  // §REVIEW-1103
        if (d->frame_ready) {
          d->st_unconsumed.fetch_add(1, std::memory_order_relaxed);  // §SRV-CAP-PORTAL：上一張沒被拿走
        }
        d->arrived_at = arrived;
        d->arrivals.note(arrived);
        d->frame_ready = true;
      }
      // 3. 記憶體緩衝，但合成器只給了兩個：留著一個不還，它常常沒有緩衝可以畫，所以先複製出來、立刻還
      else if (b->buffer->datas[0].data != nullptr) {
        const auto &d0 = b->buffer->datas[0];
        const auto range = portal_buffer::readable(d0.chunk->offset, d0.chunk->size, d0.maxsize);
        const size_t size = range.size;

        // Perform the copy to the BACK buffer while NOT holding the lock
        if (d->back_buffer->size() < size) {
          d->back_buffer->resize(size);
        }
        std::memcpy(d->back_buffer->data(), static_cast<const uint8_t *>(d0.data) + range.offset, size);

        {
          // Lock only for the pointer swap and state update
          std::scoped_lock lock(d->frame_mutex);
          std::swap(d->front_buffer, d->back_buffer);

          d->local_stride = b->buffer->datas[0].chunk->stride;
          if (d->frame_ready) {
            d->st_unconsumed.fetch_add(1, std::memory_order_relaxed);  // §SRV-CAP-PORTAL：上一張沒被拿走
          }
          d->arrived_at = arrived;
          d->arrivals.note(arrived);
          d->frame_ready = true;
          // §REVIEW-1103：這個 buffer 下面就還給 PipeWire 了，不可再留指標；需要的欄位先存起來
          if (d->current_buffer) {
            pw_stream_queue_buffer(d->stream, d->current_buffer);  // 之前緩衝還夠多時留著的那張
          }
          d->current_buffer = nullptr;
          d->mem_frame = true;
          d->mem_size = size;
          d->mem_seq.reset();
          d->mem_pts.reset();
          auto *h = static_cast<struct spa_meta_header *>(
            spa_buffer_find_meta_data(b->buffer, SPA_META_Header, sizeof(struct spa_meta_header))
          );
          if (h) {
            d->mem_seq = h->seq;
            d->mem_pts = h->pts;
          }
          d->mem_flags = b->buffer->datas[0].chunk->flags;
          auto *damage = static_cast<struct spa_meta_region *>(
            spa_buffer_find_meta_data(b->buffer, SPA_META_VideoDamage, sizeof(struct spa_meta_region))
          );
          // §REVIEW-1215 R008：同上，沒有 damage 的 metadata 要明確設 false，不能和沒有 metadata 混成 nullopt。
          if (damage) {
            d->mem_damage = damage->region.size.width > 0 && damage->region.size.height > 0;
          } else {
            d->mem_damage = std::nullopt;
          }
        }

        // Release the PW buffer immediately after copy
        pw_stream_queue_buffer(d->stream, b);
      } else {
        pw_stream_queue_buffer(d->stream, b);  // 沒有對映、讀不到：還回去，不然合成器的緩衝會越來越少
      }

      d->frame_cv.notify_one();
    }

    /**
     * §REVIEW-1224 P2-5：PipeWire 收回一個緩衝（重新協商、換一組緩衝、關閉串流），返回之後它的 pw_buffer 與對映就不在了，
     * 不一定伴隨格式改變。手上那張（current_buffer，DMA-BUF 或記憶體緩衝）就是它的時候要放掉，也不可再還回去。
     * 其他地方不握著 PipeWire 的對映：DMA-BUF 的 fd 是複製出來的，記憶體緩衝的像素交出去之前已經複製到 img 自己的記憶體。
     */
    static void on_remove_buffer(void *user_data, struct pw_buffer *buffer) {
      const auto d = static_cast<struct stream_data_t *>(user_data);
      if (d->pool_buffers > 0) {
        --d->pool_buffers;
      }
      std::scoped_lock lock(d->frame_mutex);
      if (d->current_buffer == buffer) {
        d->current_buffer = nullptr;
        d->frame_ready = false;
      }
    }

    static void on_add_buffer(void *user_data, [[maybe_unused]] struct pw_buffer *buffer) {
      ++static_cast<struct stream_data_t *>(user_data)->pool_buffers;
    }

    static void on_param_changed(void *user_data, uint32_t id, const struct spa_pod *param) {
      const auto d = static_cast<struct stream_data_t *>(user_data);

      // §REVIEW-1223 R6-L3：只有格式變了，手上的緩衝區才作廢。其他參數（延遲、標籤等）來的時候它還沒還給 PipeWire，
      // 先清掉指標就再也還不回去，畫面也少一張
      if (id != SPA_PARAM_Format) {
        return;
      }
      d->current_buffer = nullptr;
      d->mem_frame = false;  // §REVIEW-1103
      d->mem_path_logged = false;
      if (d->is_meta) {
        d->cursor_merger.reset();  // 格式重新協商：上一輪的圖不能配這一輪的位置（尺寸可能已變），下一張 buffer 才建立新狀態
        publish_meta_snapshot(d);  // 先把舊狀態清成 has=false（alive 照目前），別讓取樣端拿舊圖配新格式
      }

      if (param == nullptr) {
        return;
      }
      if (spa_format_parse(param, &d->format.media_type, &d->format.media_subtype) < 0) {
        return;
      }
      if (d->format.media_type != SPA_MEDIA_TYPE_video || d->format.media_subtype != SPA_MEDIA_SUBTYPE_raw) {
        return;
      }
      if (spa_format_video_raw_parse(param, &d->format.info.raw) < 0) {
        return;
      }

      BOOST_LOG(info) << "Video format: "sv << d->format.info.raw.format;
      BOOST_LOG(info) << "Size: "sv << d->format.info.raw.size.width << "x"sv << d->format.info.raw.size.height;
      if (d->format.info.raw.max_framerate.num == 0 && d->format.info.raw.max_framerate.denom == 1) {
        BOOST_LOG(info) << "Framerate (from compositor): 0/1 (variable rate capture)";
      } else {
        BOOST_LOG(info) << "Framerate (from compositor): "sv << d->format.info.raw.framerate.num << "/"sv << d->format.info.raw.framerate.denom;
        BOOST_LOG(info) << "Framerate (from compositor, max): "sv << d->format.info.raw.max_framerate.num << "/"sv << d->format.info.raw.max_framerate.denom;
      }

      int physical_w = d->format.info.raw.size.width;
      int physical_h = d->format.info.raw.size.height;

      if (d->shared && !d->is_meta) {  // B 的協商結果不寫 A 的 shared（B 是同一台輸出，但尺寸判定、stream_dead 都是 A 的事）
        int old_w = d->shared->negotiated_width.load(std::memory_order_relaxed);
        int old_h = d->shared->negotiated_height.load(std::memory_order_relaxed);

        if (physical_w != old_w || physical_h != old_h) {
          d->shared->negotiated_width.store(physical_w, std::memory_order_relaxed);
          d->shared->negotiated_height.store(physical_h, std::memory_order_relaxed);
        }
      }

      uint64_t drm_format = 0;
      for (const auto &fmt : format_map) {
        if (fmt.fourcc == 0) {
          break;
        }
        if (fmt.pw_format == d->format.info.raw.format) {
          drm_format = fmt.fourcc;
        }
      }
      d->drm_format = drm_format;

      uint32_t buffer_types = 0;
      if (spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr && d->drm_format) {
        BOOST_LOG(info) << "using DMA-BUF buffers"sv;
        buffer_types |= 1 << SPA_DATA_DmaBuf;
      } else {
        BOOST_LOG(info) << "using memory buffers"sv;
        buffer_types |= 1 << SPA_DATA_MemPtr;
      }

      // Ack the buffer type and metadata
      std::array<uint8_t, SPA_POD_BUFFER_SIZE> buffer;
      std::array<const struct spa_pod *, 4> params;
      int n_params = 0;
      struct spa_pod_builder pod_builder = SPA_POD_BUILDER_INIT(buffer.data(), buffer.size());
      auto buffer_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(buffer_types)));
      params[n_params] = buffer_param;
      n_params++;
      auto meta_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header))));
      params[n_params] = meta_param;
      n_params++;
      int videoDamageRegionCount = 16;
      auto damage_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage), SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * videoDamageRegionCount, sizeof(struct spa_meta_region) * 1, sizeof(struct spa_meta_region) * videoDamageRegionCount)));
      params[n_params] = damage_param;
      n_params++;

      // §CLIENT-CURSOR：只有 B 在 ack 裡宣告 SPA_META_Cursor（消費端不宣告，KWin 的 spa_buffer_find_meta_data
      // 在生產端就找不到、meta 不會跟著 buffer 來）。大小用 range：下限只夠標頭（只有位置的那種），上限
      // 256×256×4 加標頭（spa_meta_cursor + spa_meta_bitmap）。A 不宣告（embedded 不需要，宣告了也是白佔緩衝）。
      if (d->is_meta) {
        constexpr int cursor_meta_max = static_cast<int>(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 256 * 256 * 4);
        auto cursor_param = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(&pod_builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(cursor_meta_max, static_cast<int>(sizeof(struct spa_meta_cursor)), cursor_meta_max)));
        params[n_params] = cursor_param;
        n_params++;
      }

      pw_stream_update_params(d->stream, params.data(), n_params);
    }

    constexpr static const struct pw_stream_events stream_events = {
      .version = PW_VERSION_STREAM_EVENTS,
      .state_changed = on_stream_state_changed,
      .param_changed = on_param_changed,
      .add_buffer = on_add_buffer,
      .remove_buffer = on_remove_buffer,
      .process = on_process,
    };
  };

  class portal_t: public platf::display_t {
  public:
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    /// §LINUX-VDISP：擷取 KWin 虛擬螢幕（kwin_vdisplay::acquire 交來的租約與 node）
    int init_kwin(platf::mem_type_e hwdevice_type, const ::video::config_t &config, std::shared_ptr<kwin_vdisplay::lease_t> lease, const kwin_vdisplay::session_info_t &info) {
      vlease = std::move(lease);
      vinfo = info;
      return init(hwdevice_type, {}, config);
    }

    /// §LINUX-VDISP-ASYNC：虛擬螢幕在背景建立。先用 client 要的大小、假設它是唯一的螢幕（0,0），立刻回去讓編碼器
    /// 建起來送黑畫面；capture() 等它好了才接 PipeWire。實際大小或輸入外框和假設不同時回 reinit 重建（那時可立刻接上）。
    int init_kwin_async(platf::mem_type_e hwdevice_type, const ::video::config_t &config, std::shared_ptr<kwin_vdisplay::pending_t> pending) {
      vpending = std::move(pending);
      vstart = std::chrono::steady_clock::now();
      return init(hwdevice_type, {}, config);
    }

    /// §FRUC-HOSTHZ：這次背景建立是要求兩倍；完成後才核對是不是真的兩倍，成功才設 raised，失敗設 unavailable。
    void set_learn_attempt(std::shared_ptr<fruc_display_learn::target_t> target, double wanted_hz, double fallback_hz) {
      vlearn_target = std::move(target);
      vlearn_wanted_hz = wanted_hz;
      vlearn_fallback_hz = fallback_hz;
    }
#endif

    // §FPS-CHANGE-LINUX：編碼執行緒呼叫，擷取下一次排程就照新的間隔
    void set_client_frame_rate(int fps) override {
      view_phase_reset();  // §VIEW-PHASE 第二輪：換幀率，控制器乾淨重來
      delay.set_fps(fps);
    }

    // §VIEW-PHASE 第二輪：主機更新率用現成的——KWin 虛擬螢幕的 hz，沒有就用 pacer
    // 已在估的畫面到達週期換算；都沒有回 0＝不調。不新增查詢。
    std::uint32_t host_refresh_x100() override {
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (vinfo && vinfo->hz > 0.0) {
        return static_cast<std::uint32_t>(vinfo->hz * 100.0 + 0.5);
      }
#endif
      const auto period = pipewire.refresh_period();
      if (period.count() <= 0) {
        return 0;
      }
      return static_cast<std::uint32_t>(100000000000LL / period.count());
    }

    int init(platf::mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config) {
      // calculate frame interval we should capture at
      framerate = config.framerate;
      if (config.framerateX100 > 0) {
        AVRational fps_strict = ::video::framerateX100_to_rational(config.framerateX100);
        delay = std::chrono::nanoseconds(
          (static_cast<int64_t>(fps_strict.den) * 1'000'000'000LL) / fps_strict.num
        );
        BOOST_LOG(info) << "Requested frame rate [" << fps_strict.num << "/" << fps_strict.den << ", approx. " << av_q2d(fps_strict) << " fps]";
      } else {
        delay = std::chrono::nanoseconds {1s} / framerate;
        BOOST_LOG(info) << "Requested frame rate [" << framerate << "fps]";
      }
      mem_type = hwdevice_type;
      kwin_cursor_requested = config.clientCursor;  // §CLIENT-CURSOR：只有協商成功的場次才會要 B（探測用設定恆 false，只開 A）

      if (get_dmabuf_modifiers() < 0) {
        return -1;
      }

      // Use cached portal session to avoid creating multiple screen recordings
      int pipewire_fd = -1;
      int pipewire_node = 0;
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (vpending) {
        framerate = config.framerate;
        width = config.width;
        height = config.height;
        offset_x = 0;
        offset_y = 0;
        env_width = width;
        env_height = height;
        if (!shared_state) {
          shared_state = std::make_shared<shared_state_t>();
        }
        BOOST_LOG(info) << "[VIPLE-VDISP] virtual output is being set up in the background; sending black frames until it is ready ("sv << width << 'x' << height << ')';
        return 0;
      }
      if (vinfo) {
        // §LINUX-VDISP：KWin 虛擬螢幕。node 在使用者的 PipeWire 上（fd = -1），大小＝虛擬螢幕實際的模式。
        // 偏好大小一定要等於輸出大小：KWin 的虛擬輸出會跟著消費端協商到的大小改變，改了會被打回 60 Hz。
        pipewire_node = static_cast<int>(vinfo->node);
        width = vinfo->width;
        height = vinfo->height;
        pipewire.omit_max_framerate = true;
      } else
#endif
        if (session_cache_t::instance().get_or_create_session(pipewire_fd, pipewire_node, width, height) < 0) {
          return -1;
        }

      framerate = config.framerate;

      if (!shared_state) {
        shared_state = std::make_shared<shared_state_t>();
      } else {
        shared_state->stream_dead.store(false);
        shared_state->negotiated_width.store(0);
        shared_state->negotiated_height.store(0);
      }
      if (!pipewire.init(pipewire_fd, pipewire_node, shared_state)) {
        BOOST_LOG(error) << "Couldn't connect to PipeWire for portal capture"sv;
        return -1;
      }

      // Start PipeWire now so format negotiation can proceed before capture start
      pipewire.ensure_stream(mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia);

      int timeout_ms = 1500;
      int negotiated_w = 0;
      int negotiated_h = 0;

      while (timeout_ms > 0) {
        if (shared_state->stream_dead.load()) {
          break;
        }
        negotiated_w = shared_state->negotiated_width.load();
        negotiated_h = shared_state->negotiated_height.load();
        if (negotiated_w > 0 && negotiated_h > 0) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        timeout_ms -= 10;
      }

#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (vinfo) {
        if (negotiated_w <= 0 || negotiated_h <= 0) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] PipeWire format negotiation with the virtual output did not finish"sv;
          return -1;
        }
        if (negotiated_w != width || negotiated_h != height) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] negotiated "sv << negotiated_w << 'x' << negotiated_h << " but the virtual output is "sv << width << 'x' << height;
          width = negotiated_w;
          height = negotiated_h;
        }
        // 串流期間虛擬螢幕通常是唯一的輸出（位置 0,0）；仍照 kmsgrab 的做法用實際位置＋桌面外框換算 uinput 絕對座標
        offset_x = vinfo->geo.offset_x;
        offset_y = vinfo->geo.offset_y;
        env_width = vinfo->geo.env_width > 0 ? vinfo->geo.env_width : width;
        env_height = vinfo->geo.env_height > 0 ? vinfo->geo.env_height : height;
        BOOST_LOG(info) << "[VIPLE-VDISP] capturing virtual output "sv << width << 'x' << height << " node="sv << pipewire_node << " input offset="sv << offset_x << ',' << offset_y
                        << " desktop="sv << env_width << 'x' << env_height;
        // §CLIENT-CURSOR：協商成功的場次多開 B（metadata）。開不起來只印一行、整場照舊 A（樣本 unknown）。
        if (kwin_cursor_requested) {
          kwin_meta_enabled = open_kwin_meta_stream();
        }
        return 0;
      }
#endif

      // Check previous logical dimensions
      if (previous_width.load() == width && previous_height.load() == height) {
        if (capture_running.load()) {
          {
            std::scoped_lock lock(pipewire.frame_mutex());
            stream_stopped.store(true);
          }
          pipewire.frame_cv().notify_all();
        }
      } else {
        previous_width.store(width);
        previous_height.store(height);
      }

      if (negotiated_w > 0 && negotiated_h > 0 && (negotiated_w != width || negotiated_h != height)) {
        BOOST_LOG(info) << "Using negotiated resolution "sv
                        << negotiated_w << "x" << negotiated_h;

        width = negotiated_w;
        height = negotiated_h;
      }

      // Set env dimensions to match the captured display.
      // Portal captures a single display, so the environment size equals the capture size.
      // Without this, touch input is silently dropped because touch_port_t::operator bool()
      // checks env_width and env_height are non-zero.
      env_width = width;
      env_height = height;

      return 0;
    }

    platf::capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool show_cursor) {
      // FIXME: show_cursor is ignored
      // §CLIENT-CURSOR：雙串流場次（B 開起來了）走這條：selector 決定影像來源，
      // 只等目前來源（或等待中目標）的影像；B 的游標-only buffer 不喚醒這裡（on_process 不設定 frame_ready）。
      // 沒有 B 的場次（沒協商、portal、探測、或 B 開不起來）完全走下面原本的路，一行都不變。
      if (kwin_meta_enabled) {
        auto dual_deadline = std::chrono::steady_clock::now() + timeout;
        int retries = 0;
        bool pending_frame_seen = false;
        while (std::chrono::steady_clock::now() < dual_deadline) {
          // 目標串流的 frame_ready 在 selector step（apply 裡 set_image_wanted 切換時清旗標）之前先看一眼。
          if (const auto pending = kwin_selector.pending_target();
              pending && pipewire.frame_ready_for(*pending == kwin_cursor_stream::source_e::metadata)) {
            pending_frame_seen = true;
          }
          const auto sel = apply_kwin_selector(pending_frame_seen);
          pending_frame_seen = false;

          const bool wait_meta = sel.pending ? sel.pending_target == kwin_cursor_stream::source_e::metadata
                                             : sel.current == kwin_cursor_stream::source_e::metadata;
          // 等待中每 5 ms 回來重看（換來源要快、300 ms 逾時也要準時判）；不在等待中每 25 ms 重看 selector
          // （suppressed 變化在靜止畫面時也要及時切，不必等到下一張）。
          const auto slice = std::min(dual_deadline, std::chrono::steady_clock::now() + (sel.pending ? 5ms : 25ms));
          if (!wait_for_frame_for(wait_meta, slice)) {
            if (stream_stopped.load()) {
              return platf::capture_e::interrupted;
            }
            if (shared_state->stream_dead.load()) {
              return platf::capture_e::timeout;  // 同原本：不清旗標，讓 capture() 迴圈頂端回 reinit
            }
            continue;
          }
          if (shared_state->stream_dead.load()) {
            return platf::capture_e::timeout;
          }
          if (sel.pending) {
            pending_frame_seen = true;  // 目標到了：回圈頂端交給 selector 換過去，第一張在下一圈推出（force，不被當重複）
            continue;
          }

          if (!pull_free_image_cb(img_out)) {
            return platf::capture_e::interrupted;
          }
          auto *img_egl = static_cast<egl::img_descriptor_t *>(img_out.get());
          img_egl->reset();
          img_egl->data = nullptr;
          img_egl->pts.reset();
          img_egl->seq.reset();
          img_egl->pw_damage.reset();
          img_egl->pw_flags.reset();
          img_egl->cpu_pixels = false;
          pipewire.fill_img_for(img_egl, wait_meta ? pipewire.meta_data_ref() : pipewire.stream_data_ref());
          const bool have_frame = img_egl->sd.fds[0] >= 0 || img_egl->data != nullptr;
          const bool corrupted = img_egl->pw_flags.has_value() && ((*img_egl->pw_flags) & SPA_CHUNK_FLAG_CORRUPTED) != 0;
          bool redundant = is_buffer_redundant(img_egl);
          if (kwin_force_first_frame && have_frame && !corrupted) {
            redundant = false;  // 換來源後第一張一定要送出（兩條串流的 pts/damage 不可比，當重複丟了就是黑一下）
          }
          if (have_frame && !redundant) {
            if (kwin_force_first_frame) {
              img_egl->pw_damage = true;  // damage 視為整張
              kwin_force_first_frame = false;
            }
            update_metadata(img_egl, retries);
            return platf::capture_e::ok;
          }
          retries++;
          ++st_redundant;  // §SRV-CAP-PORTAL
        }
        return platf::capture_e::timeout;
      }
      auto deadline = std::chrono::steady_clock::now() + timeout;
      int retries = 0;

      while (std::chrono::steady_clock::now() < deadline) {
        if (!wait_for_frame(deadline)) {
          return stream_stopped.load() ? platf::capture_e::interrupted : platf::capture_e::timeout;
        }
        // §REVIEW-1215 SV-R008：stream_dead 時 wait_for_frame 立刻回 true、fill_img 不給幀，原本會空轉到期限；
        // 直接回 timeout（不清旗標），讓 capture() 迴圈頂端既有的分支回 reinit。
        if (shared_state->stream_dead.load()) {
          return platf::capture_e::timeout;
        }

        if (!pull_free_image_cb(img_out)) {
          return platf::capture_e::interrupted;
        }

        auto *img_egl = static_cast<egl::img_descriptor_t *>(img_out.get());
        img_egl->reset();
        // §REVIEW-1215 R008：重用的 img 先清掉上一幀的 data／metadata，fill_img 提前返回或零長度 chunk 時才不會把舊幀當新幀。
        img_egl->data = nullptr;
        img_egl->pts.reset();
        img_egl->seq.reset();
        img_egl->pw_damage.reset();
        img_egl->pw_flags.reset();
        img_egl->cpu_pixels = false;
        pipewire.fill_img(img_egl);

        // Check if we got valid data (either DMA-BUF fd or memory pointer), then filter duplicates
        if ((img_egl->sd.fds[0] >= 0 || img_egl->data != nullptr) && !is_buffer_redundant(img_egl)) {
          // Update frame metadata
          update_metadata(img_egl, retries);
          return platf::capture_e::ok;
        }

        // No valid frame yet, or it was a duplicate
        retries++;
        ++st_redundant;  // §SRV-CAP-PORTAL
      }
      return platf::capture_e::timeout;
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      // Note: this img_t type is also used for memory buffers
      auto img = std::make_shared<egl::img_descriptor_t>();

      img->width = width;
      img->height = height;
      img->pixel_pitch = 4;
      img->row_pitch = img->pixel_pitch * width;
      img->sequence = 0;
      img->serial = std::numeric_limits<decltype(img->serial)>::max();
      img->data = nullptr;
      std::fill_n(img->sd.fds, 4, -1);

      return img;
    }

    platf::capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      view_phase_reset();  // §VIEW-PHASE 第二輪：擷取（重新）開始，控制器乾淨重來
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (vpending && !vinfo) {
        if (auto st = wait_virtual_display(push_captured_image_cb, pull_free_image_cb); st != platf::capture_e::ok) {
          return st;
        }
      }
#endif
      double known_hz = 0.0;
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (vinfo) {
        known_hz = vinfo->hz;
      }
#endif
      pipewire.reset_arrivals(known_hz);
      pacer.reset(std::chrono::steady_clock::now());

      pipewire.ensure_stream(mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia);
      // §CLIENT-CURSOR：雙串流場次在擷取開始時把狀態歸零（上一段 capture 可能停在 B／A 已停用）：
      // A、B 都 active、B 不作影像來源（selector 第一次 snapshot 時才依 suppressed 決定要不要等 B）。
      if (kwin_meta_enabled) {
        (void) pipewire.ensure_meta_stream(kwin_meta_node, mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia);
        kwin_selector.reset();
        kwin_force_first_frame = false;
        pipewire.set_stream_active(false, true);
        pipewire.set_stream_active(true, true);
        pipewire.set_image_wanted(false, true);
        pipewire.set_image_wanted(true, false);
      }
      sleep_overshoot_logger.reset();
      reset_portal_stats();  // §SRV-CAP-PORTAL
      capture_running.store(true);
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      const auto capture_start = std::chrono::steady_clock::now();
      bool vgot_frame = false;
#endif

#ifdef SUNSHINE_BUILD_WAYLAND
      // §PORTAL-RESIZE：KWin 換解析度不重新協商，長寬比不同時畫面會變形。虛擬螢幕的大小由我們自己定，不用看
      portal_output_watch::watch_t output_watch;
  #ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (!vinfo)
  #endif
      {
        output_watch.start({width, height});
      }
#endif

      std::int64_t vp_offset_us = 0;  // §VIEW-PHASE 第二輪：累計偏移（套用時對齊進一個更新週期，見迴圈內）
      while (true) {
        // Check if PipeWire signaled a state change or error
        if (stream_stopped.load() || shared_state->stream_dead.exchange(false)) {
          // If stream is marked as stopped, clear state and send interrupted status
          if (stream_stopped.load()) {
            BOOST_LOG(warning) << "PipeWire stream stopped by user."sv;
            capture_running.store(false);
            stream_stopped.store(false);
            previous_height.store(0);
            previous_width.store(0);
            pipewire.frame_cv().notify_all();
            return platf::capture_e::error;
          } else {
            // §REVIEW-1215 R008：斷線回 reinit 前也要跟其他離開分支一樣清狀態，否則新 display 會把舊狀態誤判成使用者停止。
            BOOST_LOG(warning) << "PipeWire stream disconnected. Forcing session reset."sv;
            capture_running.store(false);
            stream_stopped.store(false);
            previous_height.store(0);
            previous_width.store(0);
            pipewire.frame_cv().notify_all();
            return platf::capture_e::reinit;
          }
        }

#ifdef SUNSHINE_BUILD_WAYLAND
        if (output_watch.changed(std::chrono::steady_clock::now())) {
          const auto size = output_watch.size();
          BOOST_LOG(info) << "[VIPLE-PORTAL-RESIZE] the screen changed to "sv << size.w << 'x' << size.h << " while capturing "sv << width << 'x' << height << "; reinitializing capture"sv;
          capture_running.store(false);
          stream_stopped.store(false);
          previous_height.store(0);
          previous_width.store(0);
          pipewire.frame_cv().notify_all();
          return platf::capture_e::reinit;
        }
#endif

        // §REVIEW-1224 P2-1（§PORTAL-PACE）：對準合成器送畫面的時刻取張；對不上整數倍時照原本的計時器。
        // delay 與更新週期每次重讀，串流中途改幀率（set_client_frame_rate）或螢幕換更新率都跟得上
        const auto now = std::chrono::steady_clock::now();
        // §VIEW-PHASE 第二輪：pacer 每張從畫面到達格線重算 slot，沒有像 next_frame 那樣的
        // 持久原點可直接移；把每張 delta 累成偏移、對齊進一個更新週期（估不出週期就一個
        // 串流間隔）再加到這次目標上，相位效果與直接移原點相同，但偏移不會隨時間長大到把
        // 目標推遠。pacer 的對齊與長期上限不動。
        // §CLIENT-CURSOR：pacer 只看目前用的那一條（B 的游標 buffer 不記到達時刻，見 on_process）。
        const auto refresh_period = pipewire.refresh_period_for(kwin_meta_enabled && kwin_selector.current() == kwin_cursor_stream::source_e::metadata);
        vp_offset_us += view_phase_step();
        const auto vp_wrap_us = std::chrono::duration_cast<std::chrono::microseconds>(refresh_period.count() > 0 ? refresh_period : delay.get()).count();
        if (vp_wrap_us > 0) {
          vp_offset_us %= vp_wrap_us;
          if (vp_offset_us < 0) {
            vp_offset_us += vp_wrap_us;
          }
        }
        const auto next_frame = pacer.next(now, delay.get(), refresh_period) +
                                std::chrono::microseconds(vp_offset_us);
        if (next_frame > now) {
          std::this_thread::sleep_until(next_frame);
          sleep_overshoot_logger.first_point(next_frame);
          sleep_overshoot_logger.second_point_now_and_log();
        }

        log_portal_stats();  // §SRV-CAP-PORTAL

        std::shared_ptr<platf::img_t> img_out;
        const auto snap_t0 = std::chrono::steady_clock::now();
        const auto status = snapshot(pull_free_image_cb, img_out, 1000ms, *cursor);
        const auto snap_t1 = std::chrono::steady_clock::now();
        st_wait_ms += std::chrono::duration<double, std::milli>(snap_t1 - snap_t0).count();
        if (status == platf::capture_e::ok) {
          ++st_captured;
          if (img_out->frame_timestamp) {
            pacer.taken(*img_out->frame_timestamp, snap_t1);
            st_age_ms.push_back(std::chrono::duration<float, std::milli>(snap_t1 - *img_out->frame_timestamp).count());
          }
        } else if (status == platf::capture_e::timeout) {
          ++st_timeouts;
        }
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
        if (vinfo && !vgot_frame) {
          if (status == platf::capture_e::ok) {
            vgot_frame = true;
            if (vlog_first_frame) {
              log_kwin_mode(capture_start);
            }
          } else if (status == platf::capture_e::timeout && kwin_vdisplay::policy::first_frame_overdue(vinfo->inplace, vgot_frame, ms_since(capture_start))) {
            // 接上了卻一張都沒有：這條原地換模式的串流不能用。狀態照其他離開分支清掉，重建時改用關掉再建的做法。
            capture_running.store(false);
            stream_stopped.store(false);
            previous_height.store(0);
            previous_width.store(0);
            pipewire.frame_cv().notify_all();
            return give_up_virtual_display("no frame");
          }
        }
#endif
        switch (status) {
          case platf::capture_e::reinit:
          case platf::capture_e::error:
          case platf::capture_e::interrupted:
            capture_running.store(false);
            stream_stopped.store(false);
            previous_height.store(0);
            previous_width.store(0);
            pipewire.frame_cv().notify_all();
            return status;
          case platf::capture_e::timeout:
            if (!pull_free_image_cb(img_out)) {
              // Detect if shutdown is pending
              BOOST_LOG(debug) << "PipeWire: timeout -> interrupt nudge";
              capture_running.store(false);
              stream_stopped.store(false);
              previous_height.store(0);
              previous_width.store(0);
              pipewire.frame_cv().notify_all();
              return platf::capture_e::interrupted;
            }
            push_captured_image_cb(std::move(img_out), false);
            break;
          case platf::capture_e::ok:
            push_captured_image_cb(std::move(img_out), true);
            break;
          default:
            BOOST_LOG(error) << "Unrecognized capture status ["sv << std::to_underlying(status) << ']';
            return status;
        }
      }

      return platf::capture_e::ok;
    }

    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e pix_fmt) override {
      // §REVIEW-1203 #5：portal 擷取是事件驅動，畫面靜止或內容幀率低時本來就出得慢；告訴協力補幀的自動停用不要看出幀間隔。
      auto dev = make_avcodec_encode_device_impl(pix_fmt);
      if (dev) {
        dev->flat_mv_content_paced = true;
      }
      return dev;
    }

    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device_impl(platf::pix_fmt_e pix_fmt) {
#ifdef SUNSHINE_BUILD_VAAPI
      if (mem_type == platf::mem_type_e::vaapi) {
        return va::make_avcodec_encode_device(width, height, n_dmabuf_infos > 0);
      }
#endif

#ifdef SUNSHINE_BUILD_VULKAN
      if (mem_type == platf::mem_type_e::vulkan && n_dmabuf_infos > 0) {
        return vk::make_avcodec_encode_device_vram(width, height, 0, 0);
      }
#endif

#ifdef SUNSHINE_BUILD_CUDA
      if (mem_type == platf::mem_type_e::cuda) {
        if (display_is_nvidia && n_dmabuf_infos > 0) {
          // Display GPU is NVIDIA - can use DMA-BUF directly
          return cuda::make_avcodec_gl_encode_device(width, height, 0, 0);
        } else {
          // The compositor runs on another GPU (or no DMA-BUF formats) - use memory buffer path
          return cuda::make_avcodec_encode_device(width, height, false);
        }
      }
#endif

      return std::make_unique<platf::avcodec_encode_device_t>();
    }

    // §PROBE-CACHE-2D：PipeWire（portal 與 KWin 虛擬螢幕）說不出畫面在哪張卡，只用整組顯示卡當鍵。
    // via 與 make_avcodec_encode_device_impl() 選的編碼裝置一致：CUDA 只有合成器跑在 NVIDIA 卡上才直接吃 dmabuf。
    std::string probe_adapter_identity() override {
      const bool dmabuf = n_dmabuf_infos > 0 && (mem_type != platf::mem_type_e::cuda || display_is_nvidia);
      return platf::probe_identity::report(platf::probe_identity::for_backend("pipewire"sv, (int) mem_type, dmabuf ? "dmabuf"sv : "mem"sv));
    }

    int dummy_img(platf::img_t *img) override {
      if (!img) {
        return -1;
      }

      // §REVIEW-1103：原本 new[] 之後沒人釋放（img_t 只關 fd，fill_img 又會把 data 換掉），每次開始串流或重建
      // 編碼 session 就漏一整張畫面（4K 約 33 MB）。改成由 display 持有，同一張 img 重複使用同一塊。
      auto &storage = dummy_storage[img];
      storage.assign(static_cast<size_t>(img->height) * img->row_pitch, 0);
      img->data = storage.data();
      return 0;
    }

    // This capture method is event driven; don't insert duplicate frames
    bool is_event_driven() override {
      return true;
    }

  private:
    /// §CLIENT-CURSOR（KWin 雙串流）：selector 餵一次並把結果套到 PipeWire（set_active 在 thread loop 鎖裡，見 pipewire_t）。
    /// suppressed 與游標藏起來都由場次層的狀態同步過來（前者是全域旗標、後者讀 kwin 快照），這個函式只在擷取執行緒跑，
    /// snapshot() 的等待切片每 5/25 ms 呼叫一次。沒開 B 的場次 snapshot() 不會走到這裡，行為照舊。
    kwin_cursor_stream::selector_result_t apply_kwin_selector(bool frame_from_pending_arrived) {
      kwin_cursor_stream::selector_input_t in;
      in.suppressed = client_cursor_suppressed.load(std::memory_order_relaxed);
      if (const auto snap = platf::read_kwin_cursor_snapshot(); snap && snap->has && snap->alive) {
        in.cursor_hidden = !snap->visible;
      }
      in.b_available = pipewire.meta_alive();
      in.frame_from_pending_arrived = frame_from_pending_arrived;
      in.now_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());

      const auto result = kwin_selector.step(in);
      if (result.activate_target) {
        pipewire.set_stream_active(result.pending_target == kwin_cursor_stream::source_e::metadata, true);
      }
      if (result.deactivate_embedded) {
        pipewire.set_stream_active(false, false);  // 換到 B 已滿 2 秒：停 A 省 GPU（B 整場保持 active，要靠它拿游標資料）
      }
      pipewire.set_image_wanted(false, result.current == kwin_cursor_stream::source_e::embedded ||
                                           (result.pending && result.pending_target == kwin_cursor_stream::source_e::embedded));
      pipewire.set_image_wanted(true, result.current == kwin_cursor_stream::source_e::metadata ||
                                          (result.pending && result.pending_target == kwin_cursor_stream::source_e::metadata));
      if (result.switched) {
        kwin_force_first_frame = true;  // 第一張在 snapshot() 推出時不被 is_buffer_redundant 當重複（見那邊）
        log_kwin_image_switch(result.current, false);
      }
      if (result.switch_timed_out) {
        log_kwin_image_switch(result.current, true);
      }
      return result;
    }

    /// §CLIENT-CURSOR：換影像來源的 log（每 10 秒最多一行、附累計次數；不記任何座標）。
    void log_kwin_image_switch(kwin_cursor_stream::source_e current, bool timed_out) {
      ++kwin_switch_log_count;
      const auto now = std::chrono::steady_clock::now();
      if (kwin_switch_log_count == 1 || now - kwin_switch_log_at >= 10s) {
        kwin_switch_log_at = now;
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] kwin image source "sv
                        << (timed_out ? "switch timed out, staying on "sv : "switched to "sv)
                        << kwin_cursor_stream::source_name(current) << " (switch "sv << kwin_switch_log_count << ')';
      }
    }

#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    /// §CLIENT-CURSOR：協商成功的場次對同一個虛擬輸出開 B（metadata），並等它真的到 STREAMING。
    /// 開不起來（KWin 沒回 created、PipeWire 連不上、協商沒完成）只印一行 kwin metadata stream failed，
    /// 整場照舊只有 A——樣本走 unknown，觀看端維持影像裡的游標。
    /// 座標（offset／display 尺寸／env／sole_output）從 display 已定好的成員拿，發布在 set_meta_geometry。
    bool open_kwin_meta_stream() {
      if (!vinfo) {
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] kwin metadata stream failed (no virtual output)"sv;
        return false;
      }
      kwin_vdisplay::meta_stream_t meta;
      if (!kwin_vdisplay::open_metadata_stream(meta)) {
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] kwin metadata stream failed (compositor did not create it)"sv;
        return false;
      }
      kwin_meta_node = static_cast<int>(meta.node);
      pipewire.set_meta_zkde_generation(meta.generation);
      pipewire.set_meta_geometry(offset_x, offset_y, width, height, env_width, env_height, vinfo->sole_output);
      pipewire.set_image_wanted(true, false);  // 先只收游標；影像來源 selector 說了算（第一圈 snapshot 就會決定）
      if (!pipewire.ensure_meta_stream(kwin_meta_node, mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia)) {
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] kwin metadata stream failed (PipeWire connect failed)"sv;
        pipewire.destroy_meta_stream();  // 連 zkde 一起關（generation 已存），不留半條
        return false;
      }
      // 等它活過來（state_changed 到 STREAMING 才算數；ERROR／UNCONNECTED 就是開不起來，不必等滿）。
      for (int t = 0; t < 150 && !pipewire.meta_alive() && !pipewire.meta_failed(); ++t) {
        std::this_thread::sleep_for(10ms);
      }
      if (!pipewire.meta_alive()) {
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] kwin metadata stream failed (did not start streaming)"sv;
        pipewire.destroy_meta_stream();
        return false;
      }
      BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] kwin metadata stream on (node="sv << meta.node << ')';
      return true;
    }

    /// §LINUX-VDISP-ASYNC：等背景建立的虛擬螢幕；等待期間每個幀間隔推一次「沒有新畫面」，編碼器就照最低幀率重送黑畫面
    platf::capture_e wait_virtual_display(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb) {
      const auto t0 = std::chrono::steady_clock::now();
      const auto step = std::clamp<std::chrono::milliseconds>(std::chrono::duration_cast<std::chrono::milliseconds>(delay.get()), 5ms, 100ms);
      while (true) {
        const auto st = vpending->wait_for(step);
        if (st == kwin_vdisplay::pending_t::state_e::failed) {
          if (vlearn_target) {
            const auto target = std::move(vlearn_target);
            vlearn_target.reset();
            BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] the virtual display did not open at twice the stream rate; using the stream rate"sv;
            fruc_display_learn::unavailable(target);
            return platf::capture_e::reinit;  // 重建時 target->raise 已是 false，改用一倍再建
          }
          kwin_vdisplay::note_failure();
          return platf::capture_e::reinit;  // 重建 display 時 decide() 會退回原本的擷取
        }
        if (st == kwin_vdisplay::pending_t::state_e::ready) {
          break;
        }
        std::shared_ptr<platf::img_t> img;
        if (!pull_free_image_cb(img)) {
          return platf::capture_e::interrupted;
        }
        push_captured_image_cb(std::move(img), false);
      }
      kwin_vdisplay::session_info_t vi;
      vlease = vpending->take(vi);
      vinfo = vi;
      if (vlearn_target) {
        const auto target = std::move(vlearn_target);
        vlearn_target.reset();
        if (kwin_vdisplay::logic::refresh_matches(vi.hz, vlearn_wanted_hz)) {
          target->raised = true;
        } else {
          BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] the virtual display came up at "sv << vi.hz << " Hz instead of "sv << vlearn_wanted_hz
                          << " Hz; using the stream rate"sv;
          fruc_display_learn::unavailable(target);
          if (!kwin_vdisplay::logic::refresh_matches(vi.hz, vlearn_fallback_hz)) {
            // 連一倍要求的更新率都不是：放掉，重建時 target->raise 已是 false，會照一倍再建一次
            vlease->abandon();
            vlease.reset();
            vinfo.reset();
            return platf::capture_e::reinit;
          }
        }
      }
      const auto waited = ms_since(t0);
      vready_ms = ms_since(vstart);
      if (vi.width != width || vi.height != height || !kwin_vdisplay::logic::matches_assumed_layout(vi.geo, width, height)) {
        // 大小或輸入外框和先前假設的不同：重建 display（虛擬螢幕已在，接上是立刻的）
        BOOST_LOG(info) << "[VIPLE-VDISP] virtual output ready after "sv << waited << " ms but differs from the assumed layout ("sv << vi.width << 'x' << vi.height
                        << " offset="sv << vi.geo.offset_x << ',' << vi.geo.offset_y << " desktop="sv << vi.geo.env_width << 'x' << vi.geo.env_height << "); reinitializing capture"sv;
        return platf::capture_e::reinit;
      }
      pipewire.omit_max_framerate = true;
      shared_state->stream_dead.store(false);
      shared_state->negotiated_width.store(0);
      shared_state->negotiated_height.store(0);
      if (!pipewire.init(-1, static_cast<int>(vi.node), shared_state)) {
        BOOST_LOG(error) << "[VIPLE-VDISP] cannot connect to PipeWire"sv;
        return give_up_virtual_display("cannot connect to PipeWire");
      }
      pipewire.ensure_stream(mem_type, width, height, framerate, dmabuf_infos.data(), n_dmabuf_infos, display_is_nvidia);
      for (int t = 0; t < 150 && !shared_state->stream_dead.load(); ++t) {
        if (shared_state->negotiated_width.load() > 0) {
          break;
        }
        std::this_thread::sleep_for(10ms);
      }
      if (shared_state->negotiated_width.load() != width || shared_state->negotiated_height.load() != height) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] PipeWire negotiation with the virtual output failed ("sv << shared_state->negotiated_width.load() << 'x'
                           << shared_state->negotiated_height.load() << ')';
        return give_up_virtual_display("negotiation failed");
      }
      BOOST_LOG(info) << "[VIPLE-VDISP] capturing virtual output "sv << width << 'x' << height << " node="sv << vi.node << " after "sv << waited
                      << " ms of black frames; input offset="sv << offset_x << ',' << offset_y << " desktop="sv << env_width << 'x' << env_height;
      // §CLIENT-CURSOR：協商成功的場次多開 B（metadata）。開不起來只印一行、整場照舊 A（樣本 unknown）。
      if (kwin_cursor_requested) {
        kwin_meta_enabled = open_kwin_meta_stream();
      }
      kwin_vdisplay::note_success();  // §LINUX-VDISP-FALLBACK：接上了，連續失敗次數歸零
      vlog_first_frame = true;
      return platf::capture_e::ok;
    }

    static std::int64_t ms_since(std::chrono::steady_clock::time_point t) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
    }

    /// 虛擬螢幕接不上：放掉（不等 3 秒）並重建擷取。原地換模式開的串流不行時不算虛擬螢幕失敗，重建時改用關掉再建的做法。
    platf::capture_e give_up_virtual_display(const char *why) {
      vlease->abandon();
      if (vinfo && vinfo->inplace) {
        kwin_vdisplay::note_inplace_failure(why);
      } else {
        kwin_vdisplay::note_failure();
      }
      return platf::capture_e::reinit;
    }

    /// §KWIN-MODE-INPLACE：開場（或換模式）的黑畫面花在哪裡，第一張真正的畫面出來時印一行；一場一次
    void log_kwin_mode(std::chrono::steady_clock::time_point capture_start) {
      vlog_first_frame = false;
      const auto total = ms_since(vstart);
      const auto first_frame = ms_since(capture_start);
      BOOST_LOG(info) << "[VIPLE-KWIN-MODE] black="sv << total << " ms: ready="sv << vready_ms << " (lock="sv << vinfo->lock_ms << " teardown="sv << vinfo->teardown_ms
                      << " setup="sv << vinfo->setup_ms << ") connect="sv << total - vready_ms - first_frame << " first-frame="sv << first_frame
                      << " path="sv << kwin_vdisplay::policy::to_string(vinfo->path) << ' ' << width << 'x' << height << '@' << vinfo->hz;
    }
#endif

    /// §SRV-CAP-PORTAL：開始擷取時歸零（PipeWire 那側的計數一併清掉）
    void reset_portal_stats() {
      pipewire.take_pw_stats();
      st_captured = st_redundant = st_timeouts = 0;
      st_wait_ms = 0;
      st_age_ms.clear();
      st_at = std::chrono::steady_clock::now();
    }

    /// §SRV-CAP-PORTAL（2026-12-13）：每 10 秒一行，和 video.cpp 的 [VIPLE-CAP] 對得起來。
    /// pwBuffers 是合成器實際送來的張數；captured 是交給編碼器的新畫面（＝[VIPLE-CAP] 的 copied）。
    /// pwBuffers≈captured 而低於目標＝新畫面就這麼多（內容或合成器的節拍）；pwBuffers 高、captured 低＝擷取端漏接。
    /// ageMs 是畫面到了之後多久才被拿走；align 是目前的取張節拍：幾個更新週期取一張，off＝照計時器（§PORTAL-PACE）。
    void log_portal_stats() {
      const auto now = std::chrono::steady_clock::now();
      const auto win = now - st_at;
      if (win < 10s) {
        return;
      }
      const double secs = std::chrono::duration<double>(win).count();
      const auto pw = pipewire.take_pw_stats();
      const std::uint32_t polls = st_captured + st_timeouts;
      double age_avg = 0.0;
      double age_p95 = 0.0;
      if (!st_age_ms.empty()) {
        age_avg = std::accumulate(st_age_ms.begin(), st_age_ms.end(), 0.0) / static_cast<double>(st_age_ms.size());
        const auto p95 = st_age_ms.begin() + static_cast<std::ptrdiff_t>(st_age_ms.size() * 95 / 100);
        std::nth_element(st_age_ms.begin(), p95, st_age_ms.end());
        age_p95 = *p95;
      }
      BOOST_LOG(info) << "[VIPLE-PORTAL-CAP] "sv << std::format("{:.1f}", secs) << "s: pwProcess="sv << pw[0] << " pwBuffers="sv << pw[1]
                      << " pwDrained="sv << pw[2] << " pwUnconsumed="sv << pw[3] << " captured="sv << st_captured << " redundant="sv << st_redundant
                      << " timeouts="sv << st_timeouts << " waitMsAvg="sv << std::format("{:.2f}", polls ? st_wait_ms / polls : 0.0)
                      << " pwFps="sv << std::format("{:.1f}", pw[1] / secs) << " capFps="sv << std::format("{:.1f}", st_captured / secs)
                      << " target="sv << framerate << " ageMs avg/p95="sv << std::format("{:.2f}/{:.2f}", age_avg, age_p95)
                      << " align="sv << (pacer.aligned_n() > 0 ? std::format("{}x{:.3f}ms", pacer.aligned_n(), std::chrono::duration<double, std::milli>(pacer.aligned_period()).count()) : "off"s);
      st_captured = st_redundant = st_timeouts = 0;
      st_wait_ms = 0;
      st_age_ms.clear();
      st_at = now;
    }

    bool is_buffer_redundant(const egl::img_descriptor_t *img) {
      // Check for corrupted frame
      if (img->pw_flags.has_value() && (img->pw_flags.value() & SPA_CHUNK_FLAG_CORRUPTED)) {
        return true;
      }

      // If PTS is identical, only drop if damage metadata confirms no change
      if (img->pts.has_value() && last_pts.has_value() && img->pts.value() == last_pts.value()) {
        return img->pw_damage.has_value() && !img->pw_damage.value();
      }

      return false;
    }

    void update_metadata(egl::img_descriptor_t *img, int retries) {
      last_seq = img->seq;
      last_pts = img->pts;
      img->sequence = ++sequence;

      if (retries > 0) {
        BOOST_LOG(debug) << "Processed frame after " << retries << " redundant events."sv;
      }
    }

    /// §CLIENT-CURSOR：等 meta 那一條（B）或不等的（A，原本）；兩條各等各的 cv，互不喚醒。
    /// B 的游標-only buffer 在 on_process 就不設定 frame_ready、也不 notify，所以等 B 時不會被游標晃動喚醒。
    bool wait_for_frame_for(bool meta, std::chrono::steady_clock::time_point deadline) {
      std::unique_lock<std::mutex> lock(pipewire.frame_mutex_for(meta));

      const bool success = pipewire.frame_cv_for(meta).wait_until(lock, deadline, [&] {
        return pipewire.is_frame_ready_for(meta) || stream_stopped.load() || shared_state->stream_dead.load();
      });

      if (success && !stream_stopped.load()) {
        pipewire.set_frame_ready_for(meta, false);
        return true;
      }
      return false;
    }

    bool wait_for_frame(std::chrono::steady_clock::time_point deadline) {
      return wait_for_frame_for(false, deadline);
    }

    static uint32_t lookup_pw_format(uint64_t fourcc) {
      for (const auto &fmt : format_map) {
        if (fmt.fourcc == 0) {
          break;
        }
        if (fmt.fourcc == fourcc) {
          return fmt.pw_format;
        }
      }
      return 0;
    }

    void query_dmabuf_formats(EGLDisplay egl_display) {
      EGLint num_dmabuf_formats = 0;
      std::array<EGLint, MAX_DMABUF_FORMATS> dmabuf_formats = {0};
      eglQueryDmaBufFormatsEXT(egl_display, MAX_DMABUF_FORMATS, dmabuf_formats.data(), &num_dmabuf_formats);

      if (num_dmabuf_formats > MAX_DMABUF_FORMATS) {
        BOOST_LOG(warning) << "Some DMA-BUF formats are being ignored"sv;
      }

      for (EGLint i = 0; i < MIN(num_dmabuf_formats, MAX_DMABUF_FORMATS); i++) {
        uint32_t pw_format = lookup_pw_format(dmabuf_formats[i]);
        if (pw_format == 0) {
          continue;
        }

        EGLint num_modifiers = 0;
        std::array<EGLuint64KHR, MAX_DMABUF_MODIFIERS> mods = {0};
        eglQueryDmaBufModifiersEXT(egl_display, dmabuf_formats[i], MAX_DMABUF_MODIFIERS, mods.data(), nullptr, &num_modifiers);

        if (num_modifiers > MAX_DMABUF_MODIFIERS) {
          BOOST_LOG(warning) << "Some DMA-BUF modifiers are being ignored"sv;
        }

        if (n_dmabuf_infos >= MAX_DMABUF_FORMATS) {
          BOOST_LOG(warning) << "Some DMA-BUF formats exceed storage limit"sv;
          break;
        }

        dmabuf_infos[n_dmabuf_infos].format = pw_format;
        dmabuf_infos[n_dmabuf_infos].n_modifiers = MIN(num_modifiers, MAX_DMABUF_MODIFIERS);
        dmabuf_infos[n_dmabuf_infos].modifiers =
          static_cast<uint64_t *>(g_memdup2(mods.data(), sizeof(uint64_t) * dmabuf_infos[n_dmabuf_infos].n_modifiers));
        ++n_dmabuf_infos;
      }
    }

#ifdef SUNSHINE_BUILD_WAYLAND
    /// 主機有沒有 NVIDIA 以外的顯示卡（編號不一定從 card0 開始）
    static bool has_other_gpu() {
      std::error_code ec;
      for (std::filesystem::directory_iterator it {"/sys/class/drm", ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (!name.starts_with("card") || name.contains('-')) {
          continue;  // card0-HDMI-A-1 是輸出，不是卡
        }
        std::string vendor;
        if (std::ifstream f(it->path() / "device/vendor"); f >> vendor && vendor != "0x10de") {
          return true;
        }
      }
      return false;
    }

    /// 合成器的影像是不是在 NVIDIA 卡上（只有這時 CUDA 才能直接匯入 PipeWire 給的 dmabuf）
    static bool compositor_is_nvidia(EGLDisplay egl_display, bool log) {
      // §REVIEW-1224 P2-4：看合成器跑在哪張卡，不看主機裝了什麼卡；規則與例外見 compositor_gpu.h
      const char *vendor = eglQueryString(egl_display, EGL_VENDOR);
      const char *env = std::getenv("__NV_PRIME_RENDER_OFFLOAD");
      const std::string_view offload = env ? env : "";
      const bool other = has_other_gpu();
      const bool direct = compositor_gpu::cuda_can_import(vendor ? vendor : "", offload, other);
      if (log) {
        BOOST_LOG(info) << "[VIPLE-PORTAL] compositor EGL vendor ["sv << (vendor ? vendor : "unknown") << "], non-NVIDIA GPU "sv << (other ? "present"sv : "not present"sv)
                        << (offload == "1" ? ", PRIME render offload forced"sv : ""sv) << ": CUDA uses "sv << (direct ? "GPU buffers (DMA-BUF)"sv : "memory buffers"sv);
      }
      return direct;
    }
#endif

    int get_dmabuf_modifiers() {
      clear_dmabuf_modifiers();
#ifndef SUNSHINE_BUILD_WAYLAND
      // §REVIEW-1213 PORTAL-NOWL：SUNSHINE_ENABLE_WAYLAND=OFF、PORTAL=ON 的建置沒有 wl::display_t，
      // 以前這裡直接編不過。沒有 Wayland 連線就問不到 EGL 的 dmabuf 格式／modifier：不列任何 dmabuf 格式，
      // ensure_stream() 的 use_dmabuf 會是 false，PipeWire 改協商記憶體緩衝（SHM），portal 擷取仍可用，只是多一次複製。
      BOOST_LOG(info) << "[VIPLE-PORTAL] built without Wayland support: portal capture uses memory buffers (no DMA-BUF)"sv;
      return 0;
#else
      if (wl_display.init() < 0) {
        return -1;
      }

      auto egl_display = egl::make_display(wl_display.get());
      if (!egl_display) {
        return -1;
      }

      display_is_nvidia = compositor_is_nvidia(egl_display.get(), mem_type == platf::mem_type_e::cuda);

      if (eglQueryDmaBufFormatsEXT && eglQueryDmaBufModifiersEXT) {
        query_dmabuf_formats(egl_display.get());
      }

      return 0;
#endif
    }

  public:
    /// §FLAT-NVENC-444：不開擷取，只問合成器的影像能不能直接給 CUDA（和 make_avcodec_encode_device_impl 選編碼裝置的條件相同）。
    /// 連不上 Wayland 回 nullopt。
    static std::optional<bool> query_cuda_dmabuf() {
#ifndef SUNSHINE_BUILD_WAYLAND
      return false;
#else
      wl::display_t wl_display;
      if (wl_display.init() < 0) {
        return std::nullopt;
      }
      auto egl_display = egl::make_display(wl_display.get());
      if (!egl_display) {
        return std::nullopt;
      }
      EGLint formats = 0;
      if (eglQueryDmaBufFormatsEXT && eglQueryDmaBufModifiersEXT) {
        eglQueryDmaBufFormatsEXT(egl_display.get(), 0, nullptr, &formats);
      }
      return formats > 0 && compositor_is_nvidia(egl_display.get(), true);
#endif
    }

    // §REVIEW-1103：get_dmabuf_modifiers 用 g_memdup2 配置的 modifier 陣列，物件銷毀時要釋放。
    // 解構子必須是 public（display 由 shared_ptr／make_shared 持有）。
    ~portal_t() override {
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      if (vpending) {
        vpending->cancel();
      }
#endif
      clear_dmabuf_modifiers();
    }

  private:

    platf::mem_type_e mem_type;
#ifdef SUNSHINE_BUILD_WAYLAND
    wl::display_t wl_display;
#endif
    pipewire_t pipewire;
    std::unordered_map<const platf::img_t *, std::vector<std::uint8_t>> dummy_storage;  // §REVIEW-1103
    std::array<struct dmabuf_format_info_t, MAX_DMABUF_FORMATS> dmabuf_infos;
    void clear_dmabuf_modifiers() {
      for (int i = 0; i < n_dmabuf_infos; ++i) {
        if (dmabuf_infos[i].modifiers) {
          g_free(dmabuf_infos[i].modifiers);
          dmabuf_infos[i].modifiers = nullptr;
        }
      }
      n_dmabuf_infos = 0;
    }

    int n_dmabuf_infos = 0;
    bool display_is_nvidia = false;  // Track if display GPU is NVIDIA
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    // §LINUX-VDISP：虛擬螢幕的租約。宣告在 pipewire 之後：解構時先銷毀這個（放開虛擬螢幕要等 3 秒才真的收，順序不影響畫面）
    std::shared_ptr<kwin_vdisplay::lease_t> vlease;
    std::optional<kwin_vdisplay::session_info_t> vinfo;
    std::shared_ptr<kwin_vdisplay::pending_t> vpending;  ///< §LINUX-VDISP-ASYNC：背景建立中（解構時 cancel）
    std::shared_ptr<fruc_display_learn::target_t> vlearn_target;  ///< §FRUC-HOSTHZ：背景建立的兩倍要求；成功才設 raised
    double vlearn_wanted_hz = 0.0;
    double vlearn_fallback_hz = 0.0;
    std::chrono::steady_clock::time_point vstart {};  ///< 開始在背景建立（黑畫面從這裡算）
    std::int64_t vready_ms = 0;  ///< 從 vstart 到虛擬螢幕準備好
    bool vlog_first_frame = false;  ///< 等第一張畫面來印 [VIPLE-KWIN-MODE]
#endif
    platf::capture_delay_t delay;
    portal_pace::pacer_t pacer;  ///< §PORTAL-PACE：下一次什麼時候取張（只有 capture() 的執行緒讀寫）
    // §SRV-CAP-PORTAL：擷取執行緒這一側的計數（只有 capture() 的執行緒讀寫）
    std::uint32_t st_captured = 0;
    std::uint32_t st_redundant = 0;
    std::uint32_t st_timeouts = 0;
    double st_wait_ms = 0;
    std::vector<float> st_age_ms;  ///< 這個視窗每張新畫面「到達→拿走」的時間
    std::chrono::steady_clock::time_point st_at {};
    std::optional<std::uint64_t> last_pts {};
    std::optional<std::uint64_t> last_seq {};
    std::uint64_t sequence {};
    // §CLIENT-CURSOR（KWin 雙串流，只有擷取執行緒碰）：selector 狀態與切換 log 節流。
    // kwin_meta_enabled 只在協商場次＋B 開起來時是 true；其他場次這幾項從不動，snapshot() 走原本路徑。
    bool kwin_cursor_requested = false;  ///< config.clientCursor（init 時存；探測恆 false）
    bool kwin_meta_enabled = false;      ///< B 開起來了（open_kwin_meta_stream 成功）
    int kwin_meta_node = 0;              ///< B 的 PipeWire node（capture() 重 ensure 時用）
    kwin_cursor_stream::selector_t kwin_selector;
    bool kwin_force_first_frame = false;  ///< 換來源後的第一張不被 is_buffer_redundant 當重複、damage 視為整張
    std::uint64_t kwin_switch_log_count = 0;
    std::chrono::steady_clock::time_point kwin_switch_log_at {};
    uint32_t framerate;
    static inline std::atomic<uint32_t> previous_height {0};
    static inline std::atomic<uint32_t> previous_width {0};
    static inline std::atomic<bool> stream_stopped {false};
    static inline std::atomic<bool> capture_running {false};
    std::shared_ptr<shared_state_t> shared_state;
  };
}  // namespace portal

namespace platf {
  std::shared_ptr<display_t> portal_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    using enum platf::mem_type_e;
    if (hwdevice_type != system && hwdevice_type != vaapi && hwdevice_type != cuda && hwdevice_type != vulkan) {
      BOOST_LOG(error) << "Could not initialize display with the given hw device type."sv;
      return nullptr;
    }

    auto portal = std::make_shared<portal::portal_t>();
    if (portal->init(hwdevice_type, display_name, config)) {
      return nullptr;
    }

    return portal;
  }

#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
  /// §FLAT-NVENC-444：KWin 虛擬螢幕的影像能不能直接給 CUDA。合成器用哪張卡在它執行期間不會變，問到就記住；問不到不記、下次再問。
  std::optional<bool> pipewire_cuda_dmabuf() {
    static std::mutex mtx;
    static std::optional<bool> cached;
    std::scoped_lock lk(mtx);
    if (!cached) {
      cached = portal::portal_t::query_cuda_dmabuf();
      if (cached) {
        BOOST_LOG(info) << "[VIPLE-FLAT-NVENC] virtual display capture for 4:4:4: "sv
                        << (*cached ? "GPU buffers, can be offered"sv : "memory buffers only (the compositor is not on the NVIDIA GPU), not offered"sv);
      }
    }
    return cached;
  }

  /// §LINUX-VDISP：擷取 KWin 虛擬螢幕。allow_create=false 時只接上已存在的（編碼器探測）。失敗回 nullptr，呼叫端退回原本的擷取。
  std::shared_ptr<display_t> kwin_virtual_display(mem_type_e hwdevice_type, const video::config_t &config, bool allow_create) {
    using enum platf::mem_type_e;
    if (hwdevice_type != system && hwdevice_type != vaapi && hwdevice_type != cuda && hwdevice_type != vulkan) {
      return nullptr;
    }
    const auto learned = fruc_display_learn::current();
    const bool learn_session = config.streamCapture && learned;
    const bool want_raise = learned && learned->raise;
    const double base_hz = kwin_vdisplay::logic::display_hz(config.framerate, config.framerateX100, config.flatFrucSrv != 0, config.flatFrucTriple);
    // 沒補幀也會有目標：觀看端鎖住更新率的場次（§VIEW-PHASE），開兩倍才有空間調擷取的時刻
    double hz = config.flatFrucSrv == 0 && learn_session && want_raise ?
                  base_hz * 2 :
                  kwin_vdisplay::logic::display_hz(config.framerate, config.framerateX100, config.flatFrucSrv != 0, config.flatFrucTriple, want_raise);
    const bool raise_applied = learn_session && want_raise && hz > base_hz * 1.5;
    // capture = kms 之類的設定下 portal_display_names() 從沒被呼叫過，pw_init 也就沒做；
    // 沒有它 pw_thread_loop_new 回 NULL，pipewire_t 一建構就崩潰（實測 SIGSEGV）
    static std::once_flag pw_once;
    std::call_once(pw_once, []() {
      pw_init(nullptr, nullptr);
    });
    // §LINUX-VDISP-ASYNC：要新建或改模式時在背景做，這裡立刻回去（編碼器先送黑畫面）；已有可用的虛擬螢幕才同步接上。
    // 只接上（探測）時不必背景：沒有就是沒有，立刻回 nullptr。
    const auto create_in_background = [&]() -> std::shared_ptr<display_t> {
      auto disp = std::make_shared<portal::portal_t>();
      if (raise_applied) {
        disp->set_learn_attempt(learned, hz, base_hz);
      }
      if (disp->init_kwin_async(hwdevice_type, config, kwin_vdisplay::acquire_async(config.width, config.height, hz, allow_create))) {
        return nullptr;
      }
      return disp;
    };
    if (allow_create && !kwin_vdisplay::can_attach_now(config.width, config.height, hz, allow_create)) {
      return create_in_background();
    }
    kwin_vdisplay::session_info_t session_info;
    auto lease = kwin_vdisplay::acquire(config.width, config.height, hz, allow_create, session_info);
    if (raise_applied) {
      if (!lease) {
        BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] the virtual display did not open at twice the stream rate; using the stream rate"sv;
        fruc_display_learn::unavailable(learned);
        hz = base_hz;
        lease = kwin_vdisplay::acquire(config.width, config.height, hz, allow_create, session_info);
      } else if (!kwin_vdisplay::logic::refresh_matches(session_info.hz, hz)) {
        BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] the virtual display came up at "sv << session_info.hz << " Hz instead of "sv << hz
                        << " Hz; using the stream rate"sv;
        fruc_display_learn::unavailable(learned);
        if (!kwin_vdisplay::logic::refresh_matches(session_info.hz, base_hz)) {
          lease->abandon();
          lease.reset();
          hz = base_hz;
          lease = kwin_vdisplay::acquire(config.width, config.height, hz, allow_create, session_info);
        } else {
          hz = base_hz;
        }
      } else {
        learned->raised = true;
      }
    }
    if (!lease) {
      return nullptr;
    }
    auto disp = std::make_shared<portal::portal_t>();
    if (disp->init_kwin(hwdevice_type, config, lease, session_info)) {
      lease->abandon();
      if (session_info.inplace) {
        // §KWIN-MODE-INPLACE：不算虛擬螢幕失敗。放掉（立刻收掉），馬上在背景改用關掉再建的做法建一次
        kwin_vdisplay::note_inplace_failure("cannot attach");
        disp.reset();
        lease.reset();
        return allow_create ? create_in_background() : nullptr;
      }
      kwin_vdisplay::note_failure();
      return nullptr;
    }
    kwin_vdisplay::note_success();  // §LINUX-VDISP-FALLBACK：接上了，連續失敗次數歸零
    return disp;
  }
#endif

  /// §DRM-BROKER：有沒有上次同意擷取時存下來的授權。沒有的話開 portal 會在主機的螢幕上問，而且一直等到有人回答
  bool portal_has_saved_permission() {
    portal::restore_token_t::load();
    return !portal::restore_token_t::empty();
  }

  std::vector<std::string> portal_display_names() {
    std::vector<std::string> display_names;
    auto dbus = std::make_shared<portal::dbus_t>();

    if (dbus->init() < 0) {
      return {};
    }

    pw_init(nullptr, nullptr);

    display_names.emplace_back("org.freedesktop.portal.Desktop");
    return display_names;
  }
}  // namespace platf
