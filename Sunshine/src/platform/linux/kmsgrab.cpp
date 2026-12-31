/**
 * @file src/platform/linux/kmsgrab.cpp
 * @brief Definitions for KMS screen capture.
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <thread>
#include <unistd.h>

// platform includes
#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

// local includes
#include "capture_heal_policy.h"
#include "capture_import_diag.h"
#include "src/platform/linux/capture_delay.h"
#include "cuda.h"
#include "drm_broker.h"
#include "flat_mv_gpu_hint.h"
#include "graphics.h"
#include "kms_vblank_stats.h"
#include "misc.h"
#include "probe_identity.h"
#include "src/config.h"
#include "src/cursor_visibility.h"
#include "src/globals.h"  // §CLIENT-CURSOR：client_cursor_suppressed
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/round_robin.h"
#include "src/utility.h"
#include "src/video.h"
#include "vaapi.h"
#include "vulkan_encode.h"
#include "wayland.h"

using namespace std::literals;
namespace fs = std::filesystem;

namespace platf {

  namespace kms {

    /**
     * §KMS-CARD-ORDER（2026-12-07）：/dev/dri 底下的 card* 依編號排序。
     * directory_iterator 的順序是檔案系統給的、每次開機可能不同；螢幕編號（output_name）是「依序掃到的第幾個輸出中的平面」，
     * 順序一變，同一個 output_name 就指到別張卡的螢幕。實例：CachyOS 雙卡，card1 接 1920x1080 螢幕、card2 接家庭劇院
     * （720x480），某次開機 card2 先被列出，output_name=0 就擷取了 720x480 再放大，畫面像 800x600。
     */
    std::vector<fs::directory_entry> sorted_dri_cards(const fs::path &card_dir) {
      std::vector<fs::directory_entry> cards;
      std::error_code ec;
      for (auto &entry : fs::directory_iterator {card_dir, ec}) {
        const std::string name = entry.path().filename().string();
        if (name.size() > 4 && name.compare(0, 4, "card") == 0 && name.find_first_not_of("0123456789", 4) == std::string::npos) {
          cards.push_back(entry);
        }
      }
      std::sort(cards.begin(), cards.end(), [](const fs::directory_entry &a, const fs::directory_entry &b) {
        return std::stoi(a.path().filename().string().substr(4)) < std::stoi(b.path().filename().string().substr(4));
      });
      return cards;
    }

    /// 一個 framebuffer 的資訊與各平面的 dma-buf（解構時關掉）。GEM handle 在 drm_broker::get_fb() 裡就用完關掉了。
    class wrapper_fb {
    public:
      wrapper_fb(uint32_t fb_id, const drm_broker::fb_info_t &info, const int (&fds)[4]):
          fb_id {fb_id},
          width {info.width},
          height {info.height},
          pixel_format {info.pixel_format},
          modifier {info.modifier},
          export_err {info.export_err} {
        for (int i = 0; i < 4; ++i) {
          granted[i] = (info.handle_mask >> i) & 1u;
          pitches[i] = info.pitches[i];
          offsets[i] = info.offsets[i];
          planes[i].el = fds[i];
        }
      }

      uint32_t fb_id;
      uint32_t width;
      uint32_t height;
      uint32_t pixel_format;
      uint64_t modifier;
      int export_err;  ///< 匯出成 dma-buf 失敗的 errno（planes[i] 是 -1 而 granted[i] 是 true 時看它）
      bool granted[4];  ///< 核心肯給這個平面的 handle；全部是 false＝沒有權限（或平面沒有內容）
      uint32_t pitches[4];
      uint32_t offsets[4];
      file_t planes[4];  ///< 各平面的 dma-buf，沒有的是 -1
    };

    using plane_res_t = util::safe_ptr<drmModePlaneRes, drmModeFreePlaneResources>;
    using encoder_t = util::safe_ptr<drmModeEncoder, drmModeFreeEncoder>;
    using res_t = util::safe_ptr<drmModeRes, drmModeFreeResources>;
    using plane_t = util::safe_ptr<drmModePlane, drmModeFreePlane>;
    using fb_t = std::unique_ptr<wrapper_fb>;
    using crtc_t = util::safe_ptr<drmModeCrtc, drmModeFreeCrtc>;
    using obj_prop_t = util::safe_ptr<drmModeObjectProperties, drmModeFreeObjectProperties>;
    using prop_t = util::safe_ptr<drmModePropertyRes, drmModeFreeProperty>;
    using prop_blob_t = util::safe_ptr<drmModePropertyBlobRes, drmModeFreePropertyBlob>;
    using version_t = util::safe_ptr<drmVersion, drmFreeVersion>;

    using conn_type_count_t = std::map<std::uint32_t, std::uint32_t>;

    static int env_width;
    static int env_height;

    static int env_logical_width;
    static int env_logical_height;

    std::string_view plane_type(std::uint64_t val) {
      switch (val) {
        case DRM_PLANE_TYPE_OVERLAY:
          return "DRM_PLANE_TYPE_OVERLAY"sv;
        case DRM_PLANE_TYPE_PRIMARY:
          return "DRM_PLANE_TYPE_PRIMARY"sv;
        case DRM_PLANE_TYPE_CURSOR:
          return "DRM_PLANE_TYPE_CURSOR"sv;
      }

      return "UNKNOWN"sv;
    }

    struct connector_t {
      // For example: HDMI-A or HDMI
      std::uint32_t type;

      // Equals zero if not applicable
      std::uint32_t crtc_id;

      // For example HDMI-A-{index} or HDMI-{index}
      std::uint32_t index;

      // ID of the connector
      std::uint32_t connector_id;

      bool connected;
    };

    struct monitor_t {
      // Connector attributes
      std::uint32_t type;
      std::uint32_t index;

      // Monitor index in the global list
      std::uint32_t monitor_index;

      platf::touch_port_t viewport;
    };

    struct card_descriptor_t {
      std::string path;

      std::map<std::uint32_t, monitor_t> crtc_to_monitor;
    };

    static std::vector<card_descriptor_t> card_descriptors;

    static std::uint32_t from_view(const std::string_view &string) {
#define _CONVERT(x, y) \
  if (string == x) \
  return DRM_MODE_CONNECTOR_##y

      // This list was created from the following sources:
      // https://gitlab.freedesktop.org/mesa/drm/-/blob/main/xf86drmMode.c (drmModeGetConnectorTypeName)
      // https://gitlab.freedesktop.org/wayland/weston/-/blob/e74f2897b9408b6356a555a0ce59146836307ff5/libweston/backend-drm/drm.c#L1458-1477
      // https://github.com/GNOME/mutter/blob/65d481594227ea7188c0416e8e00b57caeea214f/src/backends/meta-monitor-manager.c#L1618-L1639
      _CONVERT("VGA"sv, VGA);
      _CONVERT("DVII"sv, DVII);
      _CONVERT("DVI-I"sv, DVII);
      _CONVERT("DVID"sv, DVID);
      _CONVERT("DVI-D"sv, DVID);
      _CONVERT("DVIA"sv, DVIA);
      _CONVERT("DVI-A"sv, DVIA);
      _CONVERT("Composite"sv, Composite);
      _CONVERT("SVIDEO"sv, SVIDEO);
      _CONVERT("S-Video"sv, SVIDEO);
      _CONVERT("LVDS"sv, LVDS);
      _CONVERT("Component"sv, Component);
      _CONVERT("9PinDIN"sv, 9PinDIN);
      _CONVERT("DIN"sv, 9PinDIN);
      _CONVERT("DisplayPort"sv, DisplayPort);
      _CONVERT("DP"sv, DisplayPort);
      _CONVERT("HDMIA"sv, HDMIA);
      _CONVERT("HDMI-A"sv, HDMIA);
      _CONVERT("HDMI"sv, HDMIA);
      _CONVERT("HDMIB"sv, HDMIB);
      _CONVERT("HDMI-B"sv, HDMIB);
      _CONVERT("TV"sv, TV);
      _CONVERT("eDP"sv, eDP);
      _CONVERT("VIRTUAL"sv, VIRTUAL);
      _CONVERT("Virtual"sv, VIRTUAL);
      _CONVERT("DSI"sv, DSI);
      _CONVERT("DPI"sv, DPI);
      _CONVERT("WRITEBACK"sv, WRITEBACK);
      _CONVERT("Writeback"sv, WRITEBACK);
      _CONVERT("SPI"sv, SPI);
#ifdef DRM_MODE_CONNECTOR_USB
      _CONVERT("USB"sv, USB);
#endif

      // If the string starts with "Unknown", it may have the raw type
      // value appended to the string. Let's try to read it.
      if (string.find("Unknown"sv) == 0) {
        std::uint32_t type;
        std::string null_terminated_string {string};
        if (std::sscanf(null_terminated_string.c_str(), "Unknown%u", &type) == 1) {
          return type;
        }
      }

      BOOST_LOG(error) << "Unknown Monitor connector type ["sv << string << "]: Please report this to the GitHub issue tracker"sv;
      return DRM_MODE_CONNECTOR_Unknown;
    }

    class plane_it_t: public round_robin_util::it_wrap_t<plane_t::element_type, plane_it_t> {
    public:
      plane_it_t(int fd, std::uint32_t *plane_p, std::uint32_t *end):
          fd {fd},
          plane_p {plane_p},
          end {end} {
        load_next_valid_plane();
      }

      plane_it_t(int fd, std::uint32_t *end):
          fd {fd},
          plane_p {end},
          end {end} {
      }

      void load_next_valid_plane() {
        this->plane.reset();

        for (; plane_p != end; ++plane_p) {
          plane_t plane = drmModeGetPlane(fd, *plane_p);
          if (!plane) {
            BOOST_LOG(error) << "Couldn't get drm plane ["sv << (end - plane_p) << "]: "sv << strerror(errno);
            continue;
          }

          this->plane = util::make_shared<plane_t>(plane.release());
          break;
        }
      }

      void inc() {
        ++plane_p;
        load_next_valid_plane();
      }

      bool eq(const plane_it_t &other) const {
        return plane_p == other.plane_p;
      }

      plane_t::pointer get() {
        return plane.get();
      }

      int fd;
      std::uint32_t *plane_p;
      std::uint32_t *end;

      util::shared_t<plane_t> plane;
    };

    struct cursor_t {
      // Public properties used during blending
      bool visible = false;
      bool blank = false;  ///< 圖是整張透明的（程式這樣藏游標）
      std::int32_t x;
      std::int32_t y;
      std::uint32_t dst_w;
      std::uint32_t dst_h;
      std::uint32_t src_w;
      std::uint32_t src_h;
      std::vector<std::uint8_t> pixels;
      unsigned long serial;

      // Private properties used for tracking cursor changes
      std::uint64_t prop_src_x;
      std::uint64_t prop_src_y;
      std::uint64_t prop_src_w;
      std::uint64_t prop_src_h;
      std::uint32_t fb_id;
    };

    class card_t {
    public:
      using connector_interal_t = util::safe_ptr<drmModeConnector, drmModeFreeConnector>;

      int init(const char *path) {
        // §DRM-BROKER：這個 fd 只拿來查詢（平面、property、CRTC、connector），都不需要權限，自己開。
        // 不請小行程開：它開的 fd 第一次在主行程用時，核心要換擁有者、等一個 RCU 週期，每次列舉、每張卡都多等一次。
        this->path = path;
        fd.el = open(path, O_RDWR | O_CLOEXEC);

        if (fd.el < 0) {
          BOOST_LOG(error) << "Couldn't open: "sv << path << ": "sv << strerror(errno);
          return -1;
        }

        version_t ver {drmGetVersion(fd.el)};
        BOOST_LOG(info) << path << " -> "sv << ((ver && ver->name) ? ver->name : "UNKNOWN");

        // Open the render node for this card to share with libva.
        // If it fails, we'll just share the primary node instead.
        char *rendernode_path = drmGetRenderDeviceNameFromFd(fd.el);
        if (rendernode_path) {
          BOOST_LOG(debug) << "Opening render node: "sv << rendernode_path;
          render_fd.el = open(rendernode_path, O_RDWR | O_CLOEXEC);
          if (render_fd.el < 0) {
            BOOST_LOG(warning) << "Couldn't open render node: "sv << rendernode_path << ": "sv << strerror(errno);
            // §REVIEW-1215 SV-R007：後備的 dup 與 dma-buf fd 都加 CLOEXEC，擷取期間啟動的子行程才不會繼承（下面兩處同）。
            render_fd.el = primary_fd_for_render();
          }
          free(rendernode_path);
        } else {
          BOOST_LOG(warning) << "No render device name for: "sv << path;
          render_fd.el = primary_fd_for_render();
        }

        if (drmSetClientCap(fd.el, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1)) {
          BOOST_LOG(error) << "GPU driver doesn't support universal planes: "sv << path;
          return -1;
        }

        if (drmSetClientCap(fd.el, DRM_CLIENT_CAP_ATOMIC, 1)) {
          BOOST_LOG(warning) << "GPU driver doesn't support atomic mode-setting: "sv << path;
#if defined(SUNSHINE_BUILD_X11)
          // We won't be able to capture the mouse cursor with KMS on non-atomic drivers,
          // so fall back to X11 if it's available and the user didn't explicitly force KMS.
          if (window_system == window_system_e::X11 && config::video.capture != "kms") {
            BOOST_LOG(info) << "Avoiding KMS capture under X11 due to lack of atomic mode-setting"sv;
            return -1;
          }
#endif
          BOOST_LOG(warning) << "Cursor capture may fail without atomic mode-setting support!"sv;
        }

        plane_res.reset(drmModeGetPlaneResources(fd.el));
        if (!plane_res) {
          BOOST_LOG(error) << "Couldn't get drm plane resources"sv;
          return -1;
        }

        return 0;
      }

      /// 沒有 render node 可用時 VAAPI 改用 card 節點，那要通過 DRM 認證的 fd，由小行程開。沒有小行程時跟 fd 共用同一份
      int primary_fd_for_render() {
        return drm_broker::running() ? drm_broker::open_card(path.c_str()) : fcntl(fd.el, F_DUPFD_CLOEXEC, 0);
      }

      /**
       * @brief 讀這個平面目前的 framebuffer。
       * @param export_planes 要不要各平面的 dma-buf（只問拿不拿得到時不用）。
       * @return 失敗回空，errno 是原因。
       */
      fb_t fb(plane_t::pointer plane, bool export_planes = true) {
        // §REVIEW-1215 R007：已知每幀要跨行程往返一次；不修是因為讀別人的 framebuffer 必須有 CAP_SYS_ADMIN，
        // 主行程刻意不帶它（property 列舉已改快取／降頻）。往返時間看 [VIPLE-CAP] drm broker getfb。
        int target = fd.el;
        if (drm_broker::running()) {
          if (broker_fd.el < 0) {
            broker_fd.el = drm_broker::open_card(path.c_str());
          }
          if (broker_fd.el < 0) {
            return nullptr;
          }
          target = broker_fd.el;
        }

        drm_broker::fb_info_t info;
        int fds[4];
        if (!drm_broker::get_fb(target, plane->fb_id, export_planes, info, fds)) {
          return nullptr;
        }
        return std::make_unique<wrapper_fb>(plane->fb_id, info, fds);
      }

      crtc_t crtc(std::uint32_t id) {
        return drmModeGetCrtc(fd.el, id);
      }

      encoder_t encoder(std::uint32_t id) {
        return drmModeGetEncoder(fd.el, id);
      }

      res_t res() {
        return drmModeGetResources(fd.el);
      }

      bool is_nvidia() {
        version_t ver {drmGetVersion(fd.el)};
        return ver && ver->name && strncmp(ver->name, "nvidia-drm", 10) == 0;
      }

      bool is_cursor(std::uint32_t plane_id) {
        auto props = plane_props(plane_id);
        for (auto &[prop, val] : props) {
          if (prop->name == "type"sv) {
            if (val == DRM_PLANE_TYPE_CURSOR) {
              return true;
            } else {
              return false;
            }
          }
        }

        return false;
      }

      std::optional<std::uint64_t> prop_value_by_name(const std::vector<std::pair<prop_t, std::uint64_t>> &props, std::string_view name) {
        for (auto &[prop, val] : props) {
          if (prop->name == name) {
            return val;
          }
        }
        return std::nullopt;
      }

      std::uint32_t get_panel_orientation(std::uint32_t plane_id) {
        auto props = plane_props(plane_id);
        auto value = prop_value_by_name(props, "rotation"sv);
        if (value) {
          return *value;
        }

        BOOST_LOG(error) << "Failed to determine panel orientation, defaulting to landscape.";
        return DRM_MODE_ROTATE_0;
      }

      int get_crtc_index_by_id(std::uint32_t crtc_id) {
        auto resources = res();
        if (!resources) {
          return -1;
        }
        for (int i = 0; i < resources->count_crtcs; i++) {
          if (resources->crtcs[i] == crtc_id) {
            return i;
          }
        }
        return -1;
      }

      connector_interal_t connector(std::uint32_t id) {
        return drmModeGetConnector(fd.el, id);
      }

      std::vector<connector_t> monitors(conn_type_count_t &conn_type_count) {
        auto resources = res();
        if (!resources) {
          BOOST_LOG(error) << "Couldn't get connector resources"sv;
          return {};
        }

        std::vector<connector_t> monitors;
        std::for_each_n(resources->connectors, resources->count_connectors, [this, &conn_type_count, &monitors](std::uint32_t id) {
          auto conn = connector(id);
          if (!conn) {
            BOOST_LOG(warning) << "Couldn't get drm connector for ID ["sv << id << ']';
            return;
          }

          std::uint32_t crtc_id = 0;

          if (conn->encoder_id) {
            auto enc = encoder(conn->encoder_id);
            if (enc) {
              crtc_id = enc->crtc_id;
            }
          }

          // 合成器給的名稱（HDMI-A-3）用的是核心的 connector_type_id，所有顯示卡一起編號。自己從 1 數，兩張卡時會對不上，
          // 那台螢幕就沒有位置，整體桌面算得太小，絕對座標的滑鼠會偏。
          const auto counted = ++conn_type_count[conn->connector_type];
          const auto index = conn->connector_type_id ? conn->connector_type_id : counted;

          monitors.emplace_back(connector_t {
            conn->connector_type,
            crtc_id,
            index,
            conn->connector_id,
            conn->connection == DRM_MODE_CONNECTED,
          });
        });

        return monitors;
      }

      std::vector<std::pair<prop_t, std::uint64_t>> props(std::uint32_t id, std::uint32_t type) {
        obj_prop_t obj_prop = drmModeObjectGetProperties(fd.el, id, type);
        if (!obj_prop) {
          return {};
        }

        std::vector<std::pair<prop_t, std::uint64_t>> props;
        props.reserve(obj_prop->count_props);

        for (auto x = 0; x < obj_prop->count_props; ++x) {
          // §REVIEW-1207：drmModeGetProperty 失敗回 nullptr，後面的使用者都直接 prop->name（上游原有）；跳過這一筆
          prop_t prop {drmModeGetProperty(fd.el, obj_prop->props[x])};
          if (!prop) {
            continue;
          }
          props.emplace_back(std::move(prop), obj_prop->prop_values[x]);
        }

        return props;
      }

      std::vector<std::pair<prop_t, std::uint64_t>> plane_props(std::uint32_t id) {
        return props(id, DRM_MODE_OBJECT_PLANE);
      }

      std::vector<std::pair<prop_t, std::uint64_t>> crtc_props(std::uint32_t id) {
        return props(id, DRM_MODE_OBJECT_CRTC);
      }

      std::vector<std::pair<prop_t, std::uint64_t>> connector_props(std::uint32_t id) {
        return props(id, DRM_MODE_OBJECT_CONNECTOR);
      }

      plane_t operator[](std::uint32_t index) {
        return drmModeGetPlane(fd.el, plane_res->planes[index]);
      }

      std::uint32_t count() {
        return plane_res->count_planes;
      }

      plane_it_t begin() const {
        return plane_it_t {fd.el, plane_res->planes, plane_res->planes + plane_res->count_planes};
      }

      plane_it_t end() const {
        return plane_it_t {fd.el, plane_res->planes + plane_res->count_planes};
      }

      std::string path;
      file_t fd;
      file_t broker_fd;  ///< §DRM-BROKER：每次讀 framebuffer 都交給小行程用的那一個。主行程不可以對它下 ioctl（drm_broker_proto.h）
      file_t render_fd;
      plane_res_t plane_res;
    };

    std::map<std::uint32_t, monitor_t> map_crtc_to_monitor(const std::vector<connector_t> &connectors) {
      std::map<std::uint32_t, monitor_t> result;

      for (auto &connector : connectors) {
        result.emplace(connector.crtc_id, monitor_t {
                                            connector.type,
                                            connector.index,
                                          });
      }

      return result;
    }

    struct kms_img_t: public img_t {
      ~kms_img_t() override {
        delete[] data;
        data = nullptr;
      }
    };

    void print(plane_t::pointer plane, fb_t::pointer fb, crtc_t::pointer crtc) {
      if (crtc) {
        BOOST_LOG(debug) << "crtc("sv << crtc->x << ", "sv << crtc->y << ')';
        BOOST_LOG(debug) << "crtc("sv << crtc->width << ", "sv << crtc->height << ')';
        BOOST_LOG(debug) << "plane->possible_crtcs == "sv << plane->possible_crtcs;
      }

      BOOST_LOG(debug)
        << "x("sv << plane->x
        << ") y("sv << plane->y
        << ") crtc_x("sv << plane->crtc_x
        << ") crtc_y("sv << plane->crtc_y
        << ") crtc_id("sv << plane->crtc_id
        << ')';

      BOOST_LOG(debug)
        << "Resolution: "sv << fb->width << 'x' << fb->height
        << ": Pitch: "sv << fb->pitches[0]
        << ": Offset: "sv << fb->offsets[0];

      std::stringstream ss;

      ss << "Format ["sv;
      // §REVIEW-1207：驅動回 0 個格式時 count_formats - 1 會變成 0xFFFFFFFF（上游原有）
      for (std::uint32_t i = 0; i < plane->count_formats; ++i) {
        ss << (i ? ", "sv : ""sv) << util::view(plane->formats[i]);
      }
      ss << ']';

      BOOST_LOG(debug) << ss.str();
    }

    class display_t: public platf::display_t {
    public:
      display_t(mem_type_e mem_type):
          platf::display_t(),
          mem_type {mem_type} {
      }

      // §FPS-CHANGE-LINUX：編碼執行緒呼叫，擷取下一次排程就照新的間隔
      void set_client_frame_rate(int fps) override {
        view_phase_reset();  // §VIEW-PHASE 第二輪：換幀率，控制器乾淨重來
        delay.set_fps(fps);
      }

      // §VIEW-PHASE 第二輪：更新率用同一個 vblank 取樣估的現成值（refresh_x100），不新增查詢
      std::uint32_t host_refresh_x100() override {
        return vblank_stats.refresh_x100();
      }

      int init(const std::string &display_name, const ::video::config_t &config) {
        delay = std::chrono::nanoseconds {1s} / config.framerate;

        int monitor_index = util::from_view(display_name);
        int monitor = 0;

        fs::path card_dir {"/dev/dri"sv};
        for (auto &entry : kms::sorted_dri_cards(card_dir)) {  // §KMS-CARD-ORDER
          auto file = entry.path().filename();

          auto filestring = file.generic_string();
          if (filestring.size() < 4 || std::string_view {filestring}.substr(0, 4) != "card"sv) {
            continue;
          }

          kms::card_t card;
          if (card.init(entry.path().c_str())) {
            continue;
          }

          // Skip non-Nvidia cards if we're looking for CUDA devices
          // unless NVENC is selected manually by the user
          if (mem_type == mem_type_e::cuda && !card.is_nvidia()) {
            BOOST_LOG(debug) << file << " is not a CUDA device"sv;
            if (config::video.encoder != "nvenc") {
              continue;
            }
          }

          // Skip Nvidia cards if we're looking for VAAPI devices
          // This is important for hybrid GPU laptops where the display
          // may be connected through NVIDIA but rendering happens on Intel
          if (mem_type == mem_type_e::vaapi && card.is_nvidia()) {
            BOOST_LOG(debug) << file << " is an NVIDIA card, skipping for VAAPI"sv;
            continue;
          }

          auto end = std::end(card);
          for (auto plane = std::begin(card); plane != end; ++plane) {
            // Skip unused planes
            if (!plane->fb_id) {
              continue;
            }

            if (card.is_cursor(plane->plane_id)) {
              continue;
            }

            if (monitor != monitor_index) {
              ++monitor;
              continue;
            }

            auto fb = card.fb(plane.get());
            if (!fb) {
              BOOST_LOG(error) << "Couldn't get drm fb for plane ["sv << plane->fb_id << "]: "sv << strerror(errno);
              return -1;
            }

            if (!fb->granted[0]) {
              BOOST_LOG(error) << "Couldn't get handle for DRM Framebuffer ["sv << plane->fb_id << "]: Probably not permitted"sv;
              return -1;
            }

            for (int i = 0; i < 4 && fb->granted[i]; ++i) {
              if (fb->planes[i].el < 0) {
                BOOST_LOG(error) << "Couldn't get primary file descriptor for Framebuffer ["sv << fb->fb_id << "]: "sv << strerror(fb->export_err);
              }
            }

            auto crtc = card.crtc(plane->crtc_id);
            if (!crtc) {
              BOOST_LOG(error) << "Couldn't get CRTC info: "sv << strerror(errno);
              continue;
            }

            BOOST_LOG(info) << "Found monitor for DRM screencasting"sv;

            // We need to find the correct /dev/dri/card{nr} to correlate the crtc_id with the monitor descriptor
            auto pos = std::find_if(std::begin(card_descriptors), std::end(card_descriptors), [&](card_descriptor_t &cd) {
              return cd.path == filestring;
            });

            if (pos == std::end(card_descriptors)) {
              // This code path shouldn't happen, but it's there just in case.
              // card_descriptors is part of the guesswork after all.
              BOOST_LOG(error) << "Couldn't find ["sv << entry.path() << "]: This shouldn't have happened :/"sv;
              return -1;
            }

            // TODO: surf_sd = fb->to_sd();

            kms::print(plane.get(), fb.get(), crtc.get());

            img_width = fb->width;
            img_height = fb->height;
            img_offset_x = crtc->x;
            img_offset_y = crtc->y;

            this->env_width = ::platf::kms::env_width;
            this->env_height = ::platf::kms::env_height;

            this->env_logical_width = ::platf::kms::env_logical_width;
            this->env_logical_height = ::platf::kms::env_logical_height;

            auto monitor = pos->crtc_to_monitor.find(plane->crtc_id);
            if (monitor != std::end(pos->crtc_to_monitor)) {
              auto &viewport = monitor->second.viewport;

              width = viewport.width;
              height = viewport.height;

              logical_width = viewport.logical_width;
              logical_height = viewport.logical_height;

              const auto panel_orientation = card.get_panel_orientation(plane->plane_id);
              panel_rotated = panel_orientation != DRM_MODE_ROTATE_0;  // §CLIENT-CURSOR：旋轉過的螢幕游標座標方向不同，取樣回 unknown
              switch (panel_orientation) {
                case DRM_MODE_ROTATE_270:
                  BOOST_LOG(debug) << "Detected panel orientation at 90, swapping width and height.";
                  width = viewport.height;
                  height = viewport.width;
                  break;
                case DRM_MODE_ROTATE_90:
                case DRM_MODE_ROTATE_180:
                  BOOST_LOG(warning) << "Panel orientation is unsupported, screen capture may not work correctly.";
                  break;
                default:
                  break;
              }

              offset_x = viewport.offset_x;
              offset_y = viewport.offset_y;
            }

            // This code path shouldn't happen, but it's there just in case.
            // crtc_to_monitor is part of the guesswork after all.
            else {
              BOOST_LOG(warning) << "Couldn't find crtc_id, this shouldn't have happened :\\"sv;
              panel_rotated = true;  // §CLIENT-CURSOR：方向問不到，當成旋轉（取樣回 unknown），不猜
              width = crtc->width;
              height = crtc->height;
              offset_x = crtc->x;
              offset_y = crtc->y;
            }

            plane_id = plane->plane_id;
            crtc_id = plane->crtc_id;
            crtc_index = card.get_crtc_index_by_id(plane->crtc_id);

            // Find the connector for this CRTC
            kms::conn_type_count_t conn_type_count;
            for (auto &connector : card.monitors(conn_type_count)) {
              if (connector.crtc_id == crtc_id) {
                BOOST_LOG(info) << "Found connector ID ["sv << connector.connector_id << ']';

                connector_id = connector.connector_id;

                auto connector_props = card.connector_props(*connector_id);
                hdr_metadata_blob_id = card.prop_value_by_name(connector_props, "HDR_OUTPUT_METADATA"sv);
              }
            }

            this->card = std::move(card);
            probe_card_node = filestring;  // §PROBE-CACHE-2D：擷取的畫面在這個節點（"card1"），探測快取的身分用
            capture_rdev = platf::flat_mv_hint::note_capture_fd(this->card.fd.el);  // §FLAT-MV-GPU-ALIGN：擷取的 dmabuf 是這張卡匯出的
            goto break_loop;
          }
        }

        BOOST_LOG(error) << "Couldn't find monitor ["sv << monitor_index << ']';
        return -1;

      // Neatly break from nested for loop
      break_loop:

        // Look for the cursor plane for this CRTC
        cursor_plane_id = -1;
        other_cursor_planes.clear();
        // §REVIEW-1215 R007：get_crtc_index_by_id() 失敗會回 -1，1 << crtc_index 是負位移 UB；跳過游標平面搜尋。
        if (crtc_index >= 0) {
          auto end = std::end(card);
          for (auto plane = std::begin(card); plane != end; ++plane) {
            if (!card.is_cursor(plane->plane_id)) {
              continue;
            }

            // NB: We do not skip unused planes here because cursor planes
            // will look unused if the cursor is currently hidden.

            if (cursor_plane_id >= 0 || !(plane->possible_crtcs & (1 << crtc_index))) {
              // Cursor planes for other CRTCs: only checked for contents (cursor_on_other_crtc)
              other_cursor_planes.push_back(plane->plane_id);
              continue;
            } else if (plane->possible_crtcs != (1 << crtc_index)) {
              // We assume a 1:1 mapping between cursor planes and CRTCs, which seems to
              // match the behavior of drivers in the real world. If it's violated, we'll
              // proceed anyway but print a warning in the log.
              BOOST_LOG(warning) << "Cursor plane spans multiple CRTCs!"sv;
            }

            BOOST_LOG(info) << "Found cursor plane ["sv << plane->plane_id << ']';
            cursor_plane_id = plane->plane_id;
            // §REVIEW-1215 R007：游標熱路徑原本每幀重新列舉全部 property 定義；這裡只記一次名稱→id，之後只讀值。
            cursor_prop_ids.clear();
            for (auto &[prop, val] : card.plane_props(cursor_plane_id)) {
              if (prop && prop->name) {
                cursor_prop_ids.emplace(prop->name, prop->prop_id);
              }
            }
          }
        } else {
          BOOST_LOG(warning) << "Couldn't determine CRTC index; skipping cursor plane search"sv;
        }

        if (cursor_plane_id < 0) {
          BOOST_LOG(warning) << "No KMS cursor plane found. Cursor may not be displayed while streaming!"sv;
        }

        return 0;
      }

      // §PROBE-CACHE-2D：Linux 的卡身分（組成與失效規則見 probe_identity.h）。2.1.46 以前這裡沒有覆寫，
      // 基底類別回空字串，探測結果永遠存不進快取，每次 /launch 都完整探測。只讀 sysfs，不開裝置、不需要權限。
      std::string probe_adapter_identity() override {
        return platf::probe_identity::report(platf::probe_identity::for_capture("kms"sv, (int) mem_type, probe_card_node));
      }

      bool is_hdr() {
        if (!hdr_metadata_blob_id || *hdr_metadata_blob_id == 0) {
          return false;
        }

        prop_blob_t hdr_metadata_blob = drmModeGetPropertyBlob(card.fd.el, *hdr_metadata_blob_id);
        if (hdr_metadata_blob == nullptr) {
          BOOST_LOG(error) << "Unable to get HDR metadata blob: "sv << strerror(errno);
          return false;
        }

        if (hdr_metadata_blob->length < sizeof(uint32_t) + sizeof(hdr_metadata_infoframe)) {
          BOOST_LOG(error) << "HDR metadata blob is too small: "sv << hdr_metadata_blob->length;
          return false;
        }

        auto raw_metadata = (hdr_output_metadata *) hdr_metadata_blob->data;
        if (raw_metadata->metadata_type != 0) {  // HDMI_STATIC_METADATA_TYPE1
          BOOST_LOG(error) << "Unknown HDMI_STATIC_METADATA_TYPE value: "sv << raw_metadata->metadata_type;
          return false;
        }

        if (raw_metadata->hdmi_metadata_type1.metadata_type != 0) {  // Static Metadata Type 1
          BOOST_LOG(error) << "Unknown secondary metadata type value: "sv << raw_metadata->hdmi_metadata_type1.metadata_type;
          return false;
        }

        // We only support Traditional Gamma SDR or SMPTE 2084 PQ HDR EOTFs.
        // Print a warning if we encounter any others.
        switch (raw_metadata->hdmi_metadata_type1.eotf) {
          case 0:  // HDMI_EOTF_TRADITIONAL_GAMMA_SDR
            return false;
          case 1:  // HDMI_EOTF_TRADITIONAL_GAMMA_HDR
            BOOST_LOG(warning) << "Unsupported HDR EOTF: Traditional Gamma"sv;
            return true;
          case 2:  // HDMI_EOTF_SMPTE_ST2084
            return true;
          case 3:  // HDMI_EOTF_BT_2100_HLG
            BOOST_LOG(warning) << "Unsupported HDR EOTF: HLG"sv;
            return true;
          default:
            BOOST_LOG(warning) << "Unsupported HDR EOTF: "sv << raw_metadata->hdmi_metadata_type1.eotf;
            return true;
        }
      }

      bool get_hdr_metadata(SS_HDR_METADATA &metadata) {
        // This performs all the metadata validation
        if (!is_hdr()) {
          return false;
        }

        prop_blob_t hdr_metadata_blob = drmModeGetPropertyBlob(card.fd.el, *hdr_metadata_blob_id);
        if (hdr_metadata_blob == nullptr) {
          BOOST_LOG(error) << "Unable to get HDR metadata blob: "sv << strerror(errno);
          return false;
        }

        auto raw_metadata = (hdr_output_metadata *) hdr_metadata_blob->data;

        for (int i = 0; i < 3; i++) {
          metadata.displayPrimaries[i].x = raw_metadata->hdmi_metadata_type1.display_primaries[i].x;
          metadata.displayPrimaries[i].y = raw_metadata->hdmi_metadata_type1.display_primaries[i].y;
        }

        metadata.whitePoint.x = raw_metadata->hdmi_metadata_type1.white_point.x;
        metadata.whitePoint.y = raw_metadata->hdmi_metadata_type1.white_point.y;
        metadata.maxDisplayLuminance = raw_metadata->hdmi_metadata_type1.max_display_mastering_luminance;
        metadata.minDisplayLuminance = raw_metadata->hdmi_metadata_type1.min_display_mastering_luminance;
        metadata.maxContentLightLevel = raw_metadata->hdmi_metadata_type1.max_cll;
        metadata.maxFrameAverageLightLevel = raw_metadata->hdmi_metadata_type1.max_fall;

        return true;
      }

      /**
       * @brief §CLIENT-CURSOR：每抓一張畫面就更新一次游標並發布最新快照給取樣執行緒。
       * @details refresh() 在每張畫面都會呼叫這裡（畫面靜止也一樣，見 capture() 的節拍輪詢），
       *          所以快照時間一直新；擷取停了就不再發布，取樣端超過 500 ms 視為 unknown。
       *          「影像裡不要畫」只影響 snapshot 要不要把游標畫進影像（capture() 傳進來的 cursor 參數），
       *          這裡照舊跑：取樣、量熱點和不畫的判斷都要最新位置與點陣，不可以因為不畫就跳過。
       */
      void update_cursor() {
        update_cursor_inner();
        publish_cursor_snapshot();
      }

      /// §CLIENT-CURSOR：把最新游標狀態發布到行程層級快照（見 platform/linux/misc.h 的 kms_cursor_snapshot_t）。
      void publish_cursor_snapshot() {
        kms_cursor_snapshot_t snap;
        snap.has = true;
        snap.fb_present = cursor_plane_id >= 0 && captured_cursor.visible;
        snap.plane_x = captured_cursor.x;
        snap.plane_y = captured_cursor.y;
        snap.screen_offset_x = offset_x;
        snap.screen_offset_y = offset_y;
        snap.img_offset_x = img_offset_x;
        snap.img_offset_y = img_offset_y;
        snap.display_width = width;
        snap.display_height = height;
        snap.env_width = env_width;
        snap.env_height = env_height;
        snap.env_logical_width = env_logical_width;
        snap.env_logical_height = env_logical_height;
        snap.logical_width = logical_width;
        snap.logical_height = logical_height;
        snap.rotated = panel_rotated;
        snap.src_w = captured_cursor.src_w;
        snap.src_h = captured_cursor.src_h;
        snap.dst_w = captured_cursor.dst_w;
        snap.dst_h = captured_cursor.dst_h;
        snap.serial = captured_cursor.serial;
        if (snap.fb_present && captured_cursor.serial != published_cursor_serial) {
          // 點陣只在 serial 變時才複製一份（擷取執行緒的 captured_cursor.pixels 之後還會被覆寫，不可共用同一份容器）。
          published_cursor_serial = captured_cursor.serial;
          published_cursor_pixels = std::make_shared<const std::vector<std::uint8_t>>(captured_cursor.pixels);
        }
        snap.pixels = published_cursor_pixels;
        snap.at_ms = cursor_visibility::clock_ms();
        publish_kms_cursor_snapshot(std::move(snap));
      }

      void update_cursor_inner() {
        if (cursor_plane_id < 0) {
          return;
        }

        plane_t plane = drmModeGetPlane(card.fd.el, cursor_plane_id);
        // §REVIEW-1103：ioctl 失敗（裝置移除、驅動重載）時回 NULL，下面會解參考
        if (!plane) {
          captured_cursor.visible = false;
          return;
        }

        std::optional<std::int32_t> prop_crtc_x;
        std::optional<std::int32_t> prop_crtc_y;
        std::optional<std::uint32_t> prop_crtc_w;
        std::optional<std::uint32_t> prop_crtc_h;

        std::optional<std::uint64_t> prop_src_x;
        std::optional<std::uint64_t> prop_src_y;
        std::optional<std::uint64_t> prop_src_w;
        std::optional<std::uint64_t> prop_src_h;

        // §REVIEW-1215 R007：只做一次 object properties ioctl，依 init 時快取的名稱→id 取值，不再每幀抓每條 property 定義。
        obj_prop_t obj_prop = drmModeObjectGetProperties(card.fd.el, cursor_plane_id, DRM_MODE_OBJECT_PLANE);
        auto prop_value = [&](const char *name) -> std::optional<std::uint64_t> {
          const auto it = cursor_prop_ids.find(name);
          if (it == cursor_prop_ids.end() || !obj_prop) {
            return std::nullopt;
          }
          for (std::uint32_t i = 0; i < obj_prop->count_props; ++i) {
            if (obj_prop->props[i] == it->second) {
              return obj_prop->prop_values[i];
            }
          }
          return std::nullopt;
        };
        if (auto v = prop_value("CRTC_X")) {
          prop_crtc_x = static_cast<std::int32_t>(*v);
        }
        if (auto v = prop_value("CRTC_Y")) {
          prop_crtc_y = static_cast<std::int32_t>(*v);
        }
        if (auto v = prop_value("CRTC_W")) {
          prop_crtc_w = static_cast<std::uint32_t>(*v);
        }
        if (auto v = prop_value("CRTC_H")) {
          prop_crtc_h = static_cast<std::uint32_t>(*v);
        }
        if (auto v = prop_value("SRC_X")) {
          prop_src_x = *v;
        }
        if (auto v = prop_value("SRC_Y")) {
          prop_src_y = *v;
        }
        if (auto v = prop_value("SRC_W")) {
          prop_src_w = *v;
        }
        if (auto v = prop_value("SRC_H")) {
          prop_src_h = *v;
        }

        if (!prop_crtc_w || !prop_crtc_h || !prop_crtc_x || !prop_crtc_y) {
          BOOST_LOG(error) << "Cursor plane is missing required plane CRTC properties!"sv;
          BOOST_LOG(error) << "Atomic mode-setting must be enabled to capture the cursor!"sv;
          cursor_plane_id = -1;
          captured_cursor.visible = false;
          return;
        }
        if (!prop_src_x || !prop_src_y || !prop_src_w || !prop_src_h) {
          BOOST_LOG(error) << "Cursor plane is missing required plane SRC properties!"sv;
          BOOST_LOG(error) << "Atomic mode-setting must be enabled to capture the cursor!"sv;
          cursor_plane_id = -1;
          captured_cursor.visible = false;
          return;
        }

        // Update the cursor position and size unconditionally
        captured_cursor.x = *prop_crtc_x;
        captured_cursor.y = *prop_crtc_y;
        captured_cursor.dst_w = *prop_crtc_w;
        captured_cursor.dst_h = *prop_crtc_h;

        // We're technically cheating a bit here by assuming that we can detect
        // changes to the cursor plane via property adjustments. If this isn't
        // true, we'll really have to mmap() the dmabuf and draw that every time.
        bool cursor_dirty = false;

        if (!plane->fb_id) {
          captured_cursor.visible = false;
          captured_cursor.fb_id = 0;
        } else if (plane->fb_id != captured_cursor.fb_id) {
          BOOST_LOG(debug) << "Refreshing cursor image after FB changed"sv;
          cursor_dirty = true;
        } else if (*prop_src_x != captured_cursor.prop_src_x || *prop_src_y != captured_cursor.prop_src_y || *prop_src_w != captured_cursor.prop_src_w || *prop_src_h != captured_cursor.prop_src_h) {
          BOOST_LOG(debug) << "Refreshing cursor image after source dimensions changed"sv;
          cursor_dirty = true;
        }

        // If the cursor is dirty, map it so we can download the new image
        if (cursor_dirty) {
          auto fb = card.fb(plane.get());
          if (!fb || !fb->granted[0]) {
            // This means the cursor is not currently visible
            captured_cursor.visible = false;
            return;
          }

          // All known cursor planes in the wild are ARGB8888
          if (fb->pixel_format != DRM_FORMAT_ARGB8888) {
            BOOST_LOG(error) << "Unsupported non-ARGB8888 cursor format: "sv << fb->pixel_format;
            captured_cursor.visible = false;
            cursor_plane_id = -1;
            return;
          }

          // All known cursor planes in the wild require linear buffers
          if (fb->modifier != DRM_FORMAT_MOD_LINEAR && fb->modifier != DRM_FORMAT_MOD_INVALID) {
            BOOST_LOG(error) << "Unsupported non-linear cursor modifier: "sv << fb->modifier;
            captured_cursor.visible = false;
            cursor_plane_id = -1;
            return;
          }

          // The SRC_* properties are in Q16.16 fixed point, so convert to integers
          auto src_x = *prop_src_x >> 16;
          auto src_y = *prop_src_y >> 16;
          auto src_w = *prop_src_w >> 16;
          auto src_h = *prop_src_h >> 16;

          // Check for a legal source rectangle
          if (src_x + src_w > fb->width || src_y + src_h > fb->height) {
            BOOST_LOG(error) << "Illegal source size: ["sv << src_x + src_w << ',' << src_y + src_h << "] > ["sv << fb->width << ',' << fb->height << ']';
            captured_cursor.visible = false;
            return;
          }

          const auto &plane_fd = fb->planes[0];
          if (plane_fd.el < 0) {
            captured_cursor.visible = false;
            return;
          }

          // We will map the entire region, but only copy what the source rectangle specifies
          size_t mapped_size = ((size_t) fb->pitches[0]) * fb->height;
          void *mapped_data = mmap(nullptr, mapped_size, PROT_READ, MAP_SHARED, plane_fd.el, fb->offsets[0]);

          // If we got ENOSYS back, let's try to map it as a dumb buffer instead (required for Nvidia GPUs)
          if (mapped_data == MAP_FAILED && errno == ENOSYS) {
            // The mapping has to go through a handle that belongs to our own fd. Importing a dma-buf
            // into the device that exported it gives a handle to the same buffer.
            drm_mode_map_dumb map = {};
            if (drmPrimeFDToHandle(card.fd.el, plane_fd.el, &map.handle)) {
              BOOST_LOG(error) << "Failed to import cursor FB: "sv << strerror(errno);
              captured_cursor.visible = false;
              return;
            }
            const auto close_handle = util::fail_guard([this, handle = map.handle]() {
              drm_gem_close close_args = {};
              close_args.handle = handle;
              drmIoctl(card.fd.el, DRM_IOCTL_GEM_CLOSE, &close_args);
            });
            if (drmIoctl(card.fd.el, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
              BOOST_LOG(error) << "Failed to map cursor FB as dumb buffer: "sv << strerror(errno);
              captured_cursor.visible = false;
              return;
            }

            mapped_data = mmap(nullptr, mapped_size, PROT_READ, MAP_SHARED, card.fd.el, map.offset);
          }

          if (mapped_data == MAP_FAILED) {
            BOOST_LOG(error) << "Failed to mmap cursor FB: "sv << strerror(errno);
            captured_cursor.visible = false;
            return;
          }

          captured_cursor.pixels.resize(src_w * src_h * 4);

          // Prepare to read the dmabuf from the CPU
          struct dma_buf_sync sync;
          sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
          drmIoctl(plane_fd.el, DMA_BUF_IOCTL_SYNC, &sync);

          // If the image is tightly packed, copy it in one shot
          if (fb->pitches[0] == src_w * 4 && src_x == 0) {
            memcpy(captured_cursor.pixels.data(), &((std::uint8_t *) mapped_data)[src_y * fb->pitches[0]], src_h * fb->pitches[0]);
          } else {
            // Copy row by row to deal with mismatched pitch or an X offset
            auto pixel_dst = captured_cursor.pixels.data();
            for (int y = 0; y < src_h; y++) {
              memcpy(&pixel_dst[y * (src_w * 4)], &((std::uint8_t *) mapped_data)[(y + src_y) * fb->pitches[0] + (src_x * 4)], src_w * 4);
            }
          }

          // End the CPU read and unmap the dmabuf
          sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
          drmIoctl(plane_fd.el, DMA_BUF_IOCTL_SYNC, &sync);

          munmap(mapped_data, mapped_size);

          captured_cursor.visible = true;
          captured_cursor.blank = cursor_visibility::blank_argb((const std::uint32_t *) captured_cursor.pixels.data(), src_w, src_h, src_w);
          captured_cursor.src_w = src_w;
          captured_cursor.src_h = src_h;
          captured_cursor.prop_src_x = *prop_src_x;
          captured_cursor.prop_src_y = *prop_src_y;
          captured_cursor.prop_src_w = *prop_src_w;
          captured_cursor.prop_src_h = *prop_src_h;
          captured_cursor.fb_id = plane->fb_id;
          ++captured_cursor.serial;
        }
      }

      /**
       * @brief §BROWSER-CURSOR：游標平面沒有內容＝compositor 沒在畫游標。
       * compositor 用軟體畫游標時這個平面永遠是空的，那不是藏起來：在同一個平面上看過游標才算數。
       */
      void publish_cursor() {
        static std::atomic<int> seen_plane {-1};
        if (cursor_plane_id < 0) {
          return;
        }
        if (captured_cursor.visible && !captured_cursor.blank) {
          seen_plane.store(cursor_plane_id, std::memory_order_relaxed);
          cursor_visibility::g_captured.store(true, cursor_visibility::clock_ms());
        } else if (seen_plane.load(std::memory_order_relaxed) == cursor_plane_id) {
          // §REVIEW-1223 R6-L2：游標移到別的螢幕時，這個平面一樣是空的；那不是藏起來
          cursor_visibility::g_captured.store(!captured_cursor.visible && cursor_on_other_crtc(), cursor_visibility::clock_ms());
        }
      }

      /// 同一張卡上別的 CRTC 的游標平面有沒有內容。只在自己的平面是空的時候問，每 100 ms 最多一次
      /// （cursor_visibility 要連續 300 ms 才算藏起來，來得及）
      bool cursor_on_other_crtc() {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_other_cursor_check) {
          return other_crtc_cursor;
        }
        next_other_cursor_check = now + 100ms;
        other_crtc_cursor = false;
        for (const auto id : other_cursor_planes) {
          plane_t plane = drmModeGetPlane(card.fd.el, id);
          if (plane && plane->fb_id && plane->crtc_id && plane->crtc_id != static_cast<std::uint32_t>(crtc_id)) {
            other_crtc_cursor = true;
            break;
          }
        }
        return other_crtc_cursor;
      }

      /**
       * @brief 記下這次取樣離最近一次螢幕更新多遠，每 30 秒寫一行 [VIPLE-KMS-CAP]。只統計，不影響取樣的時機。
       * 問的是「最近一次更新的時刻」，不等待；多一次很短的系統呼叫，驅動不支援就不再問。
       */
      void note_vblank(std::chrono::steady_clock::time_point sampled_at, std::uint32_t fb_id) {
        if (vblank_stats.wanted()) {
          std::uint64_t seq = 0;
          std::uint64_t ns = 0;
          if (drmCrtcGetSequence(card.fd.el, static_cast<std::uint32_t>(crtc_id), &seq, &ns) != 0) {
            vblank_stats.note_error(errno);
          } else if (ns == 0) {
            vblank_stats.note_error(ENODATA);
          } else {
            vblank_stats.note(sampled_at, fb_id, {seq, static_cast<std::int64_t>(ns)});
          }
        }
        if (const auto r = vblank_stats.take(sampled_at)) {
          if (r->error != 0) {
            BOOST_LOG(info) << "[VIPLE-KMS-CAP] this driver does not report display refresh times: "sv << strerror(r->error);
          } else {
            BOOST_LOG(info) << "[VIPLE-KMS-CAP] "sv << std::format("{:.1f}s: samples={} repeated={} refreshHz={:.2f} ageMs avg/p50/p95={:.2f}/{:.2f}/{:.2f}", r->secs, r->samples, r->repeated, r->refresh_hz, r->age_avg_ms, r->age_p50_ms, r->age_p95_ms);
          }
        }
      }

      inline capture_e refresh(file_t *file, egl::surface_descriptor_t *sd, std::optional<std::chrono::steady_clock::time_point> &frame_timestamp) {
        // Check for a change in HDR metadata
        if (connector_id) {
          // §REVIEW-1215 R007：原本每幀都列舉 connector 的整組 property；HDR blob 變更很少發生，改成每秒檢查一次。
          const auto now = std::chrono::steady_clock::now();
          if (now >= next_hdr_check) {
            next_hdr_check = now + 1s;
            auto connector_props = card.connector_props(*connector_id);
            if (hdr_metadata_blob_id != card.prop_value_by_name(connector_props, "HDR_OUTPUT_METADATA"sv)) {
              BOOST_LOG(info) << "Reinitializing capture after HDR metadata change"sv;
              return capture_e::reinit;
            }
          }
        }

        plane_t plane = drmModeGetPlane(card.fd.el, plane_id);
        // §REVIEW-1103：ioctl 失敗時回 NULL，card.fb() 與下面的 log 都會解參考
        if (!plane) {
          BOOST_LOG(warning) << "Couldn't get drm plane ["sv << plane_id << "]: "sv << strerror(errno);
          return capture_e::reinit;
        }
        frame_timestamp = std::chrono::steady_clock::now();

        // §VIPLE-WAKE：串流中螢幕被電源管理關掉時，compositor 把 CRTC 關掉、plane 不再掛 framebuffer
        // （fb_id 為 0）。原本這裡每格回 timeout、每 33 ms 寫一行 warning，畫面停在最後一張，永遠不會恢復。
        // 持續 500 ms 就改回 reinit：擷取重建會走 display_names()，在那裡叫醒螢幕再重列。
        if (!plane->fb_id) {
          const auto now = *frame_timestamp;
          if (!fb_lost_since) {
            fb_lost_since = now;
            BOOST_LOG(info) << "[VIPLE-WAKE] KMS plane ["sv << plane_id << "] has no framebuffer (display turned off?)"sv;
          } else if (now - *fb_lost_since >= 500ms) {
            fb_lost_since.reset();
            BOOST_LOG(info) << "[VIPLE-WAKE] KMS plane still has no framebuffer; reinitializing capture"sv;
            return capture_e::reinit;
          }
          return capture_e::timeout;
        }
        fb_lost_since.reset();
        note_vblank(*frame_timestamp, plane->fb_id);

        auto fb = card.fb(plane.get());
        if (!fb) {
          const int fb_err = errno;
          if (!drm_broker::available()) {
            // §DRM-BROKER：小行程不在了，之後也不會回來。回 timeout 畫面就停在最後一張；重建時 display() 會換來源或結束這一場
            return capture_e::reinit;
          }
          // This can happen if the display is being reconfigured while streaming
          BOOST_LOG(warning) << "Couldn't get drm fb for plane ["sv << plane->fb_id << "]: "sv << strerror(fb_err);
          return capture_e::timeout;
        }

        if (!fb->granted[0]) {
          BOOST_LOG(error) << "Couldn't get handle for DRM Framebuffer ["sv << plane->fb_id << "]: Probably not permitted"sv;
          return capture_e::error;
        }

        for (int y = 0; y < 4; ++y) {
          if (!fb->granted[y]) {
            // setting sd->fds[y] to a negative value indicates that sd->offsets[y] and sd->pitches[y]
            // are uninitialized and contain invalid values.
            sd->fds[y] = -1;
            // It's not clear whether there could still be valid handles left.
            // So, continue anyway.
            // TODO: Is this redundant?
            continue;
          }

          file[y] = std::move(fb->planes[y]);
          if (file[y].el < 0) {
            BOOST_LOG(error) << "Couldn't get primary file descriptor for Framebuffer ["sv << fb->fb_id << "]: "sv << strerror(fb->export_err);
            return capture_e::error;
          }

          sd->fds[y] = file[y].el;
          sd->offsets[y] = fb->offsets[y];
          sd->pitches[y] = fb->pitches[y];
        }

        sd->width = fb->width;
        sd->height = fb->height;
        sd->modifier = fb->modifier;
        sd->fourcc = fb->pixel_format;

        if (
          fb->width != img_width ||
          fb->height != img_height
        ) {
          return capture_e::reinit;
        }

        update_cursor();
        publish_cursor();

        return capture_e::ok;
      }

      mem_type_e mem_type;

      platf::capture_delay_t delay;

      int img_width;
      int img_height;
      int img_offset_x;
      int img_offset_y;

      int plane_id;
      int crtc_id;
      int crtc_index;

      std::optional<uint32_t> connector_id;
      std::optional<uint64_t> hdr_metadata_blob_id;

      /// §VIPLE-WAKE：plane 失去 framebuffer 的起點（螢幕被關掉）
      std::optional<std::chrono::steady_clock::time_point> fb_lost_since;

      kms_vblank::stats_t vblank_stats;  ///< 取樣離最近一次螢幕更新多遠（只有擷取執行緒碰）

      int cursor_plane_id;
      bool panel_rotated = false;  ///< §CLIENT-CURSOR：init() 依 panel orientation 判定，發布快照時帶給取樣端
      unsigned long published_cursor_serial = 0;  ///< §CLIENT-CURSOR：已發布快照的那一版 serial（點陣只在它變時才複製）
      std::shared_ptr<const std::vector<std::uint8_t>> published_cursor_pixels;  ///< §CLIENT-CURSOR：已發布的那一份點陣
      std::unordered_map<std::string, std::uint32_t> cursor_prop_ids;
      std::vector<std::uint32_t> other_cursor_planes;  ///< 同一張卡上其他的游標平面
      std::chrono::steady_clock::time_point next_other_cursor_check {};
      bool other_crtc_cursor = false;
      std::chrono::steady_clock::time_point next_hdr_check {};
      cursor_t captured_cursor {};

      card_t card;
      std::string probe_card_node;  ///< §PROBE-CACHE-2D：init() 選中的 /dev/dri 節點名稱（"card1"）；沒選到是空的
      std::uint64_t capture_rdev = platf::flat_mv_hint::k_none;  ///< §FLAT-MV-HINT-SESSION：init() 選中的那張卡的 DRM 節點

      /// §FLAT-MV-HINT-SESSION：把擷取所在的卡記在編碼裝置上。同一個 display 之後重建的編碼裝置都拿到同一個值
      std::unique_ptr<avcodec_encode_device_t> bind_capture_gpu(std::unique_ptr<avcodec_encode_device_t> device) const {
        if (device) {
          device->capture_drm_rdev = capture_rdev;
        }
        return device;
      }
    };

    /// §CAP-HEAL：這個編碼器與這一場的格式能不能改用讀回記憶體的擷取
    bool copy_supported(mem_type_e mem_type, const ::video::config_t &config) {
      const auto enc = mem_type == mem_type_e::cuda  ? cap_heal::encoder_e::cuda :
                       mem_type == mem_type_e::vaapi ? cap_heal::encoder_e::vaapi :
                                                       cap_heal::encoder_e::other;
      return cap_heal::copy_supported(enc, config.dynamicRange != 0, config.chromaSamplingType != 0);
    }

    class display_ram_t: public display_t {
    public:
      /// healing：§CAP-HEAL 這一場因為編碼器匯入不了畫面才改用這一種（平常不是）
      display_ram_t(mem_type_e mem_type, bool healing = false):
          display_t(mem_type),
          healing {healing} {
      }

      int init(const std::string &display_name, const ::video::config_t &config) {
        if (!gbm::create_device) {
          BOOST_LOG(warning) << "libgbm not initialized"sv;
          return -1;
        }

        if (display_t::init(display_name, config)) {
          return -1;
        }

        // §DRM-BROKER：gbm 在 card 節點上畫圖要通過 DRM 認證的 fd，由小行程開；沒有小行程時用 card.fd
        if (drm_broker::running()) {
          gbm_fd.el = drm_broker::open_card(card.path.c_str());
        }
        gbm.reset(gbm::create_device(gbm_fd.el >= 0 ? gbm_fd.el : card.fd.el));
        if (!gbm) {
          BOOST_LOG(error) << "Couldn't create GBM device: ["sv << util::hex(eglGetError()).to_string_view() << ']';
          return -1;
        }

        display = egl::make_display(gbm.get());
        if (!display) {
          return -1;
        }

        auto ctx_opt = egl::make_ctx(display.get());
        if (!ctx_opt) {
          return -1;
        }

        ctx = std::move(*ctx_opt);

        return 0;
      }

      capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
        view_phase_reset();  // §VIEW-PHASE 第二輪：擷取（重新）開始，控制器乾淨重來
        auto next_frame = std::chrono::steady_clock::now();

        sleep_overshoot_logger.reset();

        while (true) {
          auto now = std::chrono::steady_clock::now();

          // §VIEW-PHASE：這一張先把節拍原點移 delta 再睡，之後照常累加，
          // 觀看端沒協商到時 view_phase_step() 恆為 0，行為與以前逐項相同。
          next_frame += std::chrono::microseconds(view_phase_step());
          if (next_frame > now) {
            std::this_thread::sleep_for(next_frame - now);
            sleep_overshoot_logger.first_point(next_frame);
            sleep_overshoot_logger.second_point_now_and_log();
          }

          next_frame += delay.get();
          if (next_frame < now) {  // some major slowdown happened; we couldn't keep up
            next_frame = now + delay.get();
          }

          std::shared_ptr<platf::img_t> img_out;
          // §CLIENT-CURSOR：觀看端自己顯示游標時影像不畫（update_cursor() 在 refresh() 裡照舊跑、快照照舊發布）。
          // 本迴圈是節拍輪詢：旗標一變下一圈就送一張新影像，畫面靜止時也是，不會留下舊游標。
          auto status = snapshot(pull_free_image_cb, img_out, 1000ms, *cursor && !client_cursor_suppressed.load(std::memory_order_relaxed));
          switch (status) {
            case platf::capture_e::reinit:
            case platf::capture_e::error:
            case platf::capture_e::interrupted:
              return status;
            case platf::capture_e::timeout:
              if (!push_captured_image_cb(std::move(img_out), false)) {
                return platf::capture_e::ok;
              }
              break;
            case platf::capture_e::ok:
              if (!push_captured_image_cb(std::move(img_out), true)) {
                return platf::capture_e::ok;
              }
              break;
            default:
              BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
              return status;
          }
        }

        return capture_e::ok;
      }

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
#ifdef SUNSHINE_BUILD_VAAPI
        if (mem_type == mem_type_e::vaapi) {
          return bind_capture_gpu(va::make_avcodec_encode_device(width, height, false));
        }
