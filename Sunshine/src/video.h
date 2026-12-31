/**
 * @file src/video.h
 * @brief Declarations for video.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>

// local includes
#include "input.h"
#include "platform/common.h"
#include "thread_safe.h"
#include "video_colorspace.h"
#include "vr/vr_frame_meta.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

struct AVPacket;

namespace video {

  /* Encoding configuration requested by remote client */
  struct config_t {
    int width;  // Video width in pixels
    int height;  // Video height in pixels
    int framerate;  // Requested framerate, used in individual frame bitrate budget calculation
    int framerateX100;  // Optional field for streaming at NTSC or similar rates e.g. 59.94 = 5994
    int bitrate;  // Video bitrate in kilobits (1000 bits) for requested framerate
    int slicesPerFrame;  // Number of slices per frame
    int numRefFrames;  // Max number of reference frames

    /* Requested color range and SDR encoding colorspace, HDR encoding colorspace is always BT.2020+ST2084
       Color range (encoderCscMode & 0x1) : 0 - limited, 1 - full
       SDR encoding colorspace (encoderCscMode >> 1) : 0 - BT.601, 1 - BT.709, 2 - BT.2020 */
    int encoderCscMode;

    int videoFormat;  // 0 - H.264, 1 - HEVC, 2 - AV1

    /* Encoding color depth (bit depth): 0 - 8-bit, 1 - 10-bit
       HDR encoding activates when color depth is higher than 8-bit and the display which is being captured is operating in HDR mode */
    int dynamicRange;

    int chromaSamplingType;  // 0 - 4:2:0, 1 - 4:4:4

    int enableIntraRefresh;  // 0 - disabled, 1 - enabled

    // VipleStream 2.0 §VR（不變式 4）：新欄位只加在尾端、一律用 default member initializer，
    // 既有的 aggregate 初始化點（video.cpp 的探測設定）不必改，自動帶 0 = 一般 session。
    int vrProfile = 0;  // 1 = VR session（M1a stub）：強制 intra refresh、VR IDR cooldown、ABR 降碼不 IDR
    int vrIntraRefreshFrames = 0;  // LOSS 觸發的 intra-refresh wave 長度（幀）
    int vrIntraRefreshPeriodFrames = 0;  // 週期性 intra refresh 安全網的間隔（幀），0 = 關閉
    /// §VR-FOVEA-QP：分塊（§VR-FOVEA-TILES）時，畫面最上面 vrPeriphRows 列像素是兩眼的全視野那一塊，
    /// 編碼時 QP 加 vrPeriphQpDelta（0＝不分）。只有 NVENC 會用（nvenc_base 與 CUDA 那份，nvenc/nvenc_periph_qp.h）
    int vrPeriphQpDelta = 0;
    int vrPeriphRows = 0;
    int captureSource = 0;  // M1b S1-08：0 = 桌面（DDA／WGC），1 = VR（display_vr_t，driver 交來的 SBS ring），2 = palvr（display_palvr_t）
    int packetSize = 1392;  // RTP packet size for PyroWave slot-aligned packetization
    /// §VR-NETBENCH（2026-11-08）：captureSource=1 時改由 display_vr_clip_t 播放預錄片段（VR 網路測試），不經過 SteamVR
    bool vrClip = false;
    /// §VR-DUAL-EYE（2026-12-05）：左右眼各編一段位元流，接在同一幀裡送（協商結果 negotiated_t::dual_eye）
    bool vrDualEye = false;
    /// §VR-ENC-OFFLOAD：協商結果 negotiated_t::encode_offload（兩張卡、弱卡編右眼）
    bool vrEncodeOffload = false;
    /// §VR-WIN-RUNTIME（異色瞳 Windows M1）：captureSource=1 時改用 runtime 擷取＋CUDA 編碼的 display（跟 Linux 同一份
    /// display_linux_vr.cpp），不建 display_vr_t（協商結果 negotiated_t::win_runtime）。Linux 不讀這個欄位
    bool vrWinRuntime = false;
    /// §FLAT-FRUC-SRV（2026-12-01）：client 要求、server 接受了 server 協力補幀（/launch 的 flatFrucSrv=1）
    int flatFrucSrv = 0;
    /// §FRUC-3X-HOSTFPS：client 開場要三倍（虛擬螢幕的更新率用，見 kwin_vdisplay::logic::display_hz）
    bool flatFrucTriple = false;
    /// §LINUX-VDISP（2026-12-07）：true＝client 串流場次的擷取（RTSP 建立的設定），false＝編碼器探測。
    /// Linux 的虛擬螢幕只為串流場次建立，探測不建（免得每次 /launch 探測都把實體螢幕關一下）。
    bool streamCapture = false;
    /// 注視點分塊由 CUDA 編碼器自己裁切（vr/vr_dual_tiles.h；只有 display_linux_vr.cpp 讀）。vrTileW＞0 時：
    /// §VR-DUAL-TILES（2026-12-07）一卡一眼，每眼那段位元流是 vrTileW×(2·vrTileH)；§VR-SINGLE-TILES（2026-12-17）單卡，
    /// 編碼影像是 (2·vrTileW)×(2·vrTileH)。上排全視野、下排注視點（每眼算圖影像 vrTileRenderW×vrTileRenderH 裡的原生裁切）。
    /// vrTileGaze：注視點那塊跟著視線移（協商到 gazeFovea）；vrFovTan：兩眼的視角 tan（OpenXR 慣例 left 負、right 正、up 正、down 負）
    int vrTileW = 0;
    int vrTileH = 0;
    int vrTileRenderW = 0;
    int vrTileRenderH = 0;
    bool vrTileGaze = false;
    float vrFovTan[2][4] = {};
    /// §RELAY-WS-RATE：＞0＝這一場從這個碼率起跑，bitrate 是之後可能爬到的上限（stream.cpp 另外發 bitrate_change）。
    /// NVENC 照 bitrate 建立：level／tier 釘在建立時的碼率，照起跑值建的話之後升不上去。QuickSync 的 H.264／HEVC 也是（輸出緩衝
    /// 照建立時的碼率定），第一張之前就地降到起跑值。其他編碼器照起跑值建立：它們不一定能就地改碼率，照上限建等於開場就用全速
    /// 塞爆那條 WebSocket。選法在 qsv_rebuild_policy.h 的 open_kbps()。
    /// VR 開了自動碼率時也用這個（起跑值是 client 的設定）：只影響改碼率要重建的編碼器，見 vr_open_kbps()
    int startKbps = 0;
    /// §ENC-STILL：＞0＝畫面 1 秒沒有動之後，重複幀每秒只送這麼多張（still_pace.h）。0＝照原本的張數
    int stillFps = 0;
    /// §FRUC-SRV-FULL-RATE：協商了協力補幀的場次開場時的幀率（RTSP 設一次，中途改幀率不動它）。client 停補後要全幀，
    /// 估計器拿它跟目前的幀率比、決定要不要停算；NVENC 拿它算 level 的餘裕。0＝沒有協商或不知道
    int flatFrucOpenFps = 0;
    /// §CLIENT-CURSOR：這場協商了「游標由觀看端顯示」（RTSP 在 /launch 後從 launch_session 帶進來，探測用設定恆 false）。
    /// Linux KWin 虛擬螢幕擷取據此多開一條 metadata 串流（B）；Windows／KMS 不讀這個欄位，行為照舊。
    bool clientCursor = false;
  };

  /**
   * @brief VR 形狀的探測參數（M1b S1-09、§C.6）：探測用 display_vr_t 與 VR encode profile 的實際尺寸。
   */
  struct vr_probe_shape_t {
    int packed_w = 0;  ///< SBS 打包寬（2 × 每眼寬）
    int packed_h = 0;
    int hz = 90;
    unsigned codec_mask = 0x2;  ///< bit0 = H.264、bit1 = HEVC（與 VipleVr.h 的 vrCodecs 同義）
    int ir_frames = 8;  ///< vrIntraRefreshFrames
  };

  // VipleStream 2.0 §VR：vr_frame_meta_t 已搬到 vr/vr_frame_meta.h（M1b S1-03），
  // 因為 platform/common.h 的 img_t 也要用它，留在這裡會形成 include 循環。

  platf::mem_type_e map_base_dev_type(AVHWDeviceType type);
  platf::pix_fmt_e map_pix_fmt(AVPixelFormat fmt);

  void free_ctx(AVCodecContext *ctx);
  void free_frame(AVFrame *frame);
  void free_buffer(AVBufferRef *ref);

  using avcodec_ctx_t = util::safe_ptr<AVCodecContext, free_ctx>;
  using avcodec_frame_t = util::safe_ptr<AVFrame, free_frame>;
  using avcodec_buffer_t = util::safe_ptr<AVBufferRef, free_buffer>;
  using sws_t = util::safe_ptr<SwsContext, sws_freeContext>;
  using img_event_t = std::shared_ptr<safe::event_t<std::shared_ptr<platf::img_t>>>;

  struct encoder_platform_formats_t {
    virtual ~encoder_platform_formats_t() = default;
    platf::mem_type_e dev_type;
    platf::pix_fmt_e pix_fmt_8bit;
    platf::pix_fmt_e pix_fmt_10bit;
    platf::pix_fmt_e pix_fmt_yuv444_8bit;
    platf::pix_fmt_e pix_fmt_yuv444_10bit;
  };

  struct encoder_platform_formats_avcodec: encoder_platform_formats_t {
    using init_buffer_function_t = std::function<util::Either<avcodec_buffer_t, int>(platf::avcodec_encode_device_t *)>;

    encoder_platform_formats_avcodec(
      const AVHWDeviceType &avcodec_base_dev_type,
      const AVHWDeviceType &avcodec_derived_dev_type,
      const AVPixelFormat &avcodec_dev_pix_fmt,
      const AVPixelFormat &avcodec_pix_fmt_8bit,
      const AVPixelFormat &avcodec_pix_fmt_10bit,
      const AVPixelFormat &avcodec_pix_fmt_yuv444_8bit,
      const AVPixelFormat &avcodec_pix_fmt_yuv444_10bit,
      const init_buffer_function_t &init_avcodec_hardware_input_buffer_function
    ):
        avcodec_base_dev_type {avcodec_base_dev_type},
        avcodec_derived_dev_type {avcodec_derived_dev_type},
        avcodec_dev_pix_fmt {avcodec_dev_pix_fmt},
        avcodec_pix_fmt_8bit {avcodec_pix_fmt_8bit},
        avcodec_pix_fmt_10bit {avcodec_pix_fmt_10bit},
        avcodec_pix_fmt_yuv444_8bit {avcodec_pix_fmt_yuv444_8bit},
        avcodec_pix_fmt_yuv444_10bit {avcodec_pix_fmt_yuv444_10bit},
        init_avcodec_hardware_input_buffer {init_avcodec_hardware_input_buffer_function} {
      dev_type = map_base_dev_type(avcodec_base_dev_type);
      pix_fmt_8bit = map_pix_fmt(avcodec_pix_fmt_8bit);
      pix_fmt_10bit = map_pix_fmt(avcodec_pix_fmt_10bit);
      pix_fmt_yuv444_8bit = map_pix_fmt(avcodec_pix_fmt_yuv444_8bit);
      pix_fmt_yuv444_10bit = map_pix_fmt(avcodec_pix_fmt_yuv444_10bit);
    }

    AVHWDeviceType avcodec_base_dev_type;
    AVHWDeviceType avcodec_derived_dev_type;
    AVPixelFormat avcodec_dev_pix_fmt;
    AVPixelFormat avcodec_pix_fmt_8bit;
    AVPixelFormat avcodec_pix_fmt_10bit;
    AVPixelFormat avcodec_pix_fmt_yuv444_8bit;
    AVPixelFormat avcodec_pix_fmt_yuv444_10bit;

    init_buffer_function_t init_avcodec_hardware_input_buffer;
  };

  struct encoder_platform_formats_nvenc: encoder_platform_formats_t {
    encoder_platform_formats_nvenc(
      const platf::mem_type_e &dev_type,
      const platf::pix_fmt_e &pix_fmt_8bit,
      const platf::pix_fmt_e &pix_fmt_10bit,
      const platf::pix_fmt_e &pix_fmt_yuv444_8bit,
      const platf::pix_fmt_e &pix_fmt_yuv444_10bit
    ) {
      encoder_platform_formats_t::dev_type = dev_type;
      encoder_platform_formats_t::pix_fmt_8bit = pix_fmt_8bit;
      encoder_platform_formats_t::pix_fmt_10bit = pix_fmt_10bit;
      encoder_platform_formats_t::pix_fmt_yuv444_8bit = pix_fmt_yuv444_8bit;
      encoder_platform_formats_t::pix_fmt_yuv444_10bit = pix_fmt_yuv444_10bit;
    }
  };

  struct encoder_t {
    std::string_view name;

    enum flag_e {
      PASSED,  ///< Indicates the encoder is supported.
      REF_FRAMES_RESTRICT,  ///< Set maximum reference frames.
      DYNAMIC_RANGE,  ///< HDR support.
      YUV444,  ///< YUV 4:4:4 support.
      VUI_PARAMETERS,  ///< AMD encoder with VAAPI doesn't add VUI parameters to SPS.
      MAX_FLAGS  ///< Maximum number of flags.
    };

    static std::string_view from_flag(flag_e flag) {
#define _CONVERT(x) \
  case flag_e::x: \
    return std::string_view(#x)
      switch (flag) {
        _CONVERT(PASSED);
        _CONVERT(REF_FRAMES_RESTRICT);
        _CONVERT(DYNAMIC_RANGE);
        _CONVERT(YUV444);
        _CONVERT(VUI_PARAMETERS);
        _CONVERT(MAX_FLAGS);
      }
#undef _CONVERT

      return {"unknown"};
    }

    struct option_t {
      KITTY_DEFAULT_CONSTR_MOVE(option_t)
      option_t(const option_t &) = default;

      std::string name;
      std::variant<int, int *, std::optional<int> *, std::function<int()>, std::string, std::string *, std::function<const std::string(const config_t &)>> value;

      option_t(std::string &&name, decltype(value) &&value):
          name {std::move(name)},
          value {std::move(value)} {
      }
    };

    const std::unique_ptr<const encoder_platform_formats_t> platform_formats;

    struct codec_t {
      std::vector<option_t> common_options;
      std::vector<option_t> sdr_options;
      std::vector<option_t> hdr_options;
      std::vector<option_t> sdr444_options;
      std::vector<option_t> hdr444_options;
      std::vector<option_t> fallback_options;

      std::string name;
      std::bitset<MAX_FLAGS> capabilities;

      bool operator[](flag_e flag) const {
        return capabilities[(std::size_t) flag];
      }

      std::bitset<MAX_FLAGS>::reference operator[](flag_e flag) {
        return capabilities[(std::size_t) flag];
      }
    };

    codec_t av1;
    codec_t hevc;
    codec_t h264;

    const codec_t &codec_from_config(const config_t &config) const {
      switch (config.videoFormat) {
        default:
          BOOST_LOG(error) << "Unknown video format " << config.videoFormat << ", falling back to H.264";
          // fallthrough
        case 0:
          return h264;
        case 1:
          return hevc;
        case 2:
          return av1;
      }
    }

    uint32_t flags;
  };

  struct encode_session_t {
    virtual ~encode_session_t() = default;

    virtual int convert(platf::img_t &img) = 0;

    /// §REVIEW-1224 P4v-1：最近一次 encode() 編出來的那一張，給 [VIPLE-CAP] 分類用（只有編碼執行緒讀寫）
    struct last_encode_t {
      bool key_frame = false;
      bool flat_mv = false;  ///< 附了主機算的補幀向量
    } last_encode;

    /// §IDR-BURST：最近一張 IDR 的位元組數（編碼執行緒讀寫；0＝還沒有）。算丟包連發時的間隔用
    std::size_t last_idr_bytes = 0;

    /// §VR-FRUC-SRV：更新 VR 半速分頻數（供計算預算）及取回本幀計算之殘差 MV
    virtual void set_vr_mv_enc_div(int /*enc_div*/) {
    }

    /// §VR-MODES：場次中途換過更新率之後 driver 實際的出幀率（Hz；0＝不知道，用開場的值）。向量模組的時間預算照它算
    virtual void set_vr_mv_live_fps(int /*fps*/) {
    }

    /// §VR-MV-BUDGET：目前影像的目標碼率（kbps），向量的流量預算照它算
    virtual void set_vr_mv_video_kbps(int /*kbps*/) {
    }

    /// §FRUC-SRV-FPS（2026-12-18）：平面串流中途就地改了幀率（0x5504）。平面協力向量的每幀預算照新的幀率算；
    /// 編碼器重建時新的編碼裝置本來就照新設定建，不必呼叫
    virtual void set_flat_mv_fps(int /*fps*/) {
    }

    /// §VR-MV-AFTER-SEND：影像封包送出前建立待收尾工作、送出後呼叫 vr_mv_finish_job 收尾
    virtual std::shared_ptr<vr_game_mv_job_t> vr_mv_begin_job() {
      return nullptr;
    }

    virtual void vr_mv_finish_job(const std::shared_ptr<vr_game_mv_job_t> & /*job*/) {
    }

    virtual void request_idr_frame() = 0;

    virtual void request_normal_frame() = 0;

    virtual void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) = 0;

    /**
     * @brief VipleStream 2.0 §VR：下一幀開始一波長度 frameCnt 的 intra refresh。
     * @return false 表示這個 encoder 做不到（呼叫端改要 IDR）。預設一律 false，
     *         只有 NVENC（nvenc_base 的 forceIntraRefreshWithFrameCnt）實作。
     */
    virtual bool request_intra_refresh(int frameCnt) {
      return false;
    }

    /**
     * @brief §VR-RFI（2026-12-08）：VR 丟張後，下一幀改參考 firstLost 之前那張（作廢 firstLost 到最後編好的那張）。
     * @return false 表示做不到（不支援、或要作廢的範圍超過參考緩衝），呼叫端改要 IDR。預設一律 false，
     *         由 Linux 的 VR 編碼器（platform/linux/display_linux_vr.cpp）與 nvenc_encode_session_t（Windows SteamVR NVENC）實作。
     */
    virtual bool vr_invalidate_refs(uint32_t first_lost) {
      return false;
    }
  };

  // encoders
  extern encoder_t software;

