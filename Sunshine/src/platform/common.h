/**
 * @file src/platform/common.h
 * @brief Declarations for common platform specific utilities.
 */
#pragma once

// standard includes
#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>  // §VIEW-PHASE: 30 秒 log 的小數格式
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <boost/core/noncopyable.hpp>
#ifndef _WIN32
  #include <boost/asio.hpp>
  #include <boost/process/v1.hpp>
#endif

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/thread_safe.h"
#include "src/utility.h"
#include "src/client_cursor.h"        // §CLIENT-CURSOR
#include "src/view_phase_policy.h"  // §VIEW-PHASE
#include "src/video_colorspace.h"
#include "src/vr/vr_frame_meta.h"

extern "C" {
#include <moonlight-common-c/src/Limelight.h>
}

using namespace std::literals;

struct sockaddr;
struct AVFrame;
struct AVBufferRef;
struct AVHWFramesContext;
struct AVCodecContext;
struct AVDictionary;

#ifdef _WIN32
// Forward declarations of boost classes to avoid having to include boost headers
// here, which results in issues with Windows.h and WinSock2.h include order.
namespace boost {
  namespace asio {
    namespace ip {
      class address;
    }  // namespace ip
  }  // namespace asio

  namespace filesystem {
    class path;
  }

  namespace process::v1 {
    class child;
    class group;
    template<typename Char>
    class basic_environment;
    typedef basic_environment<char> environment;
  }  // namespace process::v1
}  // namespace boost
#endif
namespace video {
  struct config_t;
  struct vr_game_mv_job_t;  // src/vr/vr_game_mv_job.h
}  // namespace video

namespace nvenc {
  class nvenc_base;
}

namespace cursor_visibility {
  enum class sample_e : std::uint8_t;  // src/cursor_visibility.h
}

namespace platf {
  // Limited by bits in activeGamepadMask
  constexpr auto MAX_GAMEPADS = 16;

  constexpr std::uint32_t DPAD_UP = 0x0001;
  constexpr std::uint32_t DPAD_DOWN = 0x0002;
  constexpr std::uint32_t DPAD_LEFT = 0x0004;
  constexpr std::uint32_t DPAD_RIGHT = 0x0008;
  constexpr std::uint32_t START = 0x0010;
  constexpr std::uint32_t BACK = 0x0020;
  constexpr std::uint32_t LEFT_STICK = 0x0040;
  constexpr std::uint32_t RIGHT_STICK = 0x0080;
  constexpr std::uint32_t LEFT_BUTTON = 0x0100;
  constexpr std::uint32_t RIGHT_BUTTON = 0x0200;
  constexpr std::uint32_t HOME = 0x0400;
  constexpr std::uint32_t A = 0x1000;
  constexpr std::uint32_t B = 0x2000;
  constexpr std::uint32_t X = 0x4000;
  constexpr std::uint32_t Y = 0x8000;
  constexpr std::uint32_t PADDLE1 = 0x010000;
  constexpr std::uint32_t PADDLE2 = 0x020000;
  constexpr std::uint32_t PADDLE3 = 0x040000;
  constexpr std::uint32_t PADDLE4 = 0x080000;
  constexpr std::uint32_t TOUCHPAD_BUTTON = 0x100000;
  constexpr std::uint32_t MISC_BUTTON = 0x200000;

  struct supported_gamepad_t {
    std::string name;
    bool is_enabled;
    std::string reason_disabled;
  };

  enum class gamepad_feedback_e {
    rumble,  ///< Rumble
    rumble_triggers,  ///< Rumble triggers
    set_motion_event_state,  ///< Set motion event state
    set_rgb_led,  ///< Set RGB LED
    set_adaptive_triggers,  ///< Set adaptive triggers
    sc_hid_feature_request,  ///< §SC-HID: request client to forward feature report from real SC
  };

  struct gamepad_feedback_msg_t {
    static gamepad_feedback_msg_t make_rumble(std::uint16_t id, std::uint16_t lowfreq, std::uint16_t highfreq) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::rumble;
      msg.id = id;
      msg.data.rumble = {lowfreq, highfreq};
      return msg;
    }