#endif

#ifdef SUNSHINE_BUILD_CUDA
        if (mem_type == mem_type_e::cuda) {
          return bind_capture_gpu(cuda::make_avcodec_encode_device(width, height, false));
        }
#endif

        return bind_capture_gpu(std::make_unique<avcodec_encode_device_t>());
      }

      void blend_cursor(img_t &img) {
        if (!img.data || captured_cursor.src_w == 0 || captured_cursor.src_h == 0 ||
            captured_cursor.pixels.size() < (size_t) captured_cursor.src_w * captured_cursor.src_h * 4) {
          return;
        }

        // TODO: Cursor scaling is not supported in this codepath.
        // We always draw the cursor at the source size.
        auto pixels = (int *) img.data;

        int32_t screen_height = img.height;
        int32_t screen_width = img.width;

        // This is the position in the target that we will start drawing the cursor
        auto cursor_x = std::max<int32_t>(0, captured_cursor.x - img_offset_x);
        auto cursor_y = std::max<int32_t>(0, captured_cursor.y - img_offset_y);
        if (cursor_x >= screen_width || cursor_y >= screen_height) {
          return;
        }

        // If the cursor is partially off screen, the coordinates may be negative
        // which means we will draw the top-right visible portion of the cursor only.
        auto cursor_delta_x = cursor_x - std::max<int32_t>(-captured_cursor.src_w, captured_cursor.x - img_offset_x);
        auto cursor_delta_y = cursor_y - std::max<int32_t>(-captured_cursor.src_h, captured_cursor.y - img_offset_y);

        auto delta_height = std::min<uint32_t>(captured_cursor.src_h, std::max<int32_t>(0, screen_height - cursor_y)) - cursor_delta_y;
        auto delta_width = std::min<uint32_t>(captured_cursor.src_w, std::max<int32_t>(0, screen_width - cursor_x)) - cursor_delta_x;
        for (auto y = 0; y < delta_height; ++y) {
          // Offset into the cursor image to skip drawing the parts of the cursor image that are off screen
          //
          // NB: We must access the elements via the data() function because cursor_end may point to the
          // the first element beyond the valid range of the vector. Using vector's [] operator in that
          // manner is undefined behavior (and triggers errors when using debug libc++), while doing the
          // same with an array is fine.
          auto cursor_begin = (uint32_t *) &captured_cursor.pixels.data()[((y + cursor_delta_y) * captured_cursor.src_w + cursor_delta_x) * 4];
          auto cursor_end = (uint32_t *) &captured_cursor.pixels.data()[((y + cursor_delta_y) * captured_cursor.src_w + delta_width + cursor_delta_x) * 4];

          auto pixels_begin = &pixels[(y + cursor_y) * (img.row_pitch / img.pixel_pitch) + cursor_x];

          std::for_each(cursor_begin, cursor_end, [&](uint32_t cursor_pixel) {
            auto colors_in = (uint8_t *) pixels_begin;

            auto alpha = (*(uint *) &cursor_pixel) >> 24u;
            if (alpha == 255) {
              *pixels_begin = cursor_pixel;
            } else {
              auto colors_out = (uint8_t *) &cursor_pixel;
              colors_in[0] = colors_out[0] + (colors_in[0] * (255 - alpha) + 255 / 2) / 255;
              colors_in[1] = colors_out[1] + (colors_in[1] * (255 - alpha) + 255 / 2) / 255;
              colors_in[2] = colors_out[2] + (colors_in[2] * (255 - alpha) + 255 / 2) / 255;
            }
            ++pixels_begin;
          });
        }
      }

      capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor) {
        file_t fb_fd[4];

        egl::surface_descriptor_t sd;

        std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
        auto status = refresh(fb_fd, &sd, frame_timestamp);
        if (status != capture_e::ok) {
          return status;
        }

        auto rgb_opt = egl::import_source(display.get(), sd);

        if (!rgb_opt) {
          if (healing && cap_heal::with_state([](auto &s) {
                return s.copy_failed();
              })) {
            BOOST_LOG(warning) << "[VIPLE-CAP-IMPORT] the capture side could not import the frame either; going back to the regular capture, no more rebuilds in this session"sv;
          }
          return capture_e::error;
        }

        auto &rgb = *rgb_opt;

        gl::ctx.BindTexture(GL_TEXTURE_2D, rgb->tex[0]);

        // Don't remove these lines, see https://github.com/LizardByte/Sunshine/issues/453
        int h;
        int w;
        gl::ctx.GetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
        gl::ctx.GetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
        BOOST_LOG(debug) << "width and height: w "sv << w << " h "sv << h;

        if (!pull_free_image_cb(img_out)) {
          return platf::capture_e::interrupted;
        }

        gl::ctx.GetTextureSubImage(rgb->tex[0], 0, img_offset_x, img_offset_y, 0, width, height, 1, GL_BGRA, GL_UNSIGNED_BYTE, img_out->height * img_out->row_pitch, img_out->data);

        img_out->frame_timestamp = frame_timestamp;

        if (healing) {
          import_diag::note_ok();  // 有畫面：虛擬螢幕的退回不可以因為「一張都沒有」提早結束
          if (cap_heal::with_state([](auto &s) {
                return s.copy_good();
              })) {
            BOOST_LOG(info) << "[VIPLE-CAP-IMPORT] the capture now reads frames back through system memory (step=cpu-copy)"sv;
          }
        }

        if (cursor && captured_cursor.visible) {
          blend_cursor(*img_out);
        }

        return capture_e::ok;
      }

      std::shared_ptr<img_t> alloc_img() override {
        auto img = std::make_shared<kms_img_t>();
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

      file_t gbm_fd;  ///< 要比 gbm 晚關
      gbm::gbm_t gbm;
      egl::display_t display;
      egl::ctx_t ctx;
      const bool healing;
    };

    class display_vram_t: public display_t {
    public:
      display_vram_t(mem_type_e mem_type):
          display_t(mem_type) {
      }

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) override {
#ifdef SUNSHINE_BUILD_VAAPI
        if (mem_type == mem_type_e::vaapi) {
          // §REVIEW-1215 SV-R007：交給 VAAPI 的那一份 fd 也加 CLOEXEC（同上面的 render_fd）。
          return bind_capture_gpu(va::make_avcodec_encode_device(width, height, fcntl(card.render_fd.el, F_DUPFD_CLOEXEC, 0), img_offset_x, img_offset_y, true));
        }
#endif

#ifdef SUNSHINE_BUILD_VULKAN
        if (mem_type == mem_type_e::vulkan) {
          return bind_capture_gpu(vk::make_avcodec_encode_device_vram(width, height, img_offset_x, img_offset_y));
        }
#endif

#ifdef SUNSHINE_BUILD_CUDA
        if (mem_type == mem_type_e::cuda) {
          return bind_capture_gpu(cuda::make_avcodec_gl_encode_device(width, height, img_offset_x, img_offset_y, capture_rdev));
        }
#endif

        BOOST_LOG(error) << "Unsupported pixel format for egl::display_vram_t: "sv << platf::from_pix_fmt(pix_fmt);
        return nullptr;
      }

      std::shared_ptr<img_t> alloc_img() override {
        auto img = std::make_shared<egl::img_descriptor_t>();

        img->width = width;
        img->height = height;
        img->serial = std::numeric_limits<decltype(img->serial)>::max();
        img->data = nullptr;
        img->pixel_pitch = 4;

        img->sequence = 0;
        std::fill_n(img->sd.fds, 4, -1);

        return img;
      }

      int dummy_img(platf::img_t *img) override {
        // Empty images are recognized as dummies by the zero sequence number
        return 0;
      }

      capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) {
        view_phase_reset();  // §VIEW-PHASE 第二輪：擷取（重新）開始，控制器乾淨重來
        auto next_frame = std::chrono::steady_clock::now();
        if (stream_capture) {
          cap_heal::with_state([](auto &s) {
            s.attach(import_diag::ok_count(), import_diag::fail_count());
          });
        }

        sleep_overshoot_logger.reset();

        while (true) {
          auto now = std::chrono::steady_clock::now();

          // §VIEW-PHASE：這一張先把節拍原點移 delta 再睡，之後照常累加，
          // 觀看端沒協商到時 view_phase_step() 恆為 0，行為與以前逐項相同。
          next_frame += std::chrono::microseconds(view_phase_step());
          if (next_frame > now) {
            std::this_thread::sleep_for(next_frame - now);
            sleep_overshoot_logger.first_point(next_frame);
            sleep_overshoot_logger.second_point_now_and_log();
          }

          next_frame += delay.get();
          if (next_frame < now) {  // some major slowdown happened; we couldn't keep up
            next_frame = now + delay.get();
          }

          if (needs_rebuild()) {
            return capture_e::reinit;
          }

          std::shared_ptr<platf::img_t> img_out;
          // §CLIENT-CURSOR：觀看端自己顯示游標時影像不畫（update_cursor() 在 refresh() 裡照舊跑、快照照舊發布）。
          // 本迴圈是節拍輪詢：旗標一變下一圈就送一張新影像，畫面靜止時也是，不會留下舊游標。
          auto status = snapshot(pull_free_image_cb, img_out, 1000ms, *cursor && !client_cursor_suppressed.load(std::memory_order_relaxed));
          switch (status) {
            case platf::capture_e::reinit:
            case platf::capture_e::error:
            case platf::capture_e::interrupted:
              return status;
            case platf::capture_e::timeout:
              if (!push_captured_image_cb(std::move(img_out), false)) {
                return platf::capture_e::ok;
              }
              break;
            case platf::capture_e::ok:
              if (!push_captured_image_cb(std::move(img_out), true)) {
                return platf::capture_e::ok;
              }
              break;
            default:
              BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
              return status;
          }
        }

        return capture_e::ok;
      }

      /// §CAP-HEAL：編碼器連續匯入不了這裡給的畫面時，要不要重建擷取（規則與上限見 capture_heal_policy.h）
      bool needs_rebuild() {
        if (!stream_capture) {
          return false;
        }
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto d = cap_heal::with_state([&](auto &s) {
          return s.poll(now_ms, import_diag::ok_count(), import_diag::fail_count(), copy_available);
        });
        if (d.recovered) {
          BOOST_LOG(info) << "[VIPLE-CAP-IMPORT] recovered: the encoder imports frames again after the capture was rebuilt"sv;
        }
        if (d.exhausted) {
          BOOST_LOG(error) << "[VIPLE-CAP-IMPORT] still no importable frame after "sv << cap_heal::k_max_rebuilds
                           << " capture rebuilds; not rebuilding the capture again"sv;
        }
        if (d.step == cap_heal::step_e::none) {
          return false;
        }
        BOOST_LOG(warning) << "[VIPLE-CAP-IMPORT] "sv << d.streak << " frames in a row could not be imported by the encoder; rebuilding the capture (step="sv
                           << cap_heal::step_name(d.step) << ", rebuild "sv << d.rebuild << " of "sv << cap_heal::k_max_rebuilds << ')';
        return true;
      }

      capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds /* timeout */, bool cursor) {
        file_t fb_fd[4];

        if (!pull_free_image_cb(img_out)) {
          return platf::capture_e::interrupted;
        }
        auto img = (egl::img_descriptor_t *) img_out.get();
        img->reset();

        auto status = refresh(fb_fd, &img->sd, img->frame_timestamp);
        if (status != capture_e::ok) {
          // §REVIEW-1207：refresh 可能已把 fd 填進 img->sd 才回 reinit／error；那些 fd 由 fb_fd 在這裡關掉，
          // img 裡的編號要清掉，不然下次 img->reset() 會再關一次（可能關到別處剛拿到的同號 fd）
          for (auto x = 0; x < 4; ++x) {
            img->sd.fds[x] = -1;
          }
          return status;
        }

        img->sequence = ++sequence;

        if (cursor && captured_cursor.visible) {
          // Copy new cursor pixel data if it's been updated
          if (img->serial != captured_cursor.serial) {
            img->buffer = captured_cursor.pixels;
            img->serial = captured_cursor.serial;
          }

          img->x = captured_cursor.x;
          img->y = captured_cursor.y;
          img->src_w = captured_cursor.src_w;
          img->src_h = captured_cursor.src_h;
          img->width = captured_cursor.dst_w;
          img->height = captured_cursor.dst_h;
          img->pixel_pitch = 4;
          img->row_pitch = img->pixel_pitch * img->width;
          img->data = img->buffer.data();
        } else {
          img->data = nullptr;
        }

        for (auto x = 0; x < 4; ++x) {
          fb_fd[x].release();
        }
        return capture_e::ok;
      }

      int init(const std::string &display_name, const ::video::config_t &config) {
        if (display_t::init(display_name, config)) {
          return -1;
        }
        stream_capture = config.streamCapture;
        copy_available = copy_supported(mem_type, config);

#ifdef SUNSHINE_BUILD_VAAPI
        if (mem_type == mem_type_e::vaapi && !va::validate(card.render_fd.el)) {
          BOOST_LOG(warning) << "Monitor "sv << display_name << " doesn't support hardware encoding. Reverting back to GPU -> RAM -> GPU"sv;
          return -1;
        }
#endif

#ifndef SUNSHINE_BUILD_CUDA
        if (mem_type == mem_type_e::cuda) {
          BOOST_LOG(warning) << "Attempting to use NVENC without CUDA support. Reverting back to GPU -> RAM -> GPU"sv;
          return -1;
        }
#endif

        return 0;
      }

      std::uint64_t sequence {};
      bool stream_capture = false;  ///< §CAP-HEAL：真的串流場次（不是編碼器探測）
      bool copy_available = false;  ///< §CAP-HEAL：這個編碼器與格式收得下讀回記憶體的畫面
    };

  }  // namespace kms

  std::shared_ptr<display_t> kms_display(mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config) {
    if (config.streamCapture && kms::copy_supported(hwdevice_type, config) && cap_heal::with_state([](const auto &s) {
          return s.copy_mode();
        })) {
      // §CAP-HEAL：這一場的編碼器匯入不了擷取的畫面，改由擷取端讀回記憶體。建不起來就照原本的順序
      auto disp = std::make_shared<kms::display_ram_t>(hwdevice_type, true);
      if (!disp->init(display_name, config)) {
        return disp;
      }
      if (cap_heal::with_state([](auto &s) {
            return s.copy_failed();
          })) {
        BOOST_LOG(warning) << "[VIPLE-CAP-IMPORT] could not set up the system memory capture; going back to the regular capture, no more rebuilds in this session"sv;
      }
    }

    if (hwdevice_type == mem_type_e::vaapi || hwdevice_type == mem_type_e::cuda || hwdevice_type == mem_type_e::vulkan) {
      auto disp = std::make_shared<kms::display_vram_t>(hwdevice_type);

      if (!disp->init(display_name, config)) {
        return disp;
      }

      // In the case of failure, attempt the old method for VAAPI
    }

    auto disp = std::make_shared<kms::display_ram_t>(hwdevice_type);

    if (disp->init(display_name, config)) {
      return nullptr;
    }

    return disp;
  }

  /**
   * On Wayland, it's not possible to determine the position of the monitor on the desktop with KMS.
   * Wayland does allow applications to query attached monitors on the desktop,
   * however, the naming scheme is not standardized across implementations.
   *
   * As a result, correlating the KMS output to the wayland outputs is guess work at best.
   * But, it's necessary for absolute mouse coordinates to work.
   *
   * This is an ugly hack :(
   */
  void correlate_to_wayland(std::vector<kms::card_descriptor_t> &cds) {
    auto monitors = wl::monitors();

    BOOST_LOG(info) << "-------- Start of KMS monitor list --------"sv;

    for (auto &monitor : monitors) {
      std::string_view name = monitor->name;

      // Try to convert names in the format:
      // {type}-{index}
      // {index} is n'th occurrence of {type}
      auto index_begin = name.find_last_of('-');

      std::uint32_t index;
      if (index_begin == std::string_view::npos) {
        index = 1;
      } else {
        index = std::max<int64_t>(1, util::from_view(name.substr(index_begin + 1)));
      }

      auto type = kms::from_view(name.substr(0, index_begin));

      for (auto &card_descriptor : cds) {
        for (auto &[_, monitor_descriptor] : card_descriptor.crtc_to_monitor) {
          if (monitor_descriptor.index == index && monitor_descriptor.type == type) {
            monitor_descriptor.viewport.offset_x = monitor->viewport.offset_x;
            monitor_descriptor.viewport.offset_y = monitor->viewport.offset_y;
            monitor_descriptor.viewport.logical_width = monitor->viewport.logical_width;
            monitor_descriptor.viewport.logical_height = monitor->viewport.logical_height;

            // A sanity check, it's guesswork after all.
            if (
              monitor_descriptor.viewport.width != monitor->viewport.width ||
              monitor_descriptor.viewport.height != monitor->viewport.height
            ) {
              BOOST_LOG(warning)
                << "Mismatch on expected Resolution compared to actual resolution: "sv
                << monitor_descriptor.viewport.width << 'x' << monitor_descriptor.viewport.height
                << " vs "sv
                << monitor->viewport.width << 'x' << monitor->viewport.height;
            }

            BOOST_LOG(info) << "Monitor " << monitor_descriptor.monitor_index << " is "sv << name << ": "sv << monitor->description;
            goto break_for_loop;
          }
        }
      }
    break_for_loop:

      BOOST_LOG(verbose) << "Reduced to name: "sv << name << ": "sv << index;
    }

    BOOST_LOG(info) << "--------- End of KMS monitor list ---------"sv;
  }

  // A list of names of displays accepted as display_name
  std::vector<std::string> kms_display_names(mem_type_e hwdevice_type) {
    int count = 0;

    if (!fs::exists("/dev/dri")) {
      BOOST_LOG(warning) << "Couldn't find /dev/dri, kmsgrab won't be enabled"sv;
      return {};
    }

    if (!gbm::create_device) {
      BOOST_LOG(warning) << "libgbm not initialized"sv;
      return {};
    }

    kms::conn_type_count_t conn_type_count;

    std::vector<kms::card_descriptor_t> cds;
    std::vector<std::string> display_names;

    fs::path card_dir {"/dev/dri"sv};
    for (auto &entry : kms::sorted_dri_cards(card_dir)) {  // §KMS-CARD-ORDER
      auto file = entry.path().filename();

      auto filestring = file.generic_string();
      if (std::string_view {filestring}.substr(0, 4) != "card"sv) {
        continue;
      }

      kms::card_t card;
      if (card.init(entry.path().c_str())) {
        continue;
      }

      // Skip non-Nvidia cards if we're looking for CUDA devices
      // unless NVENC is selected manually by the user
      if (hwdevice_type == mem_type_e::cuda && !card.is_nvidia()) {
        BOOST_LOG(debug) << file << " is not a CUDA device"sv;
        if (config::video.encoder == "nvenc") {
          BOOST_LOG(warning) << "Using NVENC with your display connected to a different GPU may not work properly!"sv;
        } else {
          continue;
        }
      }

      // Skip Nvidia cards if we're looking for VAAPI devices
      // This is important for hybrid GPU laptops where the display
      // may be connected through NVIDIA but rendering happens on Intel
      if (hwdevice_type == mem_type_e::vaapi && card.is_nvidia()) {
        BOOST_LOG(debug) << file << " is an NVIDIA card, skipping for VAAPI"sv;
        continue;
      }

      auto crtc_to_monitor = kms::map_crtc_to_monitor(card.monitors(conn_type_count));

      auto end = std::end(card);
      for (auto plane = std::begin(card); plane != end; ++plane) {
        // Skip unused planes
        if (!plane->fb_id) {
          continue;
        }

        if (card.is_cursor(plane->plane_id)) {
          continue;
        }

        auto fb = card.fb(plane.get(), false);
        if (!fb) {
          BOOST_LOG(error) << "Couldn't get drm fb for plane ["sv << plane->fb_id << "]: "sv << strerror(errno);
          continue;
        }

        if (!fb->granted[0]) {
          BOOST_LOG(error) << "Couldn't get handle for DRM Framebuffer ["sv << plane->fb_id << "]: Probably not permitted"sv;
#if defined(SUNSHINE_BUILD_FLATPAK) || defined(SUNSHINE_BUILD_APPIMAGE)
          BOOST_LOG((config::video.capture == "kms") ? fatal : error)
            << "AppImage and Flatpak do not support KMS capture. Use another capture method."sv;
#elif defined(SUNSHINE_BUILD_PORTABLE)
          // 可攜版不是 AppImage：handle 拿不到多半是實體檔上的 setcap 掉了。
          BOOST_LOG((config::video.capture == "kms") ? fatal : error)
            << "[VIPLE-KMS] no DRM framebuffer handle (permission). Re-run install.sh to apply setcap (cap_sys_admin)."sv;
#endif
          break;
        }

        // This appears to return the offset of the monitor
        auto crtc = card.crtc(plane->crtc_id);
        if (!crtc) {
          BOOST_LOG(error) << "Couldn't get CRTC info: "sv << strerror(errno);
          continue;
        }

        auto it = crtc_to_monitor.find(plane->crtc_id);
        if (it != std::end(crtc_to_monitor)) {
          it->second.viewport = platf::touch_port_t {
            (int) crtc->x,
            (int) crtc->y,
            (int) crtc->width,
            (int) crtc->height,
          };
          it->second.monitor_index = count;
        }

        kms::env_width = std::max(kms::env_width, (int) (crtc->x + crtc->width));
        kms::env_height = std::max(kms::env_height, (int) (crtc->y + crtc->height));

        kms::print(plane.get(), fb.get(), crtc.get());

        display_names.emplace_back(std::to_string(count++));
      }

      cds.emplace_back(kms::card_descriptor_t {
        std::move(file),
        std::move(crtc_to_monitor),
      });
    }

    if (!wl::init()) {
      correlate_to_wayland(cds);
    }

    // Deduce the full virtual desktop size
    kms::env_width = 0;
    kms::env_height = 0;

    kms::env_logical_width = 0;
    kms::env_logical_height = 0;

    for (auto &card_descriptor : cds) {
      for (auto &[_, monitor_descriptor] : card_descriptor.crtc_to_monitor) {
        BOOST_LOG(debug) << "Monitor description"sv;
        BOOST_LOG(debug) << "Resolution: "sv << monitor_descriptor.viewport.width << 'x' << monitor_descriptor.viewport.height;
        BOOST_LOG(debug) << "Offset: "sv << monitor_descriptor.viewport.offset_x << 'x' << monitor_descriptor.viewport.offset_y;

        kms::env_width = std::max(kms::env_width, (int) (monitor_descriptor.viewport.offset_x + monitor_descriptor.viewport.width));
        kms::env_height = std::max(kms::env_height, (int) (monitor_descriptor.viewport.offset_y + monitor_descriptor.viewport.height));

        kms::env_logical_height = std::max(kms::env_logical_height, (int) (monitor_descriptor.viewport.offset_y + monitor_descriptor.viewport.logical_height));
        kms::env_logical_width = std::max(kms::env_logical_width, (int) (monitor_descriptor.viewport.offset_x + monitor_descriptor.viewport.logical_width));
      }
    }

    BOOST_LOG(debug) << "Desktop resolution: "sv << kms::env_width << 'x' << kms::env_height;

    kms::card_descriptors = std::move(cds);

    return display_names;
  }

}  // namespace platf
