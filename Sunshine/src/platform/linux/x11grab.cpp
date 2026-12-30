/**
 * @file src/platform/linux/x11grab.cpp
 * @brief Definitions for x11 capture.
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fstream>
#include <mutex>
#include <thread>

// plaform includes
#include <poll.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/X.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <xcb/shm.h>
#include <xcb/xfixes.h>

// local includes
#include "src/platform/linux/capture_delay.h"
#include "src/platform/linux/x11_damage_pace.h"
#include "cuda.h"
#include "graphics.h"
#include "misc.h"
#include "probe_identity.h"
#include "src/config.h"
#include "src/cursor_visibility.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/task_pool.h"
#include "src/video.h"
#include "vaapi.h"
#include "x11grab.h"

using namespace std::literals;

namespace platf {
  int load_xcb();
  int load_x11();

  namespace x11 {
#define _FN(x, ret, args) \
  typedef ret(*x##_fn) args; \
  static x##_fn x

    _FN(GetImage, XImage *, (Display * display, Drawable d, int x, int y, unsigned int width, unsigned int height, unsigned long plane_mask, int format));

    _FN(OpenDisplay, Display *, (_Xconst char *display_name));
    _FN(GetWindowAttributes, Status, (Display * display, Window w, XWindowAttributes *window_attributes_return));

    _FN(CloseDisplay, int, (Display * display));
    _FN(Free, int, (void *data));
    _FN(InitThreads, Status, (void) );

    namespace rr {
      _FN(GetScreenResources, XRRScreenResources *, (Display * dpy, Window window));
      _FN(GetOutputInfo, XRROutputInfo *, (Display * dpy, XRRScreenResources *resources, RROutput output));
      _FN(GetCrtcInfo, XRRCrtcInfo *, (Display * dpy, XRRScreenResources *resources, RRCrtc crtc));
      _FN(FreeScreenResources, void, (XRRScreenResources * resources));
      _FN(FreeOutputInfo, void, (XRROutputInfo * outputInfo));
      _FN(FreeCrtcInfo, void, (XRRCrtcInfo * crtcInfo));

      static int init() {
        static void *handle {nullptr};
        static bool funcs_loaded = false;

        if (funcs_loaded) {
          return 0;
        }

        if (!handle) {
          handle = dyn::handle({"libXrandr.so.2", "libXrandr.so"});
          if (!handle) {
            return -1;
          }
        }

        std::vector<std::tuple<dyn::apiproc *, const char *>> funcs {
          {(dyn::apiproc *) &GetScreenResources, "XRRGetScreenResources"},
          {(dyn::apiproc *) &GetOutputInfo, "XRRGetOutputInfo"},
          {(dyn::apiproc *) &GetCrtcInfo, "XRRGetCrtcInfo"},
          {(dyn::apiproc *) &FreeScreenResources, "XRRFreeScreenResources"},
          {(dyn::apiproc *) &FreeOutputInfo, "XRRFreeOutputInfo"},
          {(dyn::apiproc *) &FreeCrtcInfo, "XRRFreeCrtcInfo"},
        };

        if (dyn::load(handle, funcs)) {
          return -1;
        }

        funcs_loaded = true;
        return 0;
      }

    }  // namespace rr

    namespace fix {
      _FN(GetCursorImage, XFixesCursorImage *, (Display * dpy));

      static int init() {
        static void *handle {nullptr};
        static bool funcs_loaded = false;

        if (funcs_loaded) {
          return 0;
        }

        if (!handle) {
          handle = dyn::handle({"libXfixes.so.3", "libXfixes.so"});
          if (!handle) {
            return -1;
          }
        }

        std::vector<std::tuple<dyn::apiproc *, const char *>> funcs {
          {(dyn::apiproc *) &GetCursorImage, "XFixesGetCursorImage"},
        };

        if (dyn::load(handle, funcs)) {
          return -1;
        }

        funcs_loaded = true;
        return 0;
      }
    }  // namespace fix

    namespace dmg {
      // §X11-DAMAGE：libXdamage 只在執行期動態載入（同 libXrandr／libXfixes 的做法），
      // 載不到、查詢不到或建不起來都當成沒有這個擴充，照舊每格都抓，不新增必要的
      // 連結或 .deb 相依。簽名照 libXdamage 公開 ABI 自行宣告（Damage 是 XID），
      // 不 include <X11/extensions/Xdamage.h>，免得建置機要多裝該標頭的套件才能編。
      _FN(QueryExtension, int, (Display * display, int *event_base_return, int *error_base_return));
      _FN(Create, unsigned long, (Display * display, Drawable drawable, int level));
      _FN(Destroy, void, (Display * display, unsigned long damage));
      _FN(Subtract, void, (Display * display, unsigned long damage, unsigned long repair, unsigned long parts));

      /// XDamageReportNonEmpty（damagewire.h：Raw＝0、Delta＝1、BoundingBox＝2、NonEmpty＝3）
      constexpr int k_report_non_empty = 3;

      static int init() {
        static void *handle {nullptr};
        static bool funcs_loaded = false;

        if (funcs_loaded) {
          return 0;
        }

        if (!handle) {
          handle = dyn::handle({"libXdamage.so.1", "libXdamage.so"});
          if (!handle) {
            return -1;
          }
        }

        std::vector<std::tuple<dyn::apiproc *, const char *>> funcs {
          {(dyn::apiproc *) &QueryExtension, "XDamageQueryExtension"},
          {(dyn::apiproc *) &Create, "XDamageCreate"},
          {(dyn::apiproc *) &Destroy, "XDamageDestroy"},
          {(dyn::apiproc *) &Subtract, "XDamageSubtract"},
        };

        if (dyn::load(handle, funcs)) {
          return -1;
        }

        funcs_loaded = true;
        return 0;
      }
    }  // namespace dmg

    static int init() {
      static void *handle {nullptr};
      static bool funcs_loaded = false;

      if (funcs_loaded) {
        return 0;
      }

      if (!handle) {
        handle = dyn::handle({"libX11.so.6", "libX11.so"});
        if (!handle) {
          return -1;
        }
      }

      std::vector<std::tuple<dyn::apiproc *, const char *>> funcs {
        {(dyn::apiproc *) &GetImage, "XGetImage"},
        {(dyn::apiproc *) &OpenDisplay, "XOpenDisplay"},
        {(dyn::apiproc *) &GetWindowAttributes, "XGetWindowAttributes"},
        {(dyn::apiproc *) &Free, "XFree"},
        {(dyn::apiproc *) &CloseDisplay, "XCloseDisplay"},
        {(dyn::apiproc *) &InitThreads, "XInitThreads"},
      };

      if (dyn::load(handle, funcs)) {
        return -1;
      }

      funcs_loaded = true;
      return 0;
    }
  }  // namespace x11

  namespace xcb {
    static xcb_extension_t *shm_id;

    _FN(shm_get_image_reply, xcb_shm_get_image_reply_t *, (xcb_connection_t * c, xcb_shm_get_image_cookie_t cookie, xcb_generic_error_t **e));

    _FN(shm_get_image_unchecked, xcb_shm_get_image_cookie_t, (xcb_connection_t * c, xcb_drawable_t drawable, int16_t x, int16_t y, uint16_t width, uint16_t height, uint32_t plane_mask, uint8_t format, xcb_shm_seg_t shmseg, uint32_t offset));

    _FN(shm_attach, xcb_void_cookie_t, (xcb_connection_t * c, xcb_shm_seg_t shmseg, uint32_t shmid, uint8_t read_only));

    _FN(get_extension_data, xcb_query_extension_reply_t *, (xcb_connection_t * c, xcb_extension_t *ext));

    _FN(get_setup, xcb_setup_t *, (xcb_connection_t * c));
    _FN(disconnect, void, (xcb_connection_t * c));
    _FN(connection_has_error, int, (xcb_connection_t * c));
    _FN(connect, xcb_connection_t *, (const char *displayname, int *screenp));
    _FN(setup_roots_iterator, xcb_screen_iterator_t, (const xcb_setup_t *R));
    _FN(generate_id, std::uint32_t, (xcb_connection_t * c));

    int init_shm() {
      static void *handle {nullptr};
      static bool funcs_loaded = false;

      if (funcs_loaded) {
        return 0;
      }

      if (!handle) {
        handle = dyn::handle({"libxcb-shm.so.0", "libxcb-shm.so"});
        if (!handle) {
          return -1;
        }
      }

      std::vector<std::tuple<dyn::apiproc *, const char *>> funcs {
        {(dyn::apiproc *) &shm_id, "xcb_shm_id"},
        {(dyn::apiproc *) &shm_get_image_reply, "xcb_shm_get_image_reply"},
        {(dyn::apiproc *) &shm_get_image_unchecked, "xcb_shm_get_image_unchecked"},
        {(dyn::apiproc *) &shm_attach, "xcb_shm_attach"},
      };

      if (dyn::load(handle, funcs)) {
        return -1;
      }

      funcs_loaded = true;
      return 0;
    }

    int init() {
      static void *handle {nullptr};
      static bool funcs_loaded = false;

      if (funcs_loaded) {
        return 0;
      }

      if (!handle) {
        handle = dyn::handle({"libxcb.so.1", "libxcb.so"});
        if (!handle) {
          return -1;
        }
      }

      std::vector<std::tuple<dyn::apiproc *, const char *>> funcs {
        {(dyn::apiproc *) &get_extension_data, "xcb_get_extension_data"},
        {(dyn::apiproc *) &get_setup, "xcb_get_setup"},
        {(dyn::apiproc *) &disconnect, "xcb_disconnect"},
        {(dyn::apiproc *) &connection_has_error, "xcb_connection_has_error"},
        {(dyn::apiproc *) &connect, "xcb_connect"},
        {(dyn::apiproc *) &setup_roots_iterator, "xcb_setup_roots_iterator"},
        {(dyn::apiproc *) &generate_id, "xcb_generate_id"},
      };

      if (dyn::load(handle, funcs)) {
        return -1;
      }

      funcs_loaded = true;
      return 0;
    }

#undef _FN
  }  // namespace xcb

  void freeImage(XImage *);
  void freeX(XFixesCursorImage *);

  using xcb_connect_t = util::dyn_safe_ptr<xcb_connection_t, &xcb::disconnect>;
  using xcb_img_t = util::c_ptr<xcb_shm_get_image_reply_t>;

  using ximg_t = util::safe_ptr<XImage, freeImage>;
  using xcursor_t = util::safe_ptr<XFixesCursorImage, freeX>;

  using crtc_info_t = util::dyn_safe_ptr<_XRRCrtcInfo, &x11::rr::FreeCrtcInfo>;
  using output_info_t = util::dyn_safe_ptr<_XRROutputInfo, &x11::rr::FreeOutputInfo>;
  using screen_res_t = util::dyn_safe_ptr<_XRRScreenResources, &x11::rr::FreeScreenResources>;

  class shm_id_t {
  public:
    shm_id_t():
        id {-1} {
    }

    shm_id_t(int id):
        id {id} {
    }

    shm_id_t(shm_id_t &&other) noexcept:
        id(other.id) {
      other.id = -1;
    }

    ~shm_id_t() {
      if (id != -1) {
        shmctl(id, IPC_RMID, nullptr);
        id = -1;
      }
    }

    int id;
  };

  class shm_data_t {
  public:
    shm_data_t():
        data {(void *) -1} {
    }

    shm_data_t(void *data):
        data {data} {
    }

    shm_data_t(shm_data_t &&other) noexcept:
        data(other.data) {
      other.data = (void *) -1;
    }

    ~shm_data_t() {
      if ((std::uintptr_t) data != -1) {
        shmdt(data);
      }
    }

    void *data;
  };

  struct x11_img_t: public img_t {
    ximg_t img;
  };

  struct shm_img_t: public img_t {
    ~shm_img_t() override {
      delete[] data;
      data = nullptr;
    }
  };

  static void blend_cursor(Display *display, img_t &img, int offsetX, int offsetY) {
    xcursor_t overlay {x11::fix::GetCursorImage(display)};

    if (!overlay) {
      BOOST_LOG(error) << "Couldn't get cursor from XFixesGetCursorImage"sv;
      return;
    }

    // §BROWSER-CURSOR：X11 的程式把游標換成全透明的圖來藏
    cursor_visibility::g_captured.store(!cursor_visibility::blank_argb(overlay->pixels, overlay->width, overlay->height, overlay->width), cursor_visibility::clock_ms());

    overlay->x -= overlay->xhot;
    overlay->y -= overlay->yhot;

    overlay->x -= offsetX;
    overlay->y -= offsetY;

    overlay->x = std::max((short) 0, overlay->x);
    overlay->y = std::max((short) 0, overlay->y);

    auto pixels = (int *) img.data;

    auto screen_height = img.height;
    auto screen_width = img.width;

    auto delta_height = std::min<uint16_t>(overlay->height, std::max(0, screen_height - overlay->y));
    auto delta_width = std::min<uint16_t>(overlay->width, std::max(0, screen_width - overlay->x));
    for (auto y = 0; y < delta_height; ++y) {
      auto overlay_begin = &overlay->pixels[y * overlay->width];
      auto overlay_end = &overlay->pixels[y * overlay->width + delta_width];

      auto pixels_begin = &pixels[(y + overlay->y) * (img.row_pitch / img.pixel_pitch) + overlay->x];

      std::for_each(overlay_begin, overlay_end, [&](long pixel) {
        int *pixel_p = (int *) &pixel;

        auto colors_in = (uint8_t *) pixels_begin;

        auto alpha = (*(uint *) pixel_p) >> 24u;
        if (alpha == 255) {
          *pixels_begin = *pixel_p;
        } else {
          auto colors_out = (uint8_t *) pixel_p;
          colors_in[0] = colors_out[0] + (colors_in[0] * (255 - alpha) + 255 / 2) / 255;
          colors_in[1] = colors_out[1] + (colors_in[1] * (255 - alpha) + 255 / 2) / 255;
          colors_in[2] = colors_out[2] + (colors_in[2] * (255 - alpha) + 255 / 2) / 255;
        }
        ++pixels_begin;
      });
    }
  }

  struct x11_attr_t: public display_t {
    platf::capture_delay_t delay;
    std::uint32_t host_refresh_x100_ = 0;  // §VIEW-PHASE 第二輪：init 算出的主機更新率 ×100

    // §FPS-CHANGE-LINUX：編碼執行緒呼叫，擷取下一次排程就照新的間隔
    void set_client_frame_rate(int fps) override {
      view_phase_reset();  // §VIEW-PHASE 第二輪：換幀率，控制器乾淨重來
      delay.set_fps(fps);
    }

    // §VIEW-PHASE 第二輪：更新率在 init 時從已取得的 CRTC mode 算出（見下方），拿不到就 0
    std::uint32_t host_refresh_x100() override {
      return host_refresh_x100_;
    }

    // §X11-DAMAGE：damage 有在把關（portal 同款事件驅動）時回 true。
    // 讓編碼端的最低幀率與統計判定知道「沒畫面是內容沒動」，不是擷取卡住。
    bool is_event_driven() override {
      return damage_active_.load(std::memory_order_relaxed);
    }

    x11::xdisplay_t xdisplay;
    Window xwindow;
    XWindowAttributes xattr;

    // §X11-DAMAGE：damage 監看用自己的連線，事件只進這條連線的佇列，
    // 不跟 xdisplay 的 refresh／GetImage 搶同一個佇列（shm 另有 shm_xdisplay 同理）。
    x11::xdisplay_t damage_display;
    unsigned long damage_id = 0;
    int damage_event_base = -1;
    bool damage_ready_ = false;
    bool damage_broken_ = false;
    int damage_unavailable_reason_ = 0;  // 0＝可用，1＝函式庫，2＝連線，3＝擴充，4＝建立
    std::atomic<bool> damage_active_ {false};  // 編碼執行緒經 is_event_driven() 讀
    x11_damage_pace::sample_t sample_baseline_[2];
    bool sample_valid_[2] = {false, false};
    bool sample_cursor_ = false;
    bool sample_cursor_valid_ = false;

    /// 游標指紋：位置、圖案大小、熱點、序號與像素雜湊。欄位全沿用 blend_cursor／
    /// cursor_t::capture 已經在用的 XFixesCursorImage 欄位；移動不一定產生 damage，
    /// 所以要畫游標時另外比這一組（見 cursor_fingerprint()）。
    struct cursor_fp_t {
      bool valid = false;
      unsigned long serial = 0;
      int x = 0;
      int y = 0;
      int w = 0;
      int h = 0;
      int xhot = 0;
      int yhot = 0;
      std::uint32_t hash = 0;

      bool operator==(const cursor_fp_t &) const = default;
    };

    cursor_fp_t cursor_baseline_;
    bool cursor_baseline_valid_ = false;
    // §REVIEW-1215 R010：shm 的 delayed_refresh 在 task_pool 執行緒寫 xattr，擷取執行緒同時讀；用 mutex 保護 xattr。
    std::mutex xattr_mutex;

    mem_type_e mem_type;

    /**
     * Last X (NOT the streamed monitor!) size.
     * This way we can trigger reinitialization if the dimensions changed while streaming
     */
    // int env_width, env_height;

    x11_attr_t(mem_type_e mem_type):
        xdisplay {x11::OpenDisplay(nullptr)},
        xwindow {},
        xattr {},
        mem_type {mem_type} {
      x11::InitThreads();
    }

    ~x11_attr_t() override {
      if (damage_id != 0 && damage_display && x11::dmg::Destroy) {
        x11::dmg::Destroy(damage_display.get(), damage_id);
      }
      damage_id = 0;
    }

    /**
     * @brief 開一條自己的連線訂閱根視窗的 damage（XDamageReportNonEmpty）。
     * 任何一步失敗都只記原因後放棄：擷取照舊每格都抓（完全照改之前的做法），
     * 不讓「沒有這個擴充」變成「沒有畫面」。
     */
    bool setup_damage() {
      damage_unavailable_reason_ = 0;
      if (x11::dmg::init()) {
        damage_unavailable_reason_ = 1;
        return false;
      }

      damage_display.reset(x11::OpenDisplay(nullptr));
      if (!damage_display) {
        damage_unavailable_reason_ = 2;
        return false;
      }

      int event_base = -1;
      int error_base = -1;
      if (!x11::dmg::QueryExtension(damage_display.get(), &event_base, &error_base)) {
        damage_unavailable_reason_ = 3;
        damage_display.reset();
        return false;
      }

      damage_id = x11::dmg::Create(damage_display.get(), DefaultRootWindow(damage_display.get()), x11::dmg::k_report_non_empty);
      if (damage_id == 0) {
        damage_unavailable_reason_ = 4;
        damage_display.reset();
        return false;
      }

      damage_event_base = event_base;
      damage_ready_ = true;
      damage_active_.store(true, std::memory_order_relaxed);
      return true;
    }

    int damage_fd() const {
      return damage_ready_ && damage_display ? ConnectionNumber(damage_display.get()) : -1;
    }

    /**
     * @brief 非阻塞地把佇列裡的 damage 事件摘完。摘到就立刻 Subtract 清空並重新武裝，
     * 之後的新變化才會再 firing 一次（NonEmpty 只在空→非空時通知）；
     * 在抓圖之前就清空，抓圖途中到的變化不會被清掉，會留在下一輪。
     * @return 有沒有看到這顆 damage 的通知事件
     */
    bool drain_damage_events(bool &connection_error) {
      connection_error = false;
      const int fd = damage_fd();
      if (fd < 0 || damage_broken_ || damage_id == 0) {
        return false;
      }

      // 只用來先擋掉死連線（碰 Xlib 會結束行程）。有沒有事件看 XPending：XSync 會把事件收進 Xlib 自己的佇列，fd 上看不到
      pollfd pfd {};
      pfd.fd = fd;
      pfd.events = POLLIN;
      if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        connection_error = true;
        damage_broken_ = true;
        return false;
      }

      bool seen = false;
      for (int i = 0; i < 1024; ++i) {
        if (XPending(damage_display.get()) <= 0) {
          break;
        }
        XEvent ev {};
        XNextEvent(damage_display.get(), &ev);
        if (ev.type == damage_event_base) {
          seen = true;
        }
      }
      if (seen) {
        // 一定要等伺服器做完才去抓圖：Xlib 只是先排著，不送出去就不會再收到通知；而抓圖走另一條連線，
        // 順序反過來時，抓完到清空之間的變化會被一起清掉
        x11::dmg::Subtract(damage_display.get(), damage_id, None, None);
        XSync(damage_display.get(), False);
      }
      return seen;
    }

    /// 到這一刻為止有沒有 damage（先跟伺服器對過一次，已經發生的一定看得到）
    bool damage_until_now() {
      if (damage_fd() < 0 || damage_broken_) {
        return false;
      }
      XSync(damage_display.get(), False);
      bool connection_error = false;
      return drain_damage_events(connection_error);
    }

    /// 在 damage 連線上等 timeout。回 1＝有資料可讀，0＝逾時或被訊號打斷，-1＝連線出錯。
    int wait_damage(std::chrono::nanoseconds timeout) {
      const int fd = damage_fd();
      if (fd < 0 || damage_broken_) {
        return -1;
      }
      if (XEventsQueued(damage_display.get(), QueuedAlready) > 0) {
        return 1;
      }

      pollfd pfd {};
      pfd.fd = fd;
      pfd.events = POLLIN;
      // poll 只到毫秒，進位會讓每一張都晚零點幾毫秒
      const auto ns = std::clamp<std::int64_t>(timeout.count(), 0, 60'000'000'000);
      const timespec ts {static_cast<time_t>(ns / 1'000'000'000), static_cast<long>(ns % 1'000'000'000)};
      const int pr = ppoll(&pfd, 1, &ts, nullptr);
      if (pr > 0) {
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
          damage_broken_ = true;
          return -1;
        }
        return (pfd.revents & POLLIN) ? 1 : 0;
      }
      if (pr == 0 || errno == EINTR) {
        return 0;
      }
      damage_broken_ = true;
      return -1;
    }

    /// 讀一次現在的游標指紋（XFixesGetCursorImage）。拿不到就回 valid＝false，
    /// 呼叫端當作沒看到變化，不為了游標去誤判整場。
    cursor_fp_t cursor_fingerprint() {
      cursor_fp_t fp;
      xcursor_t overlay {x11::fix::GetCursorImage(xdisplay.get())};
      if (!overlay) {
        return fp;
      }

      // 圖案像素雜湊：位置與序號之外，換圖案也要抓得到（serial 之外多一層保險）。
      std::uint32_t hash = 2166136261u;
      const auto count = static_cast<std::size_t>(overlay->width) * static_cast<std::size_t>(overlay->height);
      for (std::size_t i = 0; i < count; ++i) {
        hash ^= static_cast<std::uint32_t>(overlay->pixels[i]);
        hash *= 16777619u;
      }

      fp.valid = true;
      fp.serial = overlay->cursor_serial;
      fp.x = overlay->x;
      fp.y = overlay->y;
      fp.w = overlay->width;
      fp.h = overlay->height;
      fp.xhot = overlay->xhot;
      fp.yhot = overlay->yhot;
      fp.hash = hash;
      return fp;
    }

    void clear_damage_baselines() {
      sample_valid_[0] = sample_valid_[1] = false;
      sample_cursor_valid_ = false;
      cursor_baseline_valid_ = false;
    }

    /// 從這一張畫面重算兩個 phase 的取樣基準（交付與保險抓到的那張都一樣要更新）。
    void update_sample_baselines(const img_t &img, bool cursor_now) {
      for (int phase = 0; phase < 2; ++phase) {
        sample_baseline_[phase] = x11_damage_pace::make_sample(img.data, img.width, img.height, img.row_pitch, img.pixel_pitch, phase);
        sample_valid_[phase] = sample_baseline_[phase].valid();
      }
      sample_cursor_ = cursor_now;
      sample_cursor_valid_ = sample_valid_[0] || sample_valid_[1];
    }

    /// 這一張與同 phase 基準的取樣不同嗎。沒有基準或這張取不到樣本就回沒有不同
    /// （第一張由交付路徑建立基準，保險路徑不拿它誤判漏事件）。
    bool sample_differs(const img_t &img, int phase) {
      if (phase < 0 || phase > 1 || !sample_valid_[phase]) {
        return false;
      }
      const auto now = x11_damage_pace::make_sample(img.data, img.width, img.height, img.row_pitch, img.pixel_pitch, phase);
      if (!now.valid()) {
        return false;
      }
      return x11_damage_pace::samples_differ(sample_baseline_[phase], now);
    }

    /// 抓圖之後的游標基準：拿到的那張畫面裡混的就是這一刻的游標。
    void update_cursor_baseline(bool cursor_now) {
      if (!cursor_now) {
        cursor_baseline_valid_ = false;
        return;
      }
      if (const auto fp = cursor_fingerprint(); fp.valid) {
        cursor_baseline_ = fp;
        cursor_baseline_valid_ = true;
      }
    }

    int init(const std::string &display_name, const ::video::config_t &config) {
      if (!xdisplay) {
        BOOST_LOG(error) << "Could not open X11 display"sv;
        return -1;
      }

      delay = std::chrono::nanoseconds {1s} / config.framerate;

      xwindow = DefaultRootWindow(xdisplay.get());

      refresh();
      int attr_width = 0;
      int attr_height = 0;
      get_dimensions(attr_width, attr_height);

      int streamedMonitor = -1;
      if (!display_name.empty()) {
        streamedMonitor = (int) util::from_view(display_name);
      }

      if (streamedMonitor != -1) {
        BOOST_LOG(info) << "Configuring selected display ("sv << streamedMonitor << ") to stream"sv;
        screen_res_t screenr {x11::rr::GetScreenResources(xdisplay.get(), xwindow)};
        // §REVIEW-1103：沒有 RandR 擴充時回 NULL
        if (!screenr) {
          BOOST_LOG(error) << "XRRGetScreenResources failed; cannot select display ["sv << streamedMonitor << ']';
          return -1;
        }
        int output = screenr->noutput;

        output_info_t result;
        int monitor = 0;
        for (int x = 0; x < output; ++x) {
          output_info_t out_info {x11::rr::GetOutputInfo(xdisplay.get(), screenr.get(), screenr->outputs[x])};
          if (out_info) {
            if (monitor++ == streamedMonitor) {
              result = std::move(out_info);
              break;
            }
          }
        }

        if (!result) {
          BOOST_LOG(error) << "Could not stream display number ["sv << streamedMonitor << "], there are only ["sv << monitor << "] displays."sv;
          return -1;
        }

        if (result->crtc) {
          crtc_info_t crt_info {x11::rr::GetCrtcInfo(xdisplay.get(), screenr.get(), result->crtc)};
          // §REVIEW-1215 R010：XRRGetCrtcInfo 在輸出設定變動／無效 CRTC 時會回 NULL，不可直接解參考。
          if (!crt_info) {
            BOOST_LOG(error) << "Could not get CRTC info for display ["sv << streamedMonitor << ']';
            return -1;
          }
          BOOST_LOG(info)
            << "Streaming display: "sv << result->name << " with res "sv << crt_info->width << 'x' << crt_info->height << " offset by "sv << crt_info->x << 'x' << crt_info->y;

          width = crt_info->width;
          height = crt_info->height;
          offset_x = crt_info->x;
          offset_y = crt_info->y;

          // §VIEW-PHASE 第二輪：更新率從已取得的 ScreenResources mode 資訊算
          // （dotClock／(hTotal×vTotal)），不新增查詢；找不到就維持 0＝不調。
          for (int i = 0; i < screenr->nmode; ++i) {
            const auto &mode = screenr->modes[i];
            if (mode.id == crt_info->mode && mode.hTotal > 0 && mode.vTotal > 0 && mode.dotClock > 0) {
              const auto total = static_cast<std::uint64_t>(mode.hTotal) * mode.vTotal;
              host_refresh_x100_ = static_cast<std::uint32_t>(((static_cast<std::uint64_t>(mode.dotClock) * 100) + total / 2) / total);
              break;
            }
          }
        } else {
          BOOST_LOG(warning) << "Couldn't get requested display info, defaulting to recording entire virtual desktop"sv;
          width = attr_width;
          height = attr_height;
        }
      } else {
        width = attr_width;
        height = attr_height;
      }

      env_width = attr_width;
      env_height = attr_height;

      // §X11-DAMAGE：訂閱 damage 失敗只代表照舊每格抓，不讓 init 失敗。
      setup_damage();

      return 0;
    }

    /**
     * Called when the display attributes should change.
     */
    void refresh() {
      // §REVIEW-1215 R010：先寫進區域變數再上鎖更新 xattr，避免和擷取執行緒的讀取競爭。
      XWindowAttributes attr {};
      if (x11::GetWindowAttributes(xdisplay.get(), xwindow, &attr)) {
        std::lock_guard<std::mutex> lock(xattr_mutex);
        xattr = attr;
      }
    }

    void get_dimensions(int &out_width, int &out_height) {
      std::lock_guard<std::mutex> lock(xattr_mutex);
      out_width = xattr.width;
      out_height = xattr.height;
    }

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      return run_capture_loop(push_captured_image_cb, pull_free_image_cb, cursor,
                              [this](const pull_free_image_cb_t &pull, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cur) {
                                return snapshot(pull, img_out, timeout, cur);
                              });
    }

    /**
     * @brief §X11-DAMAGE：一般 X11 與 SHM 共用的擷取迴圈（snapshot 由呼叫端傳入）。
     *
     * 照舊的格線在，直接在格線前面等 damage 事件（poll 在自己的連線上）：
     * 還沒到下一格就醒來的是事件，先記著，到幀率上限就抓，不多等一格；
     * 沒事件就到格線略過，保險時刻到就抓一張取樣比對。沒有 damage 或已
     * 確認漏報時回到原本的睡到格線、抓一張、交付，逐項相同。
     * 沒新畫面時保險那張照 portal／KMS 的約定以 timeout 的身份回報：
     * pull_free_image_cb 拿緩衝、push_captured_image_cb(..., false)；
     * 有新畫面才 push(..., true)，frame_timestamp 沿用 snapshot 寫的那個。
     */
    template<typename SnapshotFn>
    capture_e run_capture_loop(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor, SnapshotFn &&snapshot_fn) {
      using namespace x11_damage_pace;
      using steady = std::chrono::steady_clock;

      view_phase_reset();  // §VIEW-PHASE 第二輪：擷取（重新）開始，控制器乾淨重來

      pace_t pace;
      pace.reset(damage_ready_ && !damage_broken_ ? mode_e::active : mode_e::unavailable, steady::now());
      damage_active_.store(pace.active(), std::memory_order_relaxed);
      clear_damage_baselines();
      bool have_grabbed = false;
      int insurance_phase = 0;

      const auto mode_name = [](mode_e mode) -> std::string_view {
        switch (mode) {
          case mode_e::active:
            return "active"sv;
          case mode_e::fallback_all:
            return "fallback_all"sv;
          case mode_e::unavailable:
            return "unavailable"sv;
        }
        return "unknown"sv;
      };

      // 結束一行：所有離開路徑都走這裡（push 回 false、reinit、error 都一樣）。
      auto finish_guard = util::fail_guard([&] {
        BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] capture stopped mode="sv << mode_name(pace.mode());
      });

      if (pace.active()) {
        BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] damage-gated capture started insuranceMs="sv << k_insurance.count();
      } else {
        const char *why = "unavailable";
        switch (damage_unavailable_reason_) {
          case 1:
            why = "libXdamage not loaded";
            break;
          case 2:
            why = "could not open damage display";
            break;
          case 3:
            why = "XDamageQueryExtension failed";
            break;
          case 4:
            why = "XDamageCreate failed";
            break;
          default:
            break;
        }
        BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] grabbing every frame (damage unavailable: "sv << why << ')';
      }

      const auto maybe_log_stats = [&](steady::time_point now) {
        stats_t st;
        if (pace.take_stats_if_due(now, st)) {
          BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] stats grabbed="sv << st.grabbed << " skipped="sv << st.skipped
                          << " insurance="sv << st.insurance << " insuranceDiff="sv << st.insurance_diff << " mode="sv << mode_name(pace.mode());
        }
      };

      struct grab_result_t {
        enum class kind_e {
          delivered,
          same,
          exit_ok,
          exit_status,
        } kind;
        capture_e status;
      };

      // 交付路徑：抓一張、更新基準（取樣與游標）、push(true)。
      const auto do_delivered_grab = [&]() -> grab_result_t {
        const auto at = steady::now();
        std::shared_ptr<platf::img_t> img_out;
        const auto status = snapshot_fn(pull_free_image_cb, img_out, 1000ms, *cursor);
        switch (status) {
          case platf::capture_e::reinit:
          case platf::capture_e::error:
          case platf::capture_e::interrupted:
            return {grab_result_t::kind_e::exit_status, status};
          case platf::capture_e::timeout:
            if (!push_captured_image_cb(std::move(img_out), false)) {
              return {grab_result_t::kind_e::exit_ok, capture_e::ok};
            }
            return {grab_result_t::kind_e::same, status};
          case platf::capture_e::ok:
            break;
          default:
            BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
            return {grab_result_t::kind_e::exit_status, status};
        }

        if (!img_out) {
          BOOST_LOG(error) << "X11 snapshot reported ok without an image"sv;
          return {grab_result_t::kind_e::exit_status, capture_e::error};
        }

        have_grabbed = true;
        if (pace.active()) {
          update_sample_baselines(*img_out, *cursor);
          update_cursor_baseline(*cursor);
          if (!sample_valid_[0] && !sample_valid_[1]) {
            // 取不到樣本就沒辦法驗漏事件：這一場不賭，改回每格都抓。
            if (pace.force_fallback()) {
              damage_active_.store(false, std::memory_order_relaxed);
              BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] frame sampling unavailable; falling back to grabbing every frame for this session"sv;
            }
          }
        }
        pace.note_delivered(at, delay.get());
        if (!push_captured_image_cb(std::move(img_out), true)) {
          return {grab_result_t::kind_e::exit_ok, capture_e::ok};
        }
        return {grab_result_t::kind_e::delivered, status};
      };

      // 保險路徑：抓一張比取樣。相同就 push(false) 當 timeout 心跳；
      // 不同代表漏事件：這一張照樣交付，整場改回每格抓並印一行。
      const auto do_insurance_grab = [&]() -> grab_result_t {
        const auto at = steady::now();
        pace.note_insurance_grab(at);
        const auto cursor_before = cursor_baseline_;
        const bool cursor_known = cursor_baseline_valid_;

        std::shared_ptr<platf::img_t> img_out;
        const auto status = snapshot_fn(pull_free_image_cb, img_out, 1000ms, *cursor);
        switch (status) {
          case platf::capture_e::reinit:
          case platf::capture_e::error:
          case platf::capture_e::interrupted:
            return {grab_result_t::kind_e::exit_status, status};
          case platf::capture_e::timeout:
            if (!push_captured_image_cb(std::move(img_out), false)) {
              return {grab_result_t::kind_e::exit_ok, capture_e::ok};
            }
            return {grab_result_t::kind_e::same, status};
          case platf::capture_e::ok:
            break;
          default:
            BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
            return {grab_result_t::kind_e::exit_status, status};
        }

        if (!img_out) {
          BOOST_LOG(error) << "X11 snapshot reported ok without an image"sv;
          return {grab_result_t::kind_e::exit_status, capture_e::error};
        }

        have_grabbed = true;
        const int phase = insurance_phase++ & 1;
        const bool diff = sample_differs(*img_out, phase);
        // 游標開關剛換過時畫素不同是游標造成的，不拿它判定漏事件（基準會更新）。
        const bool cursor_toggled = sample_cursor_valid_ && (*cursor != sample_cursor_);
        update_sample_baselines(*img_out, *cursor);
        update_cursor_baseline(*cursor);

        // 變化剛好在這次抓的時候發生：通知其實有來（或只是游標動了），不是漏報
        const bool reported = diff && damage_until_now();
        const bool cursor_moved = *cursor && cursor_known && !(cursor_before == cursor_baseline_);
        if (diff && !cursor_toggled && !reported && !cursor_moved) {
          if (pace.note_insurance_diff(at, delay.get())) {
            damage_active_.store(false, std::memory_order_relaxed);
            BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] frame changed without a damage event; falling back to grabbing every frame for this session"sv;
          }
          if (!push_captured_image_cb(std::move(img_out), true)) {
            return {grab_result_t::kind_e::exit_ok, capture_e::ok};
          }
          return {grab_result_t::kind_e::delivered, status};
        }
        if (diff) {
          pace.note_delivered(at, delay.get());
          if (reported) {
            pace.mark_pending();
          }
          if (!push_captured_image_cb(std::move(img_out), true)) {
            return {grab_result_t::kind_e::exit_ok, capture_e::ok};
          }
          return {grab_result_t::kind_e::delivered, status};
        }

        if (!push_captured_image_cb(std::move(img_out), false)) {
          return {grab_result_t::kind_e::exit_ok, capture_e::ok};
        }
        return {grab_result_t::kind_e::same, status};
      };

      auto next_frame = steady::now();
      sleep_overshoot_logger.reset();

      while (true) {
        // §VIEW-PHASE：這一格先把節拍原點移 delta，之後照常累加；
        // 觀看端沒協商到時 view_phase_step() 恆為 0，行為與以前逐項相同。
        // 只在格線迴圈頂端呼叫一次（保險抓取不是格線，不呼叫）。
        next_frame += std::chrono::microseconds(view_phase_step());
        const auto tick_at = next_frame;

        enum class outcome_e {
          grab,
          skip,
          already_delivered,
        };
        auto outcome = outcome_e::skip;

        while (true) {
          const auto now = steady::now();

          bool damage_seen = false;
          if (pace.active()) {
            bool connection_error = false;
            damage_seen = drain_damage_events(connection_error);
            if (connection_error && pace.force_fallback()) {
              damage_active_.store(false, std::memory_order_relaxed);
              BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] damage connection lost; falling back to grabbing every frame for this session"sv;
            }
          }

          bool cursor_changed = false;
          if (pace.active() && *cursor) {
            if (!cursor_baseline_valid_) {
              // 已抓過但游標基準還沒建立（例如串流中途才要畫游標）：強制抓一張建立。
              cursor_changed = have_grabbed;
            } else if (const auto fp = cursor_fingerprint(); fp.valid) {
              cursor_changed = !(fp == cursor_baseline_);
            }
          }

          const auto dec = pace.decide(now, delay.get(), tick_at, damage_seen, cursor_changed);
          if (dec.action == action_e::grab) {
            outcome = outcome_e::grab;
            break;
          }
          if (dec.action == action_e::insurance) {
            const auto res = do_insurance_grab();
            if (res.kind == grab_result_t::kind_e::exit_ok) {
              return capture_e::ok;
            }
            if (res.kind == grab_result_t::kind_e::exit_status) {
              return res.status;
            }
            maybe_log_stats(steady::now());
            if (res.kind == grab_result_t::kind_e::delivered) {
              outcome = outcome_e::already_delivered;
              break;
            }
            continue;
          }
          if (dec.action == action_e::skip) {
            outcome = outcome_e::skip;
            break;
          }

          const auto wait_until = dec.wake_at;
          const auto wait_now = steady::now();
          if (wait_until <= wait_now) {
            std::this_thread::sleep_for(1ms);
            continue;
          }

          const bool ends_at_tick = wait_until == tick_at;
          if (ends_at_tick) {
            sleep_overshoot_logger.first_point(tick_at);
          }
          if (pace.active()) {
            if (wait_damage(wait_until - wait_now) < 0 && pace.force_fallback()) {
              damage_active_.store(false, std::memory_order_relaxed);
              BOOST_LOG(info) << "[VIPLE-X11-DAMAGE] damage connection lost; falling back to grabbing every frame for this session"sv;
            }
          } else {
            std::this_thread::sleep_for(wait_until - wait_now);
          }
          if (ends_at_tick && steady::now() >= tick_at) {
            sleep_overshoot_logger.second_point_now_and_log();
          }
        }

        const auto after_wait = steady::now();

        // 格線往後推一格；已經落後很多（時鐘很久沒叫）就從現在重算，不補抓。
        next_frame = tick_at + delay.get();
        if (next_frame < after_wait) {
          next_frame = after_wait + delay.get();
        }

        if (outcome == outcome_e::skip) {
          maybe_log_stats(after_wait);
          continue;
        }
        if (outcome == outcome_e::already_delivered) {
          maybe_log_stats(after_wait);
          continue;
        }

        const bool early = after_wait < tick_at;
        const auto res = do_delivered_grab();
        if (res.kind == grab_result_t::kind_e::exit_ok) {
          return capture_e::ok;
        }
        if (res.kind == grab_result_t::kind_e::exit_status) {
          return res.status;
        }
        if (early) {
          // 提早的那張算數：下一格從這張交付的時刻起算一格，間距不變密。
          next_frame = after_wait + delay.get();
        }
        maybe_log_stats(steady::now());
      }
    }

    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor) {
      refresh();

      // The whole X server changed, so we must reinit everything
      int current_width = 0;
      int current_height = 0;
      get_dimensions(current_width, current_height);
      if (current_width != env_width || current_height != env_height) {
        BOOST_LOG(warning) << "X dimensions changed in non-SHM mode, request reinit"sv;
        return capture_e::reinit;
      }

      if (!pull_free_image_cb(img_out)) {
        return platf::capture_e::interrupted;
      }
      auto img = (x11_img_t *) img_out.get();

      XImage *x_img {x11::GetImage(xdisplay.get(), xwindow, offset_x, offset_y, width, height, AllPlanes, ZPixmap)};
      // §REVIEW-1103：擷取範圍超出視窗（解析度剛變小）時 XGetImage 回 NULL
      if (!x_img) {
        BOOST_LOG(warning) << "XGetImage failed; reinitializing capture"sv;
        return capture_e::reinit;
      }
      img->frame_timestamp = std::chrono::steady_clock::now();

      img->width = x_img->width;
      img->height = x_img->height;
      img->data = (uint8_t *) x_img->data;
      img->row_pitch = x_img->bytes_per_line;
      img->pixel_pitch = x_img->bits_per_pixel / 8;
      img->img.reset(x_img);

      if (cursor) {
        blend_cursor(xdisplay.get(), *img, offset_x, offset_y);
      }

      return capture_e::ok;
    }

    std::shared_ptr<img_t> alloc_img() override {
      return std::make_shared<x11_img_t>();
    }

    std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
      // §X11-DAMAGE：damage 有在把關時畫面靜止就不送新張，與 portal 同樣告訴
      // 協力補幀的自動停用：節拍由內容決定，不要看出幀間隔來停用。
      const auto content_paced = [this](std::unique_ptr<avcodec_encode_device_t> dev) {
        if (dev && damage_active_.load(std::memory_order_relaxed)) {
          dev->flat_mv_content_paced = true;
        }
        return dev;
      };