    static gamepad_feedback_msg_t make_rumble_triggers(std::uint16_t id, std::uint16_t left, std::uint16_t right) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::rumble_triggers;
      msg.id = id;
      msg.data.rumble_triggers = {left, right};
      return msg;
    }

    static gamepad_feedback_msg_t make_motion_event_state(std::uint16_t id, std::uint8_t motion_type, std::uint16_t report_rate) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::set_motion_event_state;
      msg.id = id;
      msg.data.motion_event_state.motion_type = motion_type;
      msg.data.motion_event_state.report_rate = report_rate;
      return msg;
    }

    static gamepad_feedback_msg_t make_rgb_led(std::uint16_t id, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::set_rgb_led;
      msg.id = id;
      msg.data.rgb_led = {r, g, b};
      return msg;
    }

    static gamepad_feedback_msg_t make_adaptive_triggers(std::uint16_t id, uint8_t event_flags, uint8_t type_left, uint8_t type_right, const std::array<uint8_t, 10> &left, const std::array<uint8_t, 10> &right) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::set_adaptive_triggers;
      msg.id = id;
      msg.data.adaptive_triggers = {.event_flags = event_flags, .type_left = type_left, .type_right = type_right, .left = left, .right = right};
      return msg;
    }

    gamepad_feedback_e type;
    std::uint16_t id;

    union {
      struct {
        std::uint16_t lowfreq;
        std::uint16_t highfreq;
      } rumble;

      struct {
        std::uint16_t left_trigger;
        std::uint16_t right_trigger;
      } rumble_triggers;

      struct {
        std::uint16_t report_rate;
        std::uint8_t motion_type;
      } motion_event_state;

      struct {
        std::uint8_t r;
        std::uint8_t g;
        std::uint8_t b;
      } rgb_led;

      struct {
        uint16_t controllerNumber;
        uint8_t event_flags;
        uint8_t type_left;
        uint8_t type_right;
        std::array<uint8_t, 10> left;
        std::array<uint8_t, 10> right;
      } adaptive_triggers;

      // §SC-HID Phase 2C：透明 feature proxy 的「Steam 待辦事件」轉發到 client。
      struct {
        uint8_t reportId;   // HID report id Steam targeted (0x01)
        uint8_t op;         // 1 = GET (client re-reads real SC), 2 = SET (forward query to SC)
        uint8_t seq;        // round-trip cookie
        uint8_t queryLen;   // valid bytes in query (op=SET)
        uint8_t query[64];  // bytes Steam sent via SET_FEATURE
      } sc_hid_feature;
    } data;

    static gamepad_feedback_msg_t make_sc_hid_feature_request(uint8_t reportId, uint8_t op,
                                                              uint8_t seq, const uint8_t *query,
                                                              uint8_t queryLen) {
      gamepad_feedback_msg_t msg;
      msg.type = gamepad_feedback_e::sc_hid_feature_request;
      msg.id = 0;
      msg.data.sc_hid_feature.reportId = reportId;
      msg.data.sc_hid_feature.op = op;
      msg.data.sc_hid_feature.seq = seq;
      uint8_t n = queryLen > 64 ? 64 : queryLen;
      msg.data.sc_hid_feature.queryLen = n;
      for (uint8_t i = 0; i < 64; i++) {
        msg.data.sc_hid_feature.query[i] = (query && i < n) ? query[i] : 0;
      }
      return msg;
    }
  };

  using feedback_queue_t = safe::mail_raw_t::queue_t<gamepad_feedback_msg_t>;

  namespace speaker {
    enum speaker_e {
      FRONT_LEFT,  ///< Front left
      FRONT_RIGHT,  ///< Front right
      FRONT_CENTER,  ///< Front center
      LOW_FREQUENCY,  ///< Low frequency
      BACK_LEFT,  ///< Back left
      BACK_RIGHT,  ///< Back right
      SIDE_LEFT,  ///< Side left
      SIDE_RIGHT,  ///< Side right
      MAX_SPEAKERS,  ///< Maximum number of speakers
    };

    constexpr std::uint8_t map_stereo[] {
      FRONT_LEFT,
      FRONT_RIGHT
    };
    constexpr std::uint8_t map_surround51[] {
      FRONT_LEFT,
      FRONT_RIGHT,
      FRONT_CENTER,
      LOW_FREQUENCY,
      BACK_LEFT,
      BACK_RIGHT,
    };
    constexpr std::uint8_t map_surround71[] {
      FRONT_LEFT,
      FRONT_RIGHT,
      FRONT_CENTER,
      LOW_FREQUENCY,
      BACK_LEFT,
      BACK_RIGHT,
      SIDE_LEFT,
      SIDE_RIGHT,
    };
  }  // namespace speaker

  enum class mem_type_e {
    system,  ///< System memory
    vaapi,  ///< VAAPI
    dxgi,  ///< DXGI
    cuda,  ///< CUDA
    videotoolbox,  ///< VideoToolbox
    vulkan,  ///< Vulkan
    unknown  ///< Unknown
  };

  enum class pix_fmt_e {
    yuv420p,  ///< YUV 4:2:0
    yuv420p10,  ///< YUV 4:2:0 10-bit
    nv12,  ///< NV12
    p010,  ///< P010
    ayuv,  ///< AYUV
    yuv444p16,  ///< Planar 10-bit (shifted to 16-bit) YUV 4:4:4
    y410,  ///< Y410
    unknown  ///< Unknown
  };

  inline std::string_view from_pix_fmt(pix_fmt_e pix_fmt) {
    using namespace std::literals;
#define _CONVERT(x) \
  case pix_fmt_e::x: \
    return #x##sv
    switch (pix_fmt) {
      _CONVERT(yuv420p);
      _CONVERT(yuv420p10);
      _CONVERT(nv12);
      _CONVERT(p010);
      _CONVERT(ayuv);
      _CONVERT(yuv444p16);
      _CONVERT(y410);
      _CONVERT(unknown);
    }
#undef _CONVERT

    return "unknown"sv;
  }

  // Dimensions for touchscreen input
  struct touch_port_t {
    int offset_x;
    int offset_y;
    int width;
    int height;
    int logical_width;
    int logical_height;
  };

  // These values must match Limelight-internal.h's SS_FF_* constants!
  namespace platform_caps {
    typedef uint32_t caps_t;

    constexpr caps_t pen_touch = 0x01;  // Pen and touch events
    constexpr caps_t controller_touch = 0x02;  // Controller touch events
  };  // namespace platform_caps

  struct gamepad_state_t {
    std::uint32_t buttonFlags;
    std::uint8_t lt;
    std::uint8_t rt;
    std::int16_t lsX;
    std::int16_t lsY;
    std::int16_t rsX;
    std::int16_t rsY;
  };

  struct gamepad_id_t {
    // The global index is used when looking up gamepads in the platform's
    // gamepad array. It identifies gamepads uniquely among all clients.
    int globalIndex;

    // The client-relative index is the controller number as reported by the
    // client. It must be used when communicating back to the client via
    // the input feedback queue.
    std::uint8_t clientRelativeIndex;
  };

  struct gamepad_arrival_t {
    std::uint8_t type;
    std::uint16_t capabilities;
    std::uint32_t supportedButtons;
  };

  struct gamepad_touch_t {
    gamepad_id_t id;
    std::uint8_t eventType;
    std::uint32_t pointerId;
    float x;
    float y;
    float pressure;
  };

  struct gamepad_motion_t {
    gamepad_id_t id;
    std::uint8_t motionType;

    // Accel: m/s^2
    // Gyro: deg/s
    float x;
    float y;
    float z;
  };

  struct gamepad_battery_t {
    gamepad_id_t id;
    std::uint8_t state;
    std::uint8_t percentage;
  };

  struct touch_input_t {
    std::uint8_t eventType;
    std::uint16_t rotation;  // Degrees (0..360) or LI_ROT_UNKNOWN
    std::uint32_t pointerId;
    float x;
    float y;
    float pressureOrDistance;  // Distance for hover and pressure for contact
    float contactAreaMajor;
    float contactAreaMinor;
  };

  struct pen_input_t {
    std::uint8_t eventType;
    std::uint8_t toolType;
    std::uint8_t penButtons;
    std::uint8_t tilt;  // Degrees (0..90) or LI_TILT_UNKNOWN
    std::uint16_t rotation;  // Degrees (0..360) or LI_ROT_UNKNOWN
    float x;
    float y;
    float pressureOrDistance;  // Distance for hover and pressure for contact
    float contactAreaMajor;
    float contactAreaMinor;
  };

  class deinit_t {
  public:
    virtual ~deinit_t() = default;
  };

  struct img_t: std::enable_shared_from_this<img_t> {
  public:
    img_t() = default;

    img_t(img_t &&) = delete;
    img_t(const img_t &) = delete;
    img_t &operator=(img_t &&) = delete;
    img_t &operator=(const img_t &) = delete;

    std::uint8_t *data {};
    std::int32_t width {};
    std::int32_t height {};
    std::int32_t pixel_pitch {};
    std::int32_t row_pitch {};

    std::optional<std::chrono::steady_clock::time_point> frame_timestamp;

    // VipleStream 2.0 §VR（M1b S1-03）：這一幀的 VR metadata。只有 pcvr 的擷取端
    // （display_vr_t）會填；一般 session 與 M1a stub 永遠是 nullopt。
    // 影像池回收時（video.cpp 的 pull_free_image_callback）與 frame_timestamp 一起清掉，
    // 避免上一幀的 pose／frame_id 被帶到下一幀。
    std::optional<::video::vr_frame_meta_t> vr;

    virtual ~img_t() = default;
  };

  struct sink_t {
    // Play on host PC
    std::string host;

    // On macOS and Windows, it is not possible to create a virtual sink
    // Therefore, it is optional
    struct null_t {
      std::string stereo;
      std::string surround51;
      std::string surround71;
    };

    std::optional<null_t> null;
  };

  struct encode_device_t {
    virtual ~encode_device_t() = default;

    virtual int convert(platf::img_t &img) = 0;

    /// §FLAT-FRUC-SRV：取出這一張的向量 SEI NAL（含起始碼）。只有 Windows 的 D3D11 編碼裝置實作；其他回 false＝不附加
    virtual bool flat_mv_take(std::vector<uint8_t> &nal) {
      return false;
    }

    /// §VR-MV-AFTER-SEND：這一張有沒有 VR 協力向量要收尾（已 dispatch、待送停用通知、或上一輪留下的結果）。
    /// 有就建工作（停用通知可直接標 ready）回傳，沒有回 nullptr。
    virtual std::shared_ptr<video::vr_game_mv_job_t> vr_mv_begin_job() {
      return nullptr;
    }

    /// §VR-MV-AFTER-SEND：影像封包送出後收尾 VR 協力向量，寫進 job->compressed 並標 ready／failed。
    /// job 為 nullptr 時也要把已 dispatch 的收掉（統計與參考影像更新不可略過）。
    virtual void vr_mv_finish_job(const std::shared_ptr<video::vr_game_mv_job_t> & /*job*/) {
    }

    /// §VR-MV-AFTER-SEND：在硬體編碼送出後的並行視窗內只派發（dispatch）已暫存的 VR MV 計算，不在此做收尾
    virtual void vr_mv_run_staged() {
    }

    video::sunshine_colorspace_t colorspace;
    /// §FLAT-FRUC-SRV：-1＝不算向量；0＝H.264、1＝HEVC（make_encode_device 依場次設定）
    int flat_mv_codec = -1;
    int flat_mv_cell_log2 = 4;
    /// §FLAT-FRUC-SRV-AUTO：這一場主機的目標出幀率（自動停用的每幀預算＝1000/fps）
    int flat_mv_fps = 60;
    /// §FRUC-SRV-FULL-RATE：這一場開場的幀率（不隨中途改幀率變）。0＝不知道，估計器一直算
    int flat_mv_open_fps = 0;
    /// §FLAT-FRUC-SRV-AUTO：診斷用（模擬慢主機；正式設定為 0）
    int flat_mv_test_delay_ms = 0;
    int flat_mv_test_delay_secs = 0;
    /// §REVIEW-1203 #5：擷取是事件驅動（節拍由內容決定，例如 Linux portal）時為 true，
    /// 自動停用不看「出幀間隔」，只看成本。由建立編碼裝置的擷取端設定。
    bool flat_mv_content_paced = false;
    /// §FLAT-FRUC-SRV-IGPU：擷取／編碼用的顯示卡是內顯。內顯先縮一半再估（§FLAT-MV-HALF），
    /// 超支時先加粗格子、加不上去才停用。只有 Windows 會設，其他平台維持 false（Linux 的估計器自己看 Vulkan 裝置）。
    bool flat_mv_gpu_integrated = false;
    /// §FLAT-FRUC-SRV Linux：VRAM 的 dmabuf 是整張 framebuffer，向量只算這個內容矩形。寬或高為 0＝影像本身已是內容（RAM 路徑）。
    int flat_mv_origin_x = 0;
    int flat_mv_origin_y = 0;
    int flat_mv_region_w = 0;
    int flat_mv_region_h = 0;
    /// §FLAT-MV-LAYOUT：編碼輸出的影像尺寸（0＝不知道或該編碼路徑非等比置中＝不補格）。
    int flat_mv_enc_w = 0;
    int flat_mv_enc_h = 0;
    /// §FLAT-MV-HINT-SESSION Linux：這個編碼裝置吃的擷取畫面、以及它自己，各在哪個 DRM 節點（st_rdev 原值；0＝不知道）。
    /// 由擷取端與編碼裝置在建立時寫入，之後不變；向量選卡與匯入失敗的 log 只看這裡，不看行程共用的值。其他平台維持 0。
    std::uint64_t capture_drm_rdev = 0;
    std::uint64_t encoder_drm_rdev = 0;

    /// §VR-FRUC-SRV：0＝停用、1＝啟用（僅無遊戲 MV 時計算）、2＝強制覆寫遊戲 MV
    int vr_mv_mode = 0;
    int vr_mv_fps = 90;
    int vr_mv_tile_w = 0;
    int vr_mv_tile_h = 0;
    int vr_mv_fovea_pct = 100;
    int vr_mv_fovea_inset_u0 = 0;
    float vr_mv_tan_w = 3.2f;
    float vr_mv_tan_h = 3.2f;
    float vr_mv_ipd_m = 0.063f;  ///< 兩眼距離（公尺）
    float vr_mv_cx_l = 0.5f;
    float vr_mv_cx_r = 0.5f;
    float vr_mv_cy_l = 0.5f;
    float vr_mv_cy_r = 0.5f;
    int vr_mv_enc_div = 1;
    int vr_mv_live_fps = 0;  ///< §VR-MODES：driver 現在的出幀率（Hz；0＝用開場的值）
    int vr_mv_video_kbps = 0;  ///< §VR-MV-BUDGET：目前影像的目標碼率（0＝不知道）
    int vr_mv_test_delay_ms = 0;
    int vr_mv_test_delay_secs = 0;
  };

  struct avcodec_encode_device_t: encode_device_t {
    void *data {};
    AVFrame *frame {};
    /// §CUDA-CAPTURE-GPU（2026-12-20）：這個編碼裝置要用的 CUDA 裝置編號（0＝第一張，原本的行為）。
    /// Linux 的 GL→CUDA 裝置在擷取來源是另一張卡時設成那一張；其他裝置與其他平台都不動它。
    int cuda_device_index {0};

    int convert(platf::img_t &img) override {
      return -1;
    }

    virtual void apply_colorspace() {
    }

    /**
     * @brief Set the frame to be encoded.
     * @note Implementations must take ownership of 'frame'.
     */
    virtual int set_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx) {
      BOOST_LOG(error) << "Illegal call to hwdevice_t::set_frame(). Did you forget to override it?";
      return -1;
    };

    /**
     * @brief Initialize the hwframes context.
     * @note Implementations may set parameters during initialization of the hwframes context.
     */
    virtual void init_hwframes(AVHWFramesContext *frames) {};

    /**
     * @brief Provides a hook for allow platform-specific code to adjust codec options.
     * @note Implementations may set or modify codec options prior to codec initialization.
     */
    virtual void init_codec_options(AVCodecContext *ctx, AVDictionary **options) {};

    /**
     * @brief Prepare to derive a context.
     * @note Implementations may make modifications required before context derivation
     */
    virtual int prepare_to_derive_context(int hw_device_type) {
      return 0;
    };
  };

  struct nvenc_encode_device_t: encode_device_t {
    virtual bool init_encoder(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) = 0;

    nvenc::nvenc_base *nvenc = nullptr;
  };

  enum class capture_e : int {
    ok,  ///< Success
    reinit,  ///< Need to reinitialize
    timeout,  ///< Timeout
    interrupted,  ///< Capture was interrupted
    error  ///< Error
  };

  class display_t {
  public:
    /**
     * @brief Callback for when a new image is ready.
     * When display has a new image ready or a timeout occurs, this callback will be called with the image.
     * If a frame was captured, frame_captured will be true. If a timeout occurred, it will be false.
     * @retval true On success
     * @retval false On break request
     */
    using push_captured_image_cb_t = std::function<bool(std::shared_ptr<img_t> &&img, bool frame_captured)>;

    /**
     * @brief Get free image from pool.
     * Calls must be synchronized.
     * Blocks until there is free image in the pool or capture is interrupted.
     * @retval true On success, img_out contains free image
     * @retval false When capture has been interrupted, img_out contains nullptr
     */
    using pull_free_image_cb_t = std::function<bool(std::shared_ptr<img_t> &img_out)>;

    display_t() noexcept:
        offset_x {0},
        offset_y {0} {
    }

    /**
     * @brief Capture a frame.
     * @param push_captured_image_cb The callback that is called with captured image,
     * must be called from the same thread as capture()
     * @param pull_free_image_cb Capture backends call this callback to get empty image from the pool.
     * If backend uses multiple threads, calls to this callback must be synchronized.
     * Calls to this callback and push_captured_image_cb must be synchronized as well.
     * @param cursor A pointer to the flag that indicates whether the cursor should be captured as well.
     * @retval capture_e::ok When stopping
     * @retval capture_e::error On error
     * @retval capture_e::reinit When need of reinitialization
     */
    virtual capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) = 0;

    virtual std::shared_ptr<img_t> alloc_img() = 0;

    virtual int dummy_img(img_t *img) = 0;

    virtual std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e pix_fmt) {
      return nullptr;
    }

    virtual std::unique_ptr<nvenc_encode_device_t> make_nvenc_encode_device(pix_fmt_e pix_fmt) {
      return nullptr;
    }

    virtual bool is_hdr() {
      return false;
    }

    virtual bool get_hdr_metadata(SS_HDR_METADATA &metadata) {
      std::memset(&metadata, 0, sizeof(metadata));
      return false;
    }

    /**
     * @brief Check that a given codec is supported by the display device.
     * @param name The FFmpeg codec name (or similar for non-FFmpeg codecs).
     * @param config The codec configuration.
     * @return `true` if supported, `false` otherwise.
     */
    virtual bool is_codec_supported(std::string_view name, const ::video::config_t &config) {
      return true;
    }

    virtual bool is_event_driven() {
      return false;
    }

    // §FLAT-FRUC-SRV-IGPU：擷取／編碼用的顯示卡是不是內顯。Windows 以 DXGI 的
    // VendorId／DedicatedVideoMemory 判定；其他平台回 false（行為與以前相同）。
    virtual bool is_integrated_gpu() {
      return false;
    }

    // §PROBE-CACHE-2D：這個 display 建在哪一張卡（Windows：LUID＋廠商／型號／子系統／修訂版＋UMD 驅動版本）。
    // 2D 編碼器探測的快取用它確認「這次擷取的輸出和探測時是同一張卡、同一版驅動」。空字串＝說不出來（不快取）。
    // Linux：擷取後端＋擷取卡（KMS 才知道）＋全部顯示卡與核心驅動版本，見 platform/linux/probe_identity.h。
    virtual std::string probe_adapter_identity() {
      return {};
    }

    // §REVIEW-1118B：桌面 IDX_FPS_CHANGE 通知擷取端改節拍。預設什麼都不做，
    // macOS 的擷取、以及不覆寫的來源維持現況。編碼執行緒呼叫，不可在這裡阻塞。
    virtual void set_client_frame_rate(int /*fps*/) {}

    // §VIEW-PHASE 第二輪：主機螢幕更新率（×100，0＝拿不到）。只有擷取執行緒經
    // view_phase_step() 呼叫這裡，後端不需為此新增查詢——Windows 用 DXGI 已知的 mode
    // 更新率，Linux 各後端用現成的（KMS vblank 量測、X11 的 mode、Wayland wl_mode、
    // Portal 已知／估計的更新週期），沒有的後端回 0＝不調。on_report 用的是上一張的值。
    virtual std::uint32_t host_refresh_x100() {
      return 0;
    }

    // §VIEW-PHASE：觀看端每約 1 秒回報 pacer 等垂直同步的 p05／p50（0x5515，先經控制執行緒、
    // 再由編碼執行緒轉交）。這裡只上鎖轉交給政策狀態機；實際套用在各擷取後端移動節拍原點上，
    // 沒呼叫 view_phase_step() 的後端（VR 等事件驅動來源）永遠不調節拍，行為不變。
    void on_view_phase_report(const view_phase::report_t &report, std::uint64_t source_id) {
      std::lock_guard<std::mutex> lock(view_phase_mtx_);
      view_phase_ever_ = true;
      view_phase_.on_report(report, source_id, view_phase_now_ms());
    }

    /// §VIEW-PHASE 第二輪：換幀率、擷取重新開始時呼叫，控制器乾淨重來（pending 丟棄、
    /// 忘掉來源；原點的相位停在現在的位置）。
    void view_phase_reset() {
      std::lock_guard<std::mutex> lock(view_phase_mtx_);
      view_phase_.reset();
    }

    /// 擷取端每張呼叫一次：回傳「這一張把節拍原點移多少」（µs，正＝往後移），
    /// 呼叫端直接把原點往那個方向移；不動時回 0。
    /// 順便每 30 秒印一行彙總（只在收過回報之後；沒協商到的場次不印、不影響節拍）。
    std::int64_t view_phase_step() {
      std::lock_guard<std::mutex> lock(view_phase_mtx_);
      const auto now_ms = view_phase_now_ms();
      const auto host_x100 = host_refresh_x100();
      view_phase_.set_host_refresh_x100(host_x100);
      const auto adjust = view_phase_.advance_frame(now_ms);
      if (view_phase_ever_ && (view_phase_last_log_ms_ == 0 || now_ms - view_phase_last_log_ms_ >= 30000)) {
        view_phase_last_log_ms_ = now_ms;
        BOOST_LOG(info) << "[VIPLE-VIEW-PHASE] host=" << std::fixed << std::setprecision(2)
                        << host_x100 / 100.0 << "Hz wait p05/p50=" << view_phase_.last_wait_p05_us() / 1000.0 << '/' << view_phase_.last_wait_p50_us() / 1000.0 << "ms"
                        << std::defaultfloat << " step=" << adjust << "us pending=" << view_phase_.pending_us()
                        << "us state=" << view_phase::state_name(view_phase_.state())
                        << " inactive reason=" << view_phase::inactive_name(view_phase_.inactive_reason());
      }
      return adjust;
    }

    /// §VIEW-PHASE 優先權用：正在 track 時 capture_phase_lock 不拉錨點（見 display_base.cpp）。
    bool view_phase_tracking() {
      std::lock_guard<std::mutex> lock(view_phase_mtx_);
      return view_phase_.state() == view_phase::state_e::track;
    }

    virtual ~display_t() = default;

    // Offsets for when streaming a specific monitor. By default, they are 0.
    int offset_x;
    int offset_y;
    // §REVIEW-1215 SV-R006：下面八個成員補預設值 0。建構子只設 offset，portal／X11／NvFBC 後端不設 logical_*，video.cpp 卻每場都讀。
    int env_width = 0;
    int env_height = 0;
    int env_logical_width = 0;
    int env_logical_height = 0;
    int width = 0;
    int height = 0;
    int logical_width = 0;
    int logical_height = 0;

  protected:
    // collect capture timing data (at loglevel debug)
    logging::time_delta_periodic_logger sleep_overshoot_logger = {debug, "Frame capture sleep overshoot"};

    // §VIEW-PHASE：政策狀態機與 30 秒 log 節流。on_report 在編碼執行緒、step 在擷取執行緒，
    // 同一把鎖（無巢狀呼叫：兩個入口都不會互相呼叫）。
    std::mutex view_phase_mtx_;
    view_phase::controller_t view_phase_;
    bool view_phase_ever_ = false;
    std::int64_t view_phase_last_log_ms_ = 0;

    static std::int64_t view_phase_now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
  };

  class mic_t {
  public:
    virtual capture_e sample(std::vector<float> &frame_buffer) = 0;

    /**
     * @brief §AUD-MON：被擷取的播放裝置目前的音量峰值（0–1，系統音量計）。
     *        平台不支援時回 std::nullopt（不做擷取健康檢查）。只能在擷取執行緒呼叫。
     */
    virtual std::optional<float> render_peak() {
      return std::nullopt;
    }

    virtual ~mic_t() = default;
  };

  class audio_control_t {
  public:
    virtual int set_sink(const std::string &sink) = 0;

    virtual std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous, [[maybe_unused]] bool host_audio_enabled) = 0;

    /**
     * @brief Check if the audio sink is available in the system.
     * @param sink Sink to be checked.
     * @returns True if available, false otherwise.
     */
    virtual bool is_sink_available(const std::string &sink) = 0;

    virtual std::optional<sink_t> sink_info() = 0;

    virtual ~audio_control_t() = default;
  };

  void freeInput(void *);

  using input_t = util::safe_ptr<void, freeInput>;

  std::filesystem::path appdata();

  std::string get_mac_address(const std::string_view &address);

  /**
   * @brief §MP-ADV 伺服器介面廣告 — 列舉本機所有可用網路介面。
   * 回傳的清單會透過 /serverinfo XML 廣告給客戶端，供 MP-QUIC
   * 多路徑探測使用。過濾 loopback、虛擬介面（Hyper-V、VMware、Docker）等。
   */
  struct advertised_interface {
    std::string address;  // IPv4 字串，如 "192.168.1.20"
    std::string name;     // 介面名稱，如 "Ethernet", "Tailscale"
    std::string type;     // "ethernet", "wifi", "vpn"
  };
  std::vector<advertised_interface> enum_net_interfaces();

  /**
   * @brief §PERF-1113-R2（A2）：一次列舉同時拿到廣告清單與 `mac_for` 那個本機位址所在網卡的 MAC（/serverinfo 用，
   *        原本一次請求列舉三遍）。MAC 從沒過濾的列舉找（全部網卡、含 IPv6 與虛擬網卡）；不可以改成從回傳的清單找——
   *        那份只有 IPv4、濾掉虛擬網卡，從 IPv6 或 vEthernet 連進來的 client 會拿到全 0，網路喚醒失效。
   * @param mac_for 要查 MAC 的本機位址；空字串＝不查。
   * @param mac_out 查到的 MAC；沒查或查不到是 "00:00:00:00:00:00"。
   */