#if !defined(__APPLE__)
  extern encoder_t nvenc;  // available for windows and linux
#endif

#ifdef _WIN32
  extern encoder_t amdvce;
  extern encoder_t quicksync;
  extern encoder_t mediafoundation;
#endif

#if defined(__linux__) || defined(linux) || defined(__linux) || defined(__FreeBSD__)
  extern encoder_t vaapi;
#endif

#ifdef __APPLE__
  extern encoder_t videotoolbox;
#endif

  struct packet_raw_t {
    virtual ~packet_raw_t() = default;

    virtual bool is_idr() = 0;

    virtual int64_t frame_index() = 0;

    virtual uint8_t *data() = 0;

    virtual size_t data_size() = 0;

    struct replace_t {
      std::string_view old;
      std::string_view _new;

      KITTY_DEFAULT_CONSTR_MOVE(replace_t)

      replace_t(std::string_view old, std::string_view _new) noexcept:
          old {std::move(old)},
          _new {std::move(_new)} {
      }
    };

    // §REVIEW-1103：原本是指向 encode session 成員的裸指標，packet 進全域佇列後 session 可能先被重建／
    // 解構 → 懸空。改成共同持有一份獨立的複本（內容與 string_view 指向的位元組一起活到 packet 消滅）。
    std::shared_ptr<const std::vector<replace_t>> replacements;
    void *channel_data = nullptr;
    bool after_ref_frame_invalidation = false;
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
    // §HOST-STALL：擷取端與轉色完成的時間點（封包後備用；主要仍由廣播端查編碼端的環狀紀錄）
    std::optional<std::chrono::steady_clock::time_point> ready_timestamp;
    std::optional<std::chrono::steady_clock::time_point> convert_end_timestamp;
    // §VIPLE-VR-LAT10：編碼開始與完成時間戳（PCVR 延遲分析用）
    std::optional<std::chrono::steady_clock::time_point> encode_start;
    std::optional<std::chrono::steady_clock::time_point> encode_end;
    vr_frame_meta_t vr_meta {};  // VipleStream 2.0 §VR：只有 VR session 會填
    /// §FLAT-FRUC-SRV：協商了 server 協力補幀的平面場次，這一張的向量 SEI NAL（含起始碼）；送出時接在影像位元流尾端
    std::shared_ptr<const std::vector<uint8_t>> flat_mv;
  };

  struct packet_raw_avcodec: packet_raw_t {
    packet_raw_avcodec(const packet_raw_avcodec &) = delete;
    packet_raw_avcodec &operator=(const packet_raw_avcodec &) = delete;

    packet_raw_avcodec() {
      av_packet = av_packet_alloc();
    }

    ~packet_raw_avcodec() {
      av_packet_free(&this->av_packet);
    }

    bool is_idr() override {
      return av_packet && (av_packet->flags & AV_PKT_FLAG_KEY);
    }

    int64_t frame_index() override {
      return av_packet ? av_packet->pts : 0;
    }

    uint8_t *data() override {
      return av_packet ? av_packet->data : nullptr;
    }

    size_t data_size() override {
      return av_packet ? av_packet->size : 0;
    }

    AVPacket *av_packet {nullptr};
  };

  struct packet_raw_generic: packet_raw_t {
    packet_raw_generic(std::vector<uint8_t> &&frame_data, int64_t frame_index, bool idr):
        frame_data {std::move(frame_data)},
        index {frame_index},
        idr {idr} {
    }

    bool is_idr() override {
      return idr;
    }

    int64_t frame_index() override {
      return index;
    }

    uint8_t *data() override {
      return frame_data.data();
    }

    size_t data_size() override {
      return frame_data.size();
    }

    std::vector<uint8_t> frame_data;
    int64_t index;
    bool idr;
  };

  using packet_t = std::unique_ptr<packet_raw_t>;

  struct hdr_info_raw_t {
    explicit hdr_info_raw_t(bool enabled):
        enabled {enabled},
        metadata {} {};
    explicit hdr_info_raw_t(bool enabled, const SS_HDR_METADATA &metadata):
        enabled {enabled},
        metadata {metadata} {};

    bool enabled;
    SS_HDR_METADATA metadata;
  };

  using hdr_info_t = std::unique_ptr<hdr_info_raw_t>;

  extern int active_hevc_mode;
  /// §VR-10BIT：目前選用的編碼器在最近一次探測裡通過了 HEVC 10-bit（VR 探測測的是 display_vr 來源的 10-bit SDR）
  bool hevc_10bit_supported();

  /// §RELAY-WS-RATE／§ABR-REBUILD：目前的編碼器改碼率要整個重建（AMF、MediaFoundation、VAAPI、Vulkan、VideoToolbox、QuickSync 的 AV1，
  /// 以及軟體編碼的 HEVC／AV1；見 qsv_rebuild_policy.h 的 encoder_rebuilds_for_bitrate）
  /// @param video_format 這一場的影像格式（0＝H.264、1＝HEVC、2＝AV1）
  bool bitrate_change_rebuilds_encoder(int video_format);
  /// §VR-AV1-DEFAULT：目前選用的編碼器是 NVENC。跟 last_encoder_probe_supported_vr_intra_refresh 不同：那個旗標在 VR 探測後
  /// 還要 VR 形狀驗過才是 true，這裡只問「是哪一種編碼器」，/serverinfo 與協商問到的意思一樣
  bool active_encoder_is_nvenc();
  /// §BROWSER-SCREEN：這台主機只能用處理器編碼（顯示卡的都開不起來）。還沒探測過回 false
  bool active_encoder_is_software();
  /// §FRUC-SRV-OFFER：這台主機現在給不給得出平面協力補幀的向量。/serverinfo 的能力位元與 /launch 的回答都問這裡：
  /// 設定開著，而且目前的編碼器與擷取來源走得到估計器（Windows 的軟體編碼、Linux 的 NvFBC 走不到；Linux 另外要有 Vulkan）。
  /// 還沒探測過編碼器時不知道會選到哪一個，當作可以（/launch 在探測完之後才問）
  bool flat_fruc_srv_usable();
  extern int active_av1_mode;
  extern bool last_encoder_probe_supported_ref_frames_invalidation;
  extern std::array<bool, 3> last_encoder_probe_supported_yuv444_for_codec;  // 0 - H.264, 1 - HEVC, 2 - AV1
  /// 這個 codec 的 4:4:4 要不要對 client 宣告：探測通過，而且真的串流時用的擷取來源也走得了（/serverinfo 用這個，不直接看探測結果）
  bool yuv444_offered(std::size_t codec);
  // VipleStream 2.0 §VR：最近一次探測選到的 encoder 能不能做隨選 intra refresh（目前只有
  // Windows 的原生 NVENC；實際支援度要等 encoder 建立時查 NV_ENC_CAPS_SUPPORT_INTRA_REFRESH，
  // 查不到時 LOSS 會退回 IDR）。決定 /serverinfo 的 RECOVERY_INTRA 與 launch 的 recovery 模式。
  extern bool last_encoder_probe_supported_vr_intra_refresh;

  // §PERF-1113：§VR-RATE-AUTO 半速時，編碼執行緒把「目前的分頻」與「上一張確定要編的影像時間」發布出來，
  // 擷取執行緒（display_vr_t::capture）在複製之前用同一條時間規則先判斷這一張會不會被丟——會丟就不複製、不喚醒編碼。
  // 最後決定仍在編碼執行緒（vr::session_state_t::rate_skip_image）；這兩個值只是它的結果的副本，擷取端讀到舊值時
  // 只會少丟（照舊交給編碼執行緒判斷），不會多丟。inline 變數：不需要 video.cpp 提供定義（單獨編譯的測試也連得過）。
  inline std::atomic<int> vr_rate_pub_div {1};  ///< 1＝全速（擷取端不提早丟）
  inline std::atomic<int64_t> vr_rate_pub_last_sent_ns {0};  ///< steady_clock 的 ns；0＝還沒有
  // §VR-RATE-AUTO：擷取端發布目前的畫面狀態（vr::rate_guard::capture_state_e；0＝unknown），
  // 讓 stream.cpp 在等待畫面、hold、沒有遊戲擷取來源期間忽略 client 的自動降半速要求。
  inline std::atomic<uint8_t> vr_capture_state {0};

  void capture(
    safe::mail_t mail,
    config_t config,
    void *channel_data
  );

  /**
   * @param capture_source M1b S1-09（§C.6）：0 = 桌面（舊行為）；1 = VR（display_vr_t，略過 output 對映、HDR／YUV444）。
   * @param shape VR 形狀；capture_source == 1 時用來做 1:1 的 VR 形狀驗證（nullptr = 只做一般可用性）。
   */
  bool validate_encoder(encoder_t &encoder, bool expect_failure, int capture_source = 0, const vr_probe_shape_t *shape = nullptr);

  /**
   * @brief Probe encoders and select the preferred encoder.
   * This is called once at startup and each time a stream is launched to
   * ensure the best encoder is selected. Encoder availability can change
   * at runtime due to all sorts of things from driver updates to eGPUs.
   *
   * @warning This is only safe to call when there is no client actively streaming.
   * @param capture_source M1b S1-09：0 = 桌面（預設，行為與舊版相同）；1 = VR。VR 探測前一定要先建立
   *        vr_probe_scope，探測結束（或 VR session 結束）時才能把桌面的探測結果還原。
   * @param shape VR 形狀（capture_source == 1 時必填）。
   * @param vr_cache §VR-PROBE-CACHE：VR 探測可以沿用行程內快取的同形狀結果（命中時只用 VR 形狀真的開一次編碼器確認）。
   *        false＝一律完整探測、結果也不存（selftest 要測的就是探測本身）。桌面探測不看這個參數。
   */
  int probe_encoders(int capture_source = 0, const vr_probe_shape_t *shape = nullptr, bool vr_cache = true);

  /**
   * @brief §LOGDROP-1127：上一次 probe_encoders() 失敗的原因。
   *        /launch 的 503 要能分辨「沒有顯示器」與「沒有可用的 encoder」；舊 client 只看錯誤碼（維持 503）。
   */
  enum class probe_failure_e {
    none,  ///< 上次探測成功（或還沒探測過）
    display,  ///< 目前沒有任何 active 顯示器，探測被擋下
    encoder,  ///< 有顯示器，但找不到可用的 encoder
  };

  probe_failure_e last_probe_failure();

  /**
   * @brief M1b S1-09（§C.6 第 6 點）：把桌面探測的全域狀態（chosen_encoder、active_*_mode、
   *        last_encoder_probe_supported_*、每個 encoder 的 h264／hevc／av1 bitset、快取的來源）存起來。
   *        VR 探測會覆寫這些值；呼叫端以 vr_probe_scope 保證任何出口都還原。重複呼叫只保留第一份（巢狀安全）。
   */
  void save_desktop_probe_state();

  /// 還原 save_desktop_probe_state() 存的狀態；沒有存過時不動作。桌面從沒探測過時還原成「未探測」。
  void restore_desktop_probe_state();

  /// §REVIEW-1111：快照交給 VR session 了（vr_probe_scope::handoff_to_session 呼叫）
  void mark_desktop_probe_handed_off();

  /**
   * @brief VR 探測的 RAII 守衛（§C.6 第 6 點）。建構時存桌面探測狀態，解構時還原；
   *        只有 VR launch session 成功建立時呼叫 handoff_to_session()，改由 VR session 結束時還原。
   */
  class vr_probe_scope {
  public:
    vr_probe_scope() {
      save_desktop_probe_state();
    }

    ~vr_probe_scope() {
      if (!handed_off_) {
        restore_desktop_probe_state();
      }
    }

    vr_probe_scope(const vr_probe_scope &) = delete;
    vr_probe_scope &operator=(const vr_probe_scope &) = delete;

    /// VR session 接手：解構時不還原（VR session 結束或 launch 逾時時呼叫 restore_desktop_probe_state()）
    void handoff_to_session() {
      handed_off_ = true;
      mark_desktop_probe_handed_off();
    }

  private:
    bool handed_off_ = false;
  };

  // Several NTSC standard refresh rates are hardcoded here, because their
  // true rate requires a denominator of 1001. ffmpeg's av_d2q() would assume it could
  // reduce 29.97 to 2997/100 but this would be slightly wrong. We also include
  // support for 23.976 film in case someone wants to stream a film at the perfect
  // framerate.
  inline AVRational framerateX100_to_rational(const int framerateX100) {
    if (framerateX100 <= 0) {
      return AVRational {60, 1};
    }
    if (framerateX100 % 2997 == 0) {
      // Multiples of NTSC 29.97 e.g. 59.94, 119.88
      return AVRational {(framerateX100 / 2997) * 30000, 1001};
    }
    switch (framerateX100) {
      case 2397:  // the other weird NTSC framerate, assume these want 23.976 film
      case 2398:
        return AVRational {24000, 1001};
      default:
        // any other fractional rate can be reduced by ffmpeg. Max is set to 1 << 26 based on docs:
        // "rational numbers with |num| <= 1<<26 && |den| <= 1<<26 can be recovered exactly from their double representation"
        return av_d2q((double) framerateX100 / 100.0f, 1 << 26);
    }
  }
}  // namespace video