#ifdef SUNSHINE_BUILD_VAAPI
      if (mem_type == mem_type_e::vaapi) {
        return content_paced(va::make_avcodec_encode_device(width, height, false));
      }
#endif

#ifdef SUNSHINE_BUILD_CUDA
      if (mem_type == mem_type_e::cuda) {
        return content_paced(cuda::make_avcodec_encode_device(width, height, false));
      }
#endif

      return content_paced(std::make_unique<avcodec_encode_device_t>());
    }

    // §PROBE-CACHE-2D：X11 擷取（含 shm）給編碼器的是 CPU 像素，畫面在哪張卡與探測結果無關，只用整組顯示卡當鍵
    std::string probe_adapter_identity() override {
      return probe_identity::report(probe_identity::for_backend("x11"sv, (int) mem_type, "mem"sv));
    }

    int dummy_img(img_t *img) override {
      // TODO: stop cheating and give black image
      if (!img) {
        return -1;
      };
      auto pull_dummy_img_callback = [&img](std::shared_ptr<platf::img_t> &img_out) -> bool {
        img_out = img->shared_from_this();
        return true;
      };
      std::shared_ptr<platf::img_t> img_out;
      snapshot(pull_dummy_img_callback, img_out, 0s, true);
      return 0;
    }
  };

  struct shm_attr_t: public x11_attr_t {
    x11::xdisplay_t shm_xdisplay;  // Prevent race condition with x11_attr_t::xdisplay
    xcb_connect_t xcb;
    xcb_screen_t *display;
    std::uint32_t seg;

    shm_id_t shm_id;

    shm_data_t data;

    task_pool_util::TaskPool::task_id_t refresh_task_id;

    void delayed_refresh() {
      refresh();

      refresh_task_id = task_pool.pushDelayed(&shm_attr_t::delayed_refresh, 2s, this).task_id;
    }

    shm_attr_t(mem_type_e mem_type):
        x11_attr_t(mem_type),
        shm_xdisplay {x11::OpenDisplay(nullptr)} {
      refresh_task_id = task_pool.pushDelayed(&shm_attr_t::delayed_refresh, 2s, this).task_id;
    }

    ~shm_attr_t() override {
      while (!task_pool.cancel(refresh_task_id));
    }

    capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      return run_capture_loop(push_captured_image_cb, pull_free_image_cb, cursor,
                              [this](const pull_free_image_cb_t &pull, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cur) {
                                return snapshot(pull, img_out, timeout, cur);
                              });
    }

    capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor) {
      // The whole X server changed, so we must reinit everything
      int current_width = 0;
      int current_height = 0;
      get_dimensions(current_width, current_height);
      if (current_width != env_width || current_height != env_height) {
        BOOST_LOG(warning) << "X dimensions changed in SHM mode, request reinit"sv;
        return capture_e::reinit;
      } else {
        auto img_cookie = xcb::shm_get_image_unchecked(xcb.get(), display->root, offset_x, offset_y, width, height, ~0, XCB_IMAGE_FORMAT_Z_PIXMAP, seg, 0);
        auto frame_timestamp = std::chrono::steady_clock::now();

        xcb_img_t img_reply {xcb::shm_get_image_reply(xcb.get(), img_cookie, nullptr)};
        if (!img_reply) {
          BOOST_LOG(error) << "Could not get image reply"sv;
          return capture_e::reinit;
        }

        if (!pull_free_image_cb(img_out)) {
          return platf::capture_e::interrupted;
        }

        std::copy_n((std::uint8_t *) data.data, frame_size(), img_out->data);
        img_out->frame_timestamp = frame_timestamp;

        if (cursor) {
          blend_cursor(shm_xdisplay.get(), *img_out, offset_x, offset_y);
        }

        return capture_e::ok;
      }
    }

    std::shared_ptr<img_t> alloc_img() override {
      auto img = std::make_shared<shm_img_t>();
      img->width = width;
      img->height = height;
      img->pixel_pitch = 4;
      img->row_pitch = img->pixel_pitch * width;
      img->data = new std::uint8_t[height * img->row_pitch];

      return img;
    }

    int dummy_img(platf::img_t *img) override {
      return 0;
    }

    int init(const std::string &display_name, const ::video::config_t &config) {
      if (x11_attr_t::init(display_name, config)) {
        return 1;
      }

      shm_xdisplay.reset(x11::OpenDisplay(nullptr));
      xcb.reset(xcb::connect(nullptr, nullptr));
      if (xcb::connection_has_error(xcb.get())) {
        return -1;
      }

      if (!xcb::get_extension_data(xcb.get(), xcb::shm_id)->present) {
        BOOST_LOG(error) << "Missing SHM extension"sv;

        return -1;
      }

      auto iter = xcb::setup_roots_iterator(xcb::get_setup(xcb.get()));
      display = iter.data;
      seg = xcb::generate_id(xcb.get());

      // §REVIEW-1215 R010：擷取影像段原本 0777 讓同機其他帳號可 attach 讀寫；改 0600 只允許擁有者。
      shm_id.id = shmget(IPC_PRIVATE, frame_size(), IPC_CREAT | 0600);
      if (shm_id.id == -1) {
        BOOST_LOG(error) << "shmget failed"sv;
        return -1;
      }

      xcb::shm_attach(xcb.get(), seg, shm_id.id, false);
      data.data = shmat(shm_id.id, nullptr, 0);

      if ((uintptr_t) data.data == -1) {
        BOOST_LOG(error) << "shmat failed"sv;

        return -1;
      }

      return 0;
    }

    std::uint32_t frame_size() {
      return width * height * 4;
    }
  };

  std::shared_ptr<display_t> x11_display(platf::mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config) {
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::vaapi && hwdevice_type != platf::mem_type_e::cuda) {
      BOOST_LOG(error) << "Could not initialize x11 display with the given hw device type"sv;
      return nullptr;
    }

    if (xcb::init_shm() || xcb::init() || x11::init() || x11::rr::init() || x11::fix::init()) {
      BOOST_LOG(error) << "Couldn't init x11 libraries"sv;

      return nullptr;
    }

    // Attempt to use shared memory X11 to avoid copying the frame
    auto shm_disp = std::make_shared<shm_attr_t>(hwdevice_type);

    auto status = shm_disp->init(display_name, config);
    if (status > 0) {
      // x11_attr_t::init() failed, don't bother trying again.
      return nullptr;
    }

    if (status == 0) {
      return shm_disp;
    }

    // Fallback
    auto x11_disp = std::make_shared<x11_attr_t>(hwdevice_type);
    if (x11_disp->init(display_name, config)) {
      return nullptr;
    }

    return x11_disp;
  }

  std::vector<std::string> x11_display_names() {
    if (load_x11() || load_xcb()) {
      BOOST_LOG(error) << "Couldn't init x11 libraries"sv;

      return {};
    }

    BOOST_LOG(info) << "Detecting displays"sv;

    x11::xdisplay_t xdisplay {x11::OpenDisplay(nullptr)};
    if (!xdisplay) {
      return {};
    }

    auto xwindow = DefaultRootWindow(xdisplay.get());
    screen_res_t screenr {x11::rr::GetScreenResources(xdisplay.get(), xwindow)};
    // §REVIEW-1103：沒有 RandR 擴充時回 NULL
    if (!screenr) {
      return {};
    }
    int output = screenr->noutput;

    int monitor = 0;
    for (int x = 0; x < output; ++x) {
      output_info_t out_info {x11::rr::GetOutputInfo(xdisplay.get(), screenr.get(), screenr->outputs[x])};
      if (out_info) {
        BOOST_LOG(info) << "Detected display: "sv << out_info->name << " (id: "sv << monitor << ")"sv << out_info->name << " connected: "sv << (out_info->connection == RR_Connected);
        ++monitor;
      }
    }

    std::vector<std::string> names;
    names.reserve(monitor);

    for (auto x = 0; x < monitor; ++x) {
      names.emplace_back(std::to_string(x));
    }

    return names;
  }

  void freeImage(XImage *p) {
    XDestroyImage(p);
  }

  void freeX(XFixesCursorImage *p) {
    x11::Free(p);
  }

  int load_xcb() {
    // This will be called once only
    static int xcb_status = xcb::init_shm() || xcb::init();

    return xcb_status;
  }

  int load_x11() {
    // This will be called once only
    static int x11_status =
      window_system == window_system_e::NONE ||
      x11::init() || x11::rr::init() || x11::fix::init();

    return x11_status;
  }

  namespace x11 {
    std::optional<cursor_t> cursor_t::make() {
      if (load_x11()) {
        return std::nullopt;
      }

      cursor_t cursor;

      cursor.ctx.reset((cursor_ctx_t::pointer) x11::OpenDisplay(nullptr));
      // §REVIEW-1215 R010：OpenDisplay 可能回 NULL，不要把空 ctx 包成 engaged 的 optional。
      if (!cursor.ctx) {
        return std::nullopt;
      }

      return cursor;
    }

    void cursor_t::capture(egl::cursor_t &img) {
      auto display = (xdisplay_t::pointer) ctx.get();

      xcursor_t xcursor = fix::GetCursorImage(display);
      // §REVIEW-1103：X server 回錯誤時是 NULL
      if (!xcursor) {
        return;
      }

      // §REVIEW-1215 R010：img.serial 初始 0 且 img.buffer 是空的；第一次就算 cursor_serial 也是 0 也要配置緩衝區。
      if (img.buffer.empty() || img.serial != xcursor->cursor_serial) {
        auto buf_size = xcursor->width * xcursor->height * sizeof(int);

        if (img.buffer.size() < buf_size) {
          img.buffer.resize(buf_size);
        }

        std::transform(xcursor->pixels, xcursor->pixels + buf_size / 4, (int *) img.buffer.data(), [](long pixel) -> int {
          return pixel;
        });
      }

      img.data = img.buffer.data();
      img.width = img.src_w = xcursor->width;
      img.height = img.src_h = xcursor->height;
      img.x = xcursor->x - xcursor->xhot;
      img.y = xcursor->y - xcursor->yhot;
      img.pixel_pitch = 4;
      img.row_pitch = img.pixel_pitch * img.width;
      img.serial = xcursor->cursor_serial;
    }

    void cursor_t::blend(img_t &img, int offsetX, int offsetY) {
      blend_cursor((xdisplay_t::pointer) ctx.get(), img, offsetX, offsetY);
    }

    xdisplay_t make_display() {
      return OpenDisplay(nullptr);
    }

    void freeDisplay(_XDisplay *xdisplay) {
      CloseDisplay(xdisplay);
    }

    void freeCursorCtx(cursor_ctx_t::pointer ctx) {
      CloseDisplay((xdisplay_t::pointer) ctx);
    }
  }  // namespace x11
}  // namespace platf