#ifdef _WIN32
  std::vector<advertised_interface> enum_net_interfaces(const std::string_view &mac_for, std::string &mac_out);
#else
  // getifaddrs 很便宜，不必併成一次
  inline std::vector<advertised_interface> enum_net_interfaces(const std::string_view &mac_for, std::string &mac_out) {
    mac_out = mac_for.empty() ? std::string {"00:00:00:00:00:00"} : get_mac_address(mac_for);
    return enum_net_interfaces();
  }
#endif

  /**
   * @brief §PERF-1113-R2（A2）：廣告清單和上一次印的不同（或第一次）才印 [VIPLE-MPADV]。
   *        VR 多連線中每秒列舉一次、/serverinfo 每次請求也列舉，每次都印佔了 host log 的 15～46%。
   *        HTTP、HTTPS、vr_link_addrs 三條執行緒共用，所以有鎖；「上次印的清單」放在不釋放的堆積物件上——
   *        vr_link_addrs 是 detach 的執行緒，行程結束、靜態物件解構之後還可能在跑。
   */
  inline void log_advertised_interfaces_if_changed(const std::vector<advertised_interface> &ifaces) {
    struct state_t {
      std::mutex mtx;
      bool valid = false;
      std::vector<advertised_interface> last;
    };
    static state_t *const state = new state_t;  // 故意不釋放

    {
      std::lock_guard lk {state->mtx};
      bool same = state->valid && state->last.size() == ifaces.size();
      for (std::size_t i = 0; same && i < ifaces.size(); ++i) {
        same = state->last[i].address == ifaces[i].address && state->last[i].name == ifaces[i].name && state->last[i].type == ifaces[i].type;
      }
      if (same) {
        return;
      }
      state->last = ifaces;
      state->valid = true;
    }

    BOOST_LOG(info) << "[VIPLE-MPADV] Enumerated " << ifaces.size() << " network interface(s) for advertisement (logged only when the list changes)";
    for (const auto &iface : ifaces) {
      BOOST_LOG(info) << "[VIPLE-MPADV]   " << iface.name << " (" << iface.type << "): " << iface.address;
    }
  }

  /**
   * @brief §PERF-1113-R2（A2）：這個位址第一次查不到 MAC 才回 true。「Unable to find MAC address」每個位址只印一次：
   *        Tailscale 之類沒有實體位址的介面，原本每次 HTTPS /serverinfo 都印一行。
   */
  inline bool mac_miss_first_time(const std::string_view &address) {
    struct state_t {
      std::mutex mtx;
      std::set<std::string, std::less<>> seen;
    };
    static state_t *const state = new state_t;  // 故意不釋放（理由同上）

    std::lock_guard lk {state->mtx};
    if (state->seen.find(address) != state->seen.end() || state->seen.size() >= 64) {
      return false;  // 本機位址數量有限，上限只是保險
    }
    state->seen.emplace(address);
    return true;
  }

  std::string from_sockaddr(const sockaddr *const);
  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const);

  std::unique_ptr<audio_control_t> audio_control();

  /**
   * @brief Get the display_t instance for the given hwdevice_type.
   * If display_name is empty, use the first monitor that's compatible you can find
   * If you require to use this parameter in a separate thread, make a copy of it.
   * @param display_name The name of the monitor that SHOULD be displayed
   * @param config Stream configuration
   * @return The display_t instance based on hwdevice_type.
   */
  std::shared_ptr<display_t> display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  // A list of names of displays accepted as display_name with the mem_type_e
  std::vector<std::string> display_names(mem_type_e hwdevice_type);

  /**
   * @brief §REVIEW-1224 P11-1：這個物件活著的期間，同一條執行緒上的 display_names() 與 display() 對同一張卡共用一個裝置。
   * @details 只有 Windows 需要（NVIDIA 沒有別的裝置活著時，每建一次 D3D11 裝置都要重新載入驅動，約 0.2 秒；
   *          規則見 platform/windows/capture_device_pool.h）。可以巢狀，裡面的沿用外層的。範圍結束就放掉，不留常駐裝置。
   *          只能放在堆疊上，建立與解構要在同一條執行緒。
   */
#ifdef _WIN32
  class capture_device_scope_t {
  public:
    capture_device_scope_t();
    ~capture_device_scope_t();
    capture_device_scope_t(const capture_device_scope_t &) = delete;
    capture_device_scope_t &operator=(const capture_device_scope_t &) = delete;

    /// 這個範圍（或它所屬的外層範圍）到目前為止新建了幾個、沿用了幾次
    [[nodiscard]] int created() const;
    [[nodiscard]] int reused() const;

    /**
     * @brief §LAUNCH-WARM：這個範圍現在留著的裝置，範圍結束後還要再握一下時用。沒有就回 nullptr。
     * @details 只是握著，讓驅動不必整個卸掉再載入；不可以拿來擷取。不用了就放掉，不要留常駐裝置。
     */
    [[nodiscard]] std::shared_ptr<void> keep_devices() const;

  private:
    bool owner_ = false;  ///< 最外層的那一個
  };
#else
  class capture_device_scope_t {
  public:
    capture_device_scope_t() {}

    ~capture_device_scope_t() {}

    capture_device_scope_t(const capture_device_scope_t &) = delete;
    capture_device_scope_t &operator=(const capture_device_scope_t &) = delete;

    [[nodiscard]] int created() const {
      return 0;
    }

    [[nodiscard]] int reused() const {
      return 0;
    }

    [[nodiscard]] std::shared_ptr<void> keep_devices() const {
      return nullptr;
    }
  };
#endif

  /**
   * @brief §REVIEW-1224 P11-1：中途重開擷取時收掉舊的 display，但它的裝置先留著，讓驅動不必整個卸掉再載入。
   * @details 回傳值只是握著那個裝置，不可以拿來擷取；新的 display 開好（或等太久）就放掉。還有別人握著 display、
   *          裝置已經遺失、或不是 Windows 時回 nullptr，等於單純的 disp.reset()。
   */
#ifdef _WIN32
  std::shared_ptr<void> release_display_keep_device(std::shared_ptr<display_t> &disp);

  /**
   * @brief §LAUNCH-WARM：在上一次擷取桌面用的那張卡上先建一個裝置，讓驅動先載入。約 0.2 秒，給背景執行緒叫。
   * @return 只是握著，不可以拿來擷取；還沒擷取過、那張卡不在了、建不起來時回 nullptr（擷取自己會照原本的方式開）。
   */
  std::shared_ptr<void> warm_capture_device();
#else
  inline std::shared_ptr<void> release_display_keep_device(std::shared_ptr<display_t> &disp) {
    disp.reset();
    return nullptr;
  }
#endif

  /**
   * @brief Check if GPUs/drivers have changed since the last call to this function.
   * @return `true` if a change has occurred or if it is unknown whether a change occurred.
   */
  bool needs_encoder_reenumeration();

#if defined(__linux__) && !defined(__FreeBSD__)
  /**
   * @brief §FLAT-NVENC-444：真的串流時用的擷取來源，能不能讓原生 NVENC 直接拿到顯示卡上的影像（4:4:4 只有那條路做得到）。
   *        探測用的來源和串流用的可能不同（KDE 的虛擬螢幕只在串流時才建）。只有確定走不了才回 false。
   */
  bool stream_capture_allows_cuda_yuv444();

  /**
   * @brief §FRUC-SRV-OFFER：真的串流時，這種編碼器會不會用 NvFBC 擷取（影像只在 CUDA 裡，別的 API 讀不到）。跟 display() 的挑法同一套條件。
   */
  bool stream_capture_is_nvfbc(mem_type_e hwdevice_type);

  /**
   * @brief §CLIENT-CURSOR（Linux／KMS）：協商當下能不能確定這場會用 KMS 擷取（跟 display() 的優先序同一套，只回「確定」）。
   * @details 協商在編碼器探測之前，選哪種編碼器還不知道，所以自動挑選時只要 NvFBC／Wayland／KWin 虛擬螢幕還可能
   *          排在 KMS 前面就不算確定；明確指定 capture=kms 時設定本身就是決定（小行程死亡才會退回別的來源，
   *          那時取樣快照不會更新、回 unknown，不會誤抑制）。其餘平台沒有這個函式。
   */
  bool stream_capture_is_kms();

  /**
   * @brief §CLIENT-CURSOR（Linux）：協商當下這場有沒有可能拿到游標資料（KMS 確定用、或 KWin 虛擬螢幕會先被選）。
   * @details KWin 虛擬螢幕建不起來退到別的擷取時沒有快照，取樣回 unknown，觀看端保持影像裡的游標，
   *          所以「可能用」就先接受、實際用不到也不會誤抑制。其餘平台沒有這個函式。
   */
  bool stream_capture_can_supply_client_cursor();
#endif

  /**
   * @brief §VR-PROBE-CACHE：上次呼叫之後顯示卡／驅動的列舉有沒有變過（VR 編碼器探測的快取要不要作廢）。
   *        自己留一個 DXGI factory：不可以借用 needs_encoder_reenumeration() 的那一個，問過它就會吃掉桌面探測要看的變動訊號。
   * @return `true`＝變過、第一次呼叫、或無法判斷。Windows 以外一律回 `false`：Linux 的快取鍵本身就含全部顯示卡與核心驅動版本
   *         （下面的 vr_probe_adapter_identity），卡或驅動變了鍵就對不上，不必另外問；macOS 沒有 VR 探測，沒有鍵、不會查。
   */
#ifdef _WIN32
  bool vr_probe_gpu_changed();
#else
  inline bool vr_probe_gpu_changed() {
    return false;
  }
#endif

  /**
   * @brief §LAUNCH-FAST：還沒有 session config 時 VR 編碼器探測用的那張卡（和 display_vr_t::init 同一套快取選卡規則）。
   * @return 選不出來（或不是 Windows）時 false
   *
   * vr_probe_adapter_identity()：§VR-PROBE-STORE：落地快取鍵要用的卡身分（不含 LUID，重開機後仍相同）。
   * adapter＝這張卡：vendor:device:subsys:rev:驅動版本:名稱
   * gpus＝全部硬體卡的指紋（含驅動版本、有沒有接輸出）；找不到這張卡（或不是 Windows、Linux）時 false
   * Linux（display_linux_vr.cpp）不看 LUID：adapter＝編碼器會開在哪個 CUDA 裝置（序號＠PCI 位址），gpus＝probe_identity.h 的字串。
   */
#ifdef _WIN32
  bool vr_probe_pick_luid(uint32_t &low, int32_t &high);
#else
  inline bool vr_probe_pick_luid(uint32_t &, int32_t &) {
    return false;
  }
#endif
#if defined(_WIN32) || defined(__linux__)
  bool vr_probe_adapter_identity(uint32_t low, int32_t high, std::string &adapter, std::string &gpus);
#else
  inline bool vr_probe_adapter_identity(uint32_t, int32_t, std::string &, std::string &) {
    return false;
  }
#endif

  boost::process::v1::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const boost::process::v1::environment &env, FILE *file, std::error_code &ec, boost::process::v1::group *group);

  enum class thread_priority_e : int {
    low,  ///< Low priority
    normal,  ///< Normal priority
    high,  ///< High priority
    critical  ///< Critical priority
  };
  void adjust_thread_priority(thread_priority_e priority);

  /**
   * @brief Name the current thread for use with development tools.
   * @note On Linux this will be truncated after 15 characters.
   */
  void set_thread_name(const std::string &name);

  void enable_mouse_keys();

  /**
   * @brief §BROWSER-CURSOR：看一次游標現在有沒有被程式藏起來（規則在 src/cursor_visibility.h）。
   *
   * 一律從 cursor_watch.h 的專用執行緒呼叫：Windows 會把呼叫的執行緒掛到目前收輸入的桌面。Linux 只有 KMS 與 X11
   * 擷取看得到游標，KWin、portal 與 wlroots 擷取把它直接畫進畫面，回報不知道；macOS 沒有做。
   */
  cursor_visibility::sample_e cursor_visibility_sample();

  /// §CLIENT-CURSOR：一次游標取樣（位置、剪裁範圍、所在螢幕與形狀）。規則在 src/client_cursor.h。
  struct client_cursor_sample_t {
    cursor_visibility::sample_e visibility = cursor_visibility::sample_e::unknown;
    bool ok = false;         ///< GetCursorInfo 成功（位置與剪裁範圍可信）
    int x = 0;               ///< 游標熱點位置（像素，從整個桌面的左上角算起）
    int y = 0;
    bool clip_valid = false;  ///< GetClipCursor 成功
    int clip_left = 0;
    int clip_top = 0;
    int clip_right = 0;   ///< 不含
    int clip_bottom = 0;  ///< 不含
    int screen_width = 0;   ///< 游標所在螢幕的寬（像素），0＝不知道
    int screen_height = 0;
    std::uint64_t pos_lag_ms = 0;  ///< 位置大約落後多久（見 client_cursor::sample_t::pos_lag_ms）
    bool has_shape = false;       ///< shape 是目前這一支游標的形狀（已轉成 BGRA）
    bool shape_fresh = false;     ///< shape 是這一格才變的（hCursor 改變、或 500 ms 重取後內容改變時為真）
    bool shape_unknown = false;   ///< 換了 hCursor 卻還沒取到點陣：這時候 visibility 是 unknown、shape 留空（取到就恢復）
    client_cursor::shape_t shape;
  };

  /**
   * @brief §CLIENT-CURSOR：看一次游標的位置、剪裁範圍與形狀。
   * @details 只由 client_cursor_watch.h 的專用執行緒呼叫（Windows 要掛到收輸入的桌面）；每一呼叫都取位置與剪裁，
   *          點陣只在 hCursor 改變或每 500 ms 才重新取（500 ms 重取時內容跟目前不同——同一個值被系統重用的情形、
   *          或動畫游標換格——也回 shape_fresh 當新形狀送）。換了 hCursor 卻取不到點陣時回 unknown 且不帶上一支的形狀。
   *          Linux 只有 KMS 擷取有實作（platform/linux/misc.cpp，熱點由 src/linux_cursor.h 量測）：KWin、portal、
   *          wlroots、X11 擷取不發布快照，一律整份 unknown；macOS 還沒有實作（協商也不成立，整場照舊）。
   */
  client_cursor_sample_t client_cursor_sample();

  /**
   * @brief §CLIENT-CURSOR（Linux／KMS 熱點量測）：取樣執行緒要送絕對座標、查「有沒有按鍵按著」與「最近一次滑鼠輸入」時用的窄介面。
   * @details 實作在 src/input.cpp，登記（寫入弱參照）發生在 input::set_client_cursor_absolute_observer 被呼叫時。
   *          send 只把工作排進輸入執行緒（task_pool，與一般輸入同一個佇列順序），在那邊直接呼叫 platf::abs_mouse，
   *          不可從取樣執行緒碰 input_t 的成員，也不可走 client_cursor_abs_observer（量測座標不進「被拉回去」判斷）；
   *          同時不更新「最近滑鼠輸入」的記錄（量測自己不算外部輸入）。送不出去（沒有登記、touch_port 未到位）回 false。
   *          any_button_down 沒有登記時回 true（保守：不量測）；last_mouse 沒有任何輸入記錄回 false。
   *          Windows 的取樣從不呼叫這三個函式，行為不變。
   */
  bool linux_cursor_probe_send_abs(int x, int y);
  bool linux_cursor_probe_any_button_down();
  bool linux_cursor_probe_last_mouse_ms(std::uint64_t &out_ms);

  // Allow OS-specific actions to be taken to prepare for streaming
  void streaming_will_start();
  void streaming_will_stop();

  /**
   * @brief §PERF-1113-R2（A4）：等 streaming_will_start() 丟到背景的工作做完（Windows 重套 NVIDIA 設定檔，約 0.4 秒；
   *        原本同步做，擋在 RTSP ANNOUNCE 的回應前面）。streaming_will_stop() 自己會先等；行程結束前要還原
   *        NVIDIA 全域設定的地方（main.cpp）也要先呼叫，nvprefs_instance 不是執行緒安全的。其他平台沒有背景工作。
   */
#ifdef _WIN32
  void streaming_start_tasks_wait();
#else
  inline void streaming_start_tasks_wait() {
  }
#endif

  void restart();
#if defined(__linux__) || defined(__FreeBSD__)
  /**
   * @brief 下一次 restart() 要執行的檔案。更新之後，正在執行的那個檔案（路徑帶舊版號）已經不是新版。
   * @param path 絕對路徑；執行不了會退回正在執行的檔案。空字串或沒設定過＝照舊。
   */
  void set_restart_executable(const std::string &path);
#endif

  /**
   * @brief Set an environment variable.
   * @param name The name of the environment variable.
   * @param value The value to set the environment variable to.
   * @return 0 on success, non-zero on failure.
   */
  int set_env(const std::string &name, const std::string &value);

  /**
   * @brief Unset an environment variable.
   * @param name The name of the environment variable.
   * @return 0 on success, non-zero on failure.
   */
  int unset_env(const std::string &name);

  struct buffer_descriptor_t {
    const char *buffer;
    size_t size;

    // Constructors required for emplace_back() prior to C++20
    buffer_descriptor_t(const char *buffer, size_t size):
        buffer(buffer),
        size(size) {
    }

    buffer_descriptor_t():
        buffer(nullptr),
        size(0) {
    }
  };

  struct batched_send_info_t {
    // Optional headers to be prepended to each packet
    const char *headers;
    size_t header_size;

    // One or more data buffers to use for the payloads
    //
    // NB: Data buffers must be aligned to payload size!
    std::vector<buffer_descriptor_t> &payload_buffers;
    size_t payload_size;

    // The offset (in header+payload message blocks) in the header and payload
    // buffers to begin sending messages from
    size_t block_offset;

    // The number of header+payload message blocks to send
    size_t block_count;

    std::uintptr_t native_socket;
    boost::asio::ip::address &target_address;
    uint16_t target_port;
    boost::asio::ip::address &source_address;

    /**
     * @brief Returns a payload buffer descriptor for the given payload offset.
     * @param offset The offset in the total payload data (bytes).
     * @return Buffer descriptor describing the region at the given offset.
     */
    buffer_descriptor_t buffer_for_payload_offset(ptrdiff_t offset) {
      for (const auto &desc : payload_buffers) {
        if (offset < desc.size) {
          return {
            desc.buffer + offset,
            desc.size - offset,
          };
        } else {
          offset -= desc.size;
        }
      }
      return {};
    }
  };

  bool send_batch(batched_send_info_t &send_info);

  /// §VIDEO-SEND-DEADLINE（2026-12-06）：send_batch_until／send_until 的結果
  enum class send_wait_e {
    sent,  ///< 全部交給系統
    timed_out,  ///< 送出緩衝一直滿到期限（可能已送出一部分），其餘沒送
    failed,  ///< 其他錯誤（Windows 的 USO 不支援、Linux 的 GSO／sendmmsg 失敗也在這裡；呼叫端照舊改逐包送）
  };

  /**
   * @brief §VIDEO-SEND-DEADLINE：同 send_batch，但送出緩衝滿時最多等到 deadline（steady_clock）。
   *        deadline = send_deadline::k_forever 時和 send_batch 相同（一直等）。
   *        Windows 的 WSASendMsg 沒有逐次不等的旗標：呼叫端要先把 socket 設成非阻塞（期限 forever 時改由這裡 poll 等）。
   *        macOS 沒有批次送出，一律回 failed（呼叫端改逐包 send_until）。
   */
  send_wait_e send_batch_until(batched_send_info_t &send_info, std::chrono::steady_clock::time_point deadline);

#ifdef _WIN32
  /**
   * @brief §PERF-1113（審查 05 第 1 項）：把一塊連續、每包等長的緩衝用一次 WSASendMsg＋UDP_SEND_MSG_SIZE 送出（非阻塞 socket）。
   *        和 send_batch 的差別：不帶來源位址（socket 已綁在指定的本機位址）、分得出 would_block 與其他錯誤。
   *        只有 Windows 有（VR 多連線的送出執行緒用）；其他平台沒有這個函式，呼叫端要包在 `#ifdef _WIN32` 裡。
   * @param err 失敗時的 WSA 錯誤碼（可為 nullptr）
   * @return 1＝整批交給系統、0＝would_block（一個都沒送）、-1＝其他錯誤（一個都沒送）
   */
  int send_uso_nonblocking(std::uintptr_t native_socket, const boost::asio::ip::address &target_address, uint16_t target_port, const char *data, size_t packet_size, size_t packet_count, int *err);
#endif

  struct send_info_t {
    const char *header;
    size_t header_size;
    const char *payload;
    size_t payload_size;

    std::uintptr_t native_socket;
    boost::asio::ip::address &target_address;
    uint16_t target_port;
    boost::asio::ip::address &source_address;
  };

  bool send(send_info_t &send_info);

  /**
   * @brief §AUDIO-NOWAIT（2026-12-06）：同 send()，但送出緩衝滿時不等、直接回 false（照 send() 的規則記限頻的失敗 log）。
   *        即時資料（音訊）用：送不出去就丟，不要讓送出執行緒卡住。
   *        Windows 的 WSASendMsg 沒有逐次不等的旗標，呼叫端要先把 socket 設成非阻塞（設了之後兩者行為相同）。
   */
  bool send_nowait(send_info_t &send_info);

  /**
   * @brief §VIDEO-SEND-DEADLINE：同 send()，但送出緩衝滿時最多等到 deadline（steady_clock）；逾時回 timed_out，不記失敗 log。
   *        deadline = send_deadline::k_forever 時和 send() 相同。Windows 的 socket 要先設成非阻塞（同 send_batch_until）。
   */
  send_wait_e send_until(send_info_t &send_info, std::chrono::steady_clock::time_point deadline);

  /**
   * @brief §PERF-1113-R2（A13）：platf::send 失敗 warning 的彙總，每條送出執行緒各一份（thread_local）。
   *        路徑斷掉時每一包都失敗、每包一行，實測每秒約 1.6 萬行。規則：某個錯誤碼第一次出現照原格式印，
   *        之後同一個碼每秒最多一行（帶這段期間又失敗幾次），最後一次失敗過了一秒之後第一次送成功時印一行恢復。
   *        各執行緒不共用：影像與音訊的錯誤碼不同，混在一起就看不出是哪一條在失敗。
   *        這個類別只算、不印（Windows 與 Linux 的訊息前綴不同）。
   */
  class send_fail_log_t {
  public:
    enum class action_e {
      none,  ///< 不印
      first,  ///< 這個錯誤碼第一次出現（或隔了很久又出現）：照原格式印
      repeated,  ///< 同一個錯誤碼的彙總行；repeated_out＝上一行之後又失敗的次數
    };

    /// 送出失敗時呼叫。錯誤碼要在失敗後立刻取出再傳進來（這裡會取時間）。
    action_e on_fail(int err, std::uint32_t &repeated_out) {
      const auto now = std::chrono::steady_clock::now();
      if (active_ && now - last_fail_ >= std::chrono::seconds(5)) {
        // 上一輪失敗之後這條執行緒沒有再送成功過（session 拆掉了），沒機會印恢復：當成新的一輪
        slots_ = {};
      }
      active_ = true;
      last_fail_ = now;

      slot_t *slot = nullptr;
      for (auto &s : slots_) {
        if (s.used && s.err == err) {
          slot = &s;
          break;
        }
      }
      if (!slot) {
        // 新的錯誤碼：用空的那一格，沒有空的就換掉最久沒印的
        slot = &slots_[0];
        for (auto &s : slots_) {
          if (!s.used) {
            slot = &s;
            break;
          }
          if (s.last_log < slot->last_log) {
            slot = &s;
          }
        }
        slot->used = true;
        slot->err = err;
        slot->repeated = 0;
        slot->last_log = now;
        return action_e::first;
      }

      ++slot->repeated;
      if (now - slot->last_log < std::chrono::seconds(1)) {
        return action_e::none;
      }
      repeated_out = slot->repeated;
      slot->repeated = 0;
      slot->last_log = now;
      return action_e::repeated;
    }

    /// 送出成功時呼叫（每一包都會經過）：沒有進行中的失敗時只有一次比較。回 true＝該印恢復行，
    /// unlogged_out＝還沒印出來的失敗次數。
    bool on_ok(std::uint32_t &unlogged_out) {
      if (!active_) {
        return false;
      }
      if (std::chrono::steady_clock::now() - last_fail_ < std::chrono::seconds(1)) {
        // 同一條執行緒上別的目的地還在失敗（多個 session 共用送出執行緒）：不要每包交替印失敗與恢復
        return false;
      }
      unlogged_out = 0;
      for (const auto &s : slots_) {
        if (s.used) {
          unlogged_out += s.repeated;
        }
      }
      slots_ = {};
      active_ = false;
      return true;
    }

  private:
    struct slot_t {
      bool used = false;
      int err = 0;
      std::uint32_t repeated = 0;
      std::chrono::steady_clock::time_point last_log {};
    };

    std::array<slot_t, 4> slots_ {};  // 同時在彙總的錯誤碼（同一條執行緒很少超過一兩種）
    std::chrono::steady_clock::time_point last_fail_ {};
    bool active_ = false;
  };

  enum class qos_data_type_e : int {
    audio,  ///< Audio
    video  ///< Video
  };

  /**
   * @brief Enable QoS on the given socket for traffic to the specified destination.
   * @param native_socket The native socket handle.
   * @param address The destination address for traffic sent on this socket.
   * @param port The destination port for traffic sent on this socket.
   * @param data_type The type of traffic sent on this socket.
   * @param dscp_tagging Specifies whether to enable DSCP tagging on outgoing traffic.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging);

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url);

  /**
   * @brief Attempt to gracefully terminate a process group.
   * @param native_handle The native handle of the process group.
   * @return `true` if termination was successfully requested.
   */
  bool request_process_group_exit(std::uintptr_t native_handle);

  /**
   * @brief Check if a process group still has running children.
   * @param native_handle The native handle of the process group.
   * @return `true` if processes are still running.
   */
  bool process_group_running(std::uintptr_t native_handle);

  input_t input();
  /**
   * @brief Get the current mouse position on screen
   * @param input The input_t instance to use.
   * @return Screen coordinates of the mouse.
   * @examples
   * auto [x, y] = get_mouse_loc(input);
   * @examples_end
   */
  util::point_t get_mouse_loc(input_t &input);
  void move_mouse(input_t &input, int deltaX, int deltaY);
  void abs_mouse(input_t &input, const touch_port_t &touch_port, float x, float y);
  void button_mouse(input_t &input, int button, bool release);

  /**
   * @brief 放開這個行程注入、目前還按著的滑鼠、鍵盤與手把。
   * @details 串流結束、client 斷線、關閉或重建虛擬裝置之前先呼叫。
   * 只放開我們注入過的；Windows 的 SendInput 是系統層，多送的放開會鬆開使用者實體按著的鍵。
   */
  void release_all_buttons(input_t &input);

  void scroll(input_t &input, int distance);
  void hscroll(input_t &input, int distance);
  void keyboard_update(input_t &input, uint16_t modcode, bool release, uint8_t flags);
  void gamepad_update(input_t &input, int nr, const gamepad_state_t &gamepad_state);
  void unicode(input_t &input, char *utf8, int size);

  typedef deinit_t client_input_t;

  /**
   * @brief 放開這個 client 的觸控與筆。裝置還在，呼叫端稍後才拆除。
   */
  void release_client_buttons(client_input_t *input);

  /**
   * @brief Allocate a context to store per-client input data.
   * @param input The global input context.
   * @return A unique pointer to a per-client input data context.
   */
  std::unique_ptr<client_input_t> allocate_client_input_context(input_t &input);

  /**
   * @brief Send a touch event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param touch The touch event.
   */
  void touch_update(client_input_t *input, const touch_port_t &touch_port, const touch_input_t &touch);

  /**
   * @brief Send a pen event to the OS.
   * @param input The client-specific input context.
   * @param touch_port The current viewport for translating to screen coordinates.
   * @param pen The pen event.
   */
  void pen_update(client_input_t *input, const touch_port_t &touch_port, const pen_input_t &pen);

  /**
   * @brief Send a gamepad touch event to the OS.
   * @param input The global input context.
   * @param touch The touch event.
   */
  void gamepad_touch(input_t &input, const gamepad_touch_t &touch);

  /**
   * @brief Send a gamepad motion event to the OS.
   * @param input The global input context.
   * @param motion The motion event.
   */
  void gamepad_motion(input_t &input, const gamepad_motion_t &motion);

  /**
   * @brief Send a gamepad battery event to the OS.
   * @param input The global input context.
   * @param battery The battery event.
   */
  void gamepad_battery(input_t &input, const gamepad_battery_t &battery);

  /**
   * @brief Create a new virtual gamepad.
   * @param input The global input context.
   * @param id The gamepad ID.
   * @param metadata Controller metadata from client (empty if none provided).
   * @param feedback_queue The queue for posting messages back to the client.
   * @return 0 on success.
   */
  int alloc_gamepad(input_t &input, const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue);
  void free_gamepad(input_t &input, int nr);

  /**
   * @brief Get the supported platform capabilities to advertise to the client.
   * @return Capability flags.
   */
  platform_caps::caps_t get_capabilities();

  // mDNS service-instance name. SERVICE_TYPE stays as the standard
  // GameStream type so the host discovery is wire-compatible — VipleStream
  // is still a Moonlight-protocol implementation, just rebranded.
  constexpr auto SERVICE_NAME = "VipleStream";
  constexpr auto SERVICE_TYPE = "_nvstream._tcp";

  namespace publish {
    [[nodiscard]] std::unique_ptr<deinit_t> start();
  }

  [[nodiscard]] std::unique_ptr<deinit_t> init();

  /**
   * @brief Returns the current computer name in UTF-8.
   * @return Computer name or a placeholder upon failure.
   */
  std::string get_host_name();

  /**
   * @brief Gets the supported gamepads for this platform backend.
   * @details This may be called prior to `platf::input()`!
   * @param input Pointer to the platform's `input_t` or `nullptr`.
   * @return Vector of gamepad options and status.
   */
  std::vector<supported_gamepad_t> &supported_gamepads(input_t *input);

  struct high_precision_timer: private boost::noncopyable {
    virtual ~high_precision_timer() = default;

    /**
     * @brief Sleep for the duration
     * @param duration Sleep duration
     */
    virtual void sleep_for(const std::chrono::nanoseconds &duration) = 0;

    /**
     * @brief Check if platform-specific timer backend has been initialized successfully
     * @return `true` on success, `false` on error
     */
    virtual operator bool() = 0;
  };

  /**
   * @brief Create platform-specific timer capable of high-precision sleep
   * @return A unique pointer to timer
   */
  std::unique_ptr<high_precision_timer> create_high_precision_timer();

  /**
   * @brief §ENC-PACE（2026-11-27）：短暫睡眠（輪詢的重試間隔用）。
   * @details MinGW 的 std::this_thread::sleep_for 不論多短都至少睡一個 15.6 ms 的系統刻度（host 實測
   *          sleep_for(1ms) 是 15.5 ms，系統計時器調到 0.5 ms 也一樣）；Windows 改用原生 Sleep（串流期間 1.1 ms）。
   *          其他平台就是 sleep_for。
   */
  void short_sleep(std::chrono::milliseconds duration);

  /**
   * @brief VipleStream 2.0 §VR（M1b S1-01／S1-12）：VR 路徑共用的單調時鐘，目前的 tick 值。
   * @details 平台中立的宣告，讓 stream.cpp 的 tracking handler、vr_selftest 等共用程式碼在
   *          Linux／macOS 也能編譯（vr_session／vr_clock 是純模組，不直接呼叫它，tick 由
   *          呼叫端取好傳入）。實作依平台分開：
   *            - Windows：QueryPerformanceCounter 的原始值（QPC tick），與 driver 寫進 shm 的
   *              present_qpc／submit_qpc 等欄位同一個時基，可以直接相減。
   *            - Linux／macOS：CLOCK_MONOTONIC，單位 ns。
   *          tick 換成時間一律用整數公式，不要假設頻率等於 10 MHz。
   * @return 目前的 tick 值。
   */
  int64_t vr_clock_ticks();

  /**
   * @brief VipleStream 2.0 §VR：vr_clock_ticks() 每秒的 tick 數。
   * @return Windows 為 QueryPerformanceFrequency（快取值）；Linux／macOS 固定 1'000'000'000。
   */
  int64_t vr_clock_frequency();

  /**
   * @brief §VR-HOTSPOT-AUTO（2026-10-30）：自動把主機無線介面連上頭盔熱點。
   * @details Windows 上透過 Native Wi-Fi API (wlanapi) 挑選看得到該 SSID 且未被佔用的介面，
   *          設定 all-user profile 並連線；Linux（§HOTSPOT-LINUX，2026-12-07）透過 NetworkManager 的 D-Bus 建暫時連線
   *          （platform/linux/vr_linux_hotspot.cpp）；macOS、FreeBSD 記 log 並忽略。
   *          金鑰絕不輸出於任何 log。
   *          req_gen 是排程當下 vr_hotspot_expect() 分配的世代（審查 11-21）。函式內不再重讀全域 req_gen
   *          當自己的世代；macOS、FreeBSD 忽略這個參數。
   */
  void vr_hotspot_connect(uint8_t version, uint8_t auth_type, uint8_t band, uint8_t channel, std::string ssid, std::string key, std::uint32_t req_gen);

  /**
   * @brief §VR-HOTSPOT-WATCHDOG（2026-10-31）：VR session 每 10 s 呼叫一次，表示「串流還在」。
   * @details 看門狗只在最近 25 s 內有人呼叫時才監看熱點網卡；串流結束（或頭盔關機）就自然停手。
   *          macOS、FreeBSD 為空函式。
   */
  void vr_hotspot_keepalive();

  /**
   * @brief §HOTSPOT-ADAPT（2026-11-20）：給 wire 回報（S2C HOTSPOT_STATUS）用的狀態快照。
   * @details 以下函式在 Windows 與 Linux 有實作（macOS、FreeBSD 沒有連熱點的功能，stream.cpp 在那些平台自己回
   *          UNSUPPORTED、不呼叫它們）。都可以從任何執行緒呼叫；不含 SSID、BSSID、介面名稱。
   */
  struct vr_hotspot_status_t {
    std::uint32_t seq = 0;  ///< 每有一輪新的結果、或狀態／旗標改變就加一；0＝還沒有任何狀態
    std::uint8_t state = 0;  ///< VIPLE_VR_HS_*；0＝沒有
    std::uint8_t flags = 0;  ///< VIPLE_VR_HS_F_*
    std::uint8_t attempts = 0;  ///< 這一輪我們自己發起的連線次數（飽和）；沒走到看門狗的結果（READY、NO_ADAPTER 等）是 0
    std::uint8_t restarts = 0;  ///< 這一輪重啟網卡的次數；同上
    std::uint16_t elapsed_ds = 0;  ///< 這一輪開始到現在（0.1 秒，飽和）
    std::uint32_t reason = 0;  ///< 這一輪最後一次失敗的 WLAN_REASON_CODE（設定檔被拒時沒有原因碼就放錯誤碼）；0＝沒有
  };
  vr_hotspot_status_t vr_hotspot_status();

  /**
   * @brief 場次收到新的 HOTSPOT_INFO／QUERY、還沒交給背景執行緒之前呼叫：上一輪留下來的狀態從此不再更新，
   *        直到這一輪有結果為止。同時讓排著或處理中的舊請求過期（不再啟動看門狗、不再寫結果）。
   *        seq：呼叫當下的快照序號，之後 seq 和它不同＝這一輪的結果（原先的回傳值）。
   *        gen：這一則的 req_gen，在排程當下分配（審查 11-21）。傳進 vr_hotspot_query／vr_hotspot_connect，
   *        函式內不再重讀全域 req_gen 當自己的世代。
   */
  struct vr_hotspot_expect_t {
    std::uint32_t seq = 0;
    std::uint32_t gen = 0;
  };
  vr_hotspot_expect_t vr_hotspot_expect();

  /**
   * @brief 頭盔說熱點關了（C2S HOTSPOT_STATE CLOSED）：立刻停止重連與重啟網卡，看門狗收工；設定檔留著。
   *        正在處理中或還排著的 vr_hotspot_connect 也不會再啟動看門狗、不再寫結果（比對與啟動在同一把鎖底下）。
   *        之後收到新的 HOTSPOT_INFO 照常重新開始。
   *        同時把 req_gen 往前推一號（審查 11-21）：查詢的發布只比 req_gen、不看 closed_gen，
   *        不推的話，已經在列舉介面的查詢仍會用同一世代覆寫快照。
   */
  void vr_hotspot_stop();

  /**
   * @brief 場次結束、client 沒送 CLOSED 時呼叫（審查 11-21；11-22 補上「已 arm 但還沒連上」）。
   *        gen 是這一場最後一則 HOTSPOT_INFO 的世代。arm 之後它仍留在 session 上，直到這裡或 CLOSED 清成 0。
   *        判斷與修改在同一把鎖內，不在持鎖時呼叫 WLAN。只有 Windows 有實作。
   *        - req_gen 已經往前，或這一則已經 closed（更新的 INFO／QUERY／CLOSED）：不動。
   *        - 這一則已經 arm（armed_gen == gen）、從這次 arm 到現在一次都沒連上：比照 vr_hotspot_stop
   *          標 closed、把 req_gen 往前、清掉 armed 與 alive_until、設 pub_hold。設定檔留著。
   *          看門狗下一輪醒來就收工，不再重連、不再重啟網卡。
   *        - 這次 arm 之後連上過：只把這一則標成 closed，不停止看門狗。跨場延續（頭盔 VR 介面連開兩場沿用）維持這樣。
   *        - 還沒 arm：只標 closed，進行中的 connect 在 arm 前自己退出。上一輪留下的看門狗不在這裡停。
   */
  void vr_hotspot_cancel_pending(std::uint32_t gen);

  /**
   * @brief 頭盔只問「現在能不能連」（C2S HOTSPOT_STATE QUERY，熱點沒開）：只看有沒有閒著的無線介面，
   *        不建設定檔、不啟動看門狗；結果（READY 或 NO_ADAPTER）放進狀態快照。會開 WLAN handle，不要在控制執行緒呼叫。
   *        上一輪還在跑的看門狗會一併收掉（熱點沒開，它沒有東西可連，也不可以再改這次的結果）；
   *        還排著或處理中的舊 vr_hotspot_connect 從此過期。vr_hotspot_connect 沒走到啟動看門狗就失敗時也會收掉上一輪
   *        （挑不到介面報 NO_ADAPTER、設定檔被拒報 FAILED）。
   *        gen 是排程當下 vr_hotspot_expect() 分配的世代（審查 11-21），不再進函式重讀全域 req_gen。
   */
  void vr_hotspot_query(std::uint32_t gen);

}  // namespace platf
