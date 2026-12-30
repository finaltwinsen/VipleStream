/**
 * @file src/video.cpp
 * @brief Definitions for video.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <list>
#include <thread>
#include <vector>

// lib includes
#include <boost/pointer_cast.hpp>

extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

// local includes
#include "abr_congestion.h"
#include "abr_signals.h"
#include "avcodec_level_pin.h"
#include "cap_verdict.h"
#include "cbs.h"
#include "content_fps.h"  // §CONTENT-FPS
#include "config.h"
#include "display_device.h"
#include "flat_fruc_gpu_policy.h"
#include "fruc_srv_auto_off.h"
#include "globals.h"
#include "host_stall.h"
#include "param_set_keep.h"
#include "session_rules.h"  // §FPS-CHANGE：refresh_x100_after_fps_change
#include "still_pace.h"
#include "view_phase_policy.h"  // §VIEW-PHASE
#include "input.h"
#include "logging.h"
#include "src/utf_utils.h"
#include "nvenc/nvenc_base.h"
#include "nvenc/nvenc_ffmpeg_opts.h"
#include "platform/common.h"
#include "probe_resume_gate.h"
#include "sync.h"
#include "thread_scratch.h"
#include "video.h"
#include "video_probe_cache_2d.h"
#include "pyrowave_encode.h"
#include "nvenc_ff_ramp_policy.h"
#include "qsv_rebuild_policy.h"
#include "vr/vr_av1_policy.h"
#include "vr/vr_clock.h"  // §VR-DUAL-AUTO：編碼完成的時刻換成 vr_clock ns（ticks_to_ns）
#include "vr/vr_dualgpu_latency.h"
#include "vr/vr_loss_idr_gate.h"
#include "vr/vr_bridge.h"
#include "vr/vr_game_mv_job.h"
#include "vr/vr_half_stride.h"  // §VR-HALF-STRIDE
#include "vr/vr_probe_store.h"
#include "vr/vr_session.h"
#if defined(__linux__)
  #include "platform/linux/capture_heal_policy.h"
  #include "platform/linux/capture_import_diag.h"
  #include "platform/linux/display_linux_vr.h"
  #if defined(SUNSHINE_BUILD_VULKAN)
    #include "platform/linux/flat_fruc_mv_vk.h"
  #endif
  #if !defined(__FreeBSD__)
    #include "platform/linux/nvenc_cuda_flat.h"
    // §FLAT-NVENC-444：Linux 平面串流原生 4:4:4 的宣告規則（純函式）
    #include "nvenc/nvenc_cuda_flat_policy.h"
  #endif
#endif
// §VR-WIN-RUNTIME：runtime 擷取＋CUDA NVENC 的 VR display（platform/linux/display_linux_vr.cpp）在哪些平台編進來。
// Linux 一律有；Windows 只在協商成 runtime 路徑的場次建（rtsp.cpp 的 vrWinRuntime），其他場次這幾個接點都是「不是我們的」直接略過
#if defined(__linux__) || defined(_WIN32)
  #define VIPLE_VR_CUDA_DISPLAY 1
#endif
#if defined(_WIN32)
  #include "platform/linux/display_linux_vr.h"
#endif

#ifdef _WIN32
// Pre-include d3d11.h with C++ linkage before FFmpeg pulls it in via extern "C",
// which would cause operator== overload conflicts in d3d11.h on MSVC.
#  include <d3d11.h>
extern "C" {
  #include <libavutil/hwcontext_d3d11va.h>
}
  #include "platform/windows/qsv_session.h"  // §QSV-OLD-DRIVER
#  include "platform/windows/sleep_clock.h"  // §PROBE-SLEEP
#endif

using namespace std::literals;

namespace video {

  namespace {
    // §HOST-STALL：編碼執行緒呼叫 encode() 前填入的 pending 現在放在 host_stall.h 的 current_encode（thread_local），
    // 讓 Linux VR／PyroWave 等其他編譯單元也能在封包進佇列前讀同一份並發布。

    // §LOGDROP-1127：最近一次探測失敗的原因（/launch 的 503 訊息要分辨「沒有顯示器」與「沒有 encoder」）
    std::atomic<probe_failure_e> g_probe_failure {probe_failure_e::none};

    /**
     * @brief Check if we can allow probing for the encoders.
     * @return True if there should be no issues with the probing, false if we should prevent it.
     */
    bool allow_encoder_probing() {
      const auto devices {display_device::enumerate_devices()};

      // If there are no devices, then either the API is not working correctly or OS does not support the lib.
      // Either way we should not block the probing in this case as we can't tell what's wrong.
      if (devices.empty()) {
        return true;
      }

      // Since Windows 11 24H2, it is possible that there will be no active devices present
      // for some reason (probably a bug). Trying to probe encoders in such a state locks/breaks the DXGI
      // and also the display device for Windows. So we must have at least 1 active device.
      const bool at_least_one_device_is_active = std::any_of(std::begin(devices), std::end(devices), [](const auto &device) {
        // If device has additional info, it is active.
        return static_cast<bool>(device.m_info);
      });

      if (at_least_one_device_is_active) {
        return true;
      }

      BOOST_LOG(error) << "No display devices are active at the moment! Cannot probe the encoders.";
      g_probe_failure.store(probe_failure_e::display, std::memory_order_relaxed);
      return false;
    }
  }  // namespace

  probe_failure_e last_probe_failure() {
    return g_probe_failure.load(std::memory_order_relaxed);
  }

  void free_ctx(AVCodecContext *ctx) {
    avcodec_free_context(&ctx);
  }

  void free_frame(AVFrame *frame) {
    av_frame_free(&frame);
  }

  void free_buffer(AVBufferRef *ref) {
    av_buffer_unref(&ref);
  }

  namespace nv {

    enum class profile_h264_e : int {
      high = 2,  ///< High profile
      high_444p = 3,  ///< High 4:4:4 Predictive profile
    };

    enum class profile_hevc_e : int {
      main = 0,  ///< Main profile
      main_10 = 1,  ///< Main 10 profile
      rext = 2,  ///< Rext profile
    };

  }  // namespace nv

  namespace qsv {

    enum class profile_h264_e : int {
      high = 100,  ///< High profile
      high_444p = 244,  ///< High 4:4:4 Predictive profile
    };

    enum class profile_hevc_e : int {
      main = 1,  ///< Main profile
      main_10 = 2,  ///< Main 10 profile
      rext = 4,  ///< RExt profile
    };

    enum class profile_av1_e : int {
      main = 1,  ///< Main profile
      high = 2,  ///< High profile
    };

  }  // namespace qsv

  util::Either<avcodec_buffer_t, int> dxgi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  util::Either<avcodec_buffer_t, int> vaapi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  util::Either<avcodec_buffer_t, int> cuda_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  util::Either<avcodec_buffer_t, int> vt_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  util::Either<avcodec_buffer_t, int> vulkan_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);

  class avcodec_software_encode_device_t: public platf::avcodec_encode_device_t {
  public:
    int convert(platf::img_t &img) override {
      // If we need to add aspect ratio padding, we need to scale into an intermediate output buffer
      bool requires_padding = (sw_frame->width != sws_output_frame->width || sw_frame->height != sws_output_frame->height);

      // Setup the input frame using the caller's img_t
      sws_input_frame->data[0] = img.data;
      sws_input_frame->linesize[0] = img.row_pitch;

      // Perform color conversion and scaling to the final size
      auto status = sws_scale_frame(sws.get(), requires_padding ? sws_output_frame.get() : sw_frame.get(), sws_input_frame.get());
      if (status < 0) {
        char string[AV_ERROR_MAX_STRING_SIZE];
        BOOST_LOG(error) << "Couldn't scale frame: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
        return -1;
      }

      // If we require aspect ratio padding, copy the output frame into the final padded frame
      if (requires_padding) {
        auto fmt_desc = av_pix_fmt_desc_get((AVPixelFormat) sws_output_frame->format);
        auto planes = av_pix_fmt_count_planes((AVPixelFormat) sws_output_frame->format);
        for (int plane = 0; plane < planes; plane++) {
          auto shift_h = plane == 0 ? 0 : fmt_desc->log2_chroma_h;
          auto shift_w = plane == 0 ? 0 : fmt_desc->log2_chroma_w;
          auto offset = ((offsetW >> shift_w) * fmt_desc->comp[plane].step) + (offsetH >> shift_h) * sw_frame->linesize[plane];

          // Copy line-by-line to preserve leading padding for each row
          for (int line = 0; line < sws_output_frame->height >> shift_h; line++) {
            memcpy(sw_frame->data[plane] + offset + (line * sw_frame->linesize[plane]), sws_output_frame->data[plane] + (line * sws_output_frame->linesize[plane]), (size_t) (sws_output_frame->width >> shift_w) * fmt_desc->comp[plane].step);
          }
        }
      }

      // If frame is not a software frame, it means we still need to transfer from main memory
      // to vram memory
      if (frame->hw_frames_ctx) {
        auto status = av_hwframe_transfer_data(frame, sw_frame.get(), 0);
        if (status < 0) {
          char string[AV_ERROR_MAX_STRING_SIZE];
          BOOST_LOG(error) << "Failed to transfer image data to hardware frame: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
          return -1;
        }
      }

      return 0;
    }

    int set_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx) override {
      this->frame = frame;

      // If it's a hwframe, allocate buffers for hardware
      if (hw_frames_ctx) {
        hw_frame.reset(frame);

        if (av_hwframe_get_buffer(hw_frames_ctx, frame, 0)) {
          return -1;
        }
      } else {
        sw_frame.reset(frame);
      }

      return 0;
    }

    void apply_colorspace() override {
      auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);
      sws_setColorspaceDetails(sws.get(), sws_getCoefficients(SWS_CS_DEFAULT), 0, sws_getCoefficients(avcodec_colorspace.software_format), avcodec_colorspace.range - 1, 0, 1 << 16, 1 << 16);
    }

    /**
     * When preserving aspect ratio, ensure that padding is black
     */
    int prefill() {
      auto frame = sw_frame ? sw_frame.get() : this->frame;
      // §REVIEW-1127 video #7：av_frame_get_buffer 對已經有緩衝的 frame（軟體編碼時 frame 來自 avcodec）回 EINVAL，
      // 所以不看這兩個呼叫的回傳值，改在之後檢查 data[0]：配置失敗（OOM）才回錯，避免 fill_black 寫空指標。
      av_frame_get_buffer(frame, 0);
      av_frame_make_writable(frame);
      if (!frame->data[0]) {
        BOOST_LOG(error) << "Failed to allocate the software conversion frame"sv;
        return -1;
      }
      ptrdiff_t linesize[4] = {frame->linesize[0], frame->linesize[1], frame->linesize[2], frame->linesize[3]};
      av_image_fill_black(frame->data, linesize, (AVPixelFormat) frame->format, frame->color_range, frame->width, frame->height);
      return 0;
    }

    int init(int in_width, int in_height, AVFrame *frame, AVPixelFormat format, bool hardware) {
      // If the device used is hardware, yet the image resides on main memory
      if (hardware) {
        sw_frame.reset(av_frame_alloc());
        if (!sw_frame) {
          return -1;  // §REVIEW-1127 video #7：av_frame_alloc 失敗（OOM）不可解參照
        }

        sw_frame->width = frame->width;
        sw_frame->height = frame->height;
        sw_frame->format = format;
      } else {
        this->frame = frame;
      }

      // Fill aspect ratio padding in the destination frame
      if (prefill()) {
        return -1;  // §REVIEW-1127 video #7
      }

      auto out_width = frame->width;
      auto out_height = frame->height;

      // Ensure aspect ratio is maintained
      auto scalar = std::fminf((float) out_width / in_width, (float) out_height / in_height);
      out_width = in_width * scalar;
      out_height = in_height * scalar;

      sws_input_frame.reset(av_frame_alloc());
      sws_output_frame.reset(av_frame_alloc());
      if (!sws_input_frame || !sws_output_frame) {
        return -1;  // §REVIEW-1127 video #7：av_frame_alloc 失敗（OOM）不可解參照
      }
      sws_input_frame->width = in_width;
      sws_input_frame->height = in_height;
      sws_input_frame->format = AV_PIX_FMT_BGR0;

      sws_output_frame->width = out_width;
      sws_output_frame->height = out_height;
      sws_output_frame->format = format;

      // Result is always positive
      offsetW = (frame->width - out_width) / 2;
      offsetH = (frame->height - out_height) / 2;

      sws.reset(sws_alloc_context());
      if (!sws) {
        return -1;
      }

      AVDictionary *options {nullptr};
      av_dict_set_int(&options, "srcw", sws_input_frame->width, 0);
      av_dict_set_int(&options, "srch", sws_input_frame->height, 0);
      av_dict_set_int(&options, "src_format", sws_input_frame->format, 0);
      av_dict_set_int(&options, "dstw", sws_output_frame->width, 0);
      av_dict_set_int(&options, "dsth", sws_output_frame->height, 0);
      av_dict_set_int(&options, "dst_format", sws_output_frame->format, 0);
      av_dict_set_int(&options, "sws_flags", SWS_LANCZOS | SWS_ACCURATE_RND, 0);
      av_dict_set_int(&options, "threads", config::video.min_threads, 0);

      auto status = av_opt_set_dict(sws.get(), &options);
      av_dict_free(&options);
      if (status < 0) {
        char string[AV_ERROR_MAX_STRING_SIZE];
        BOOST_LOG(error) << "Failed to set SWS options: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
        return -1;
      }

      status = sws_init_context(sws.get(), nullptr, nullptr);
      if (status < 0) {
        char string[AV_ERROR_MAX_STRING_SIZE];
        BOOST_LOG(error) << "Failed to initialize SWS: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
        return -1;
      }

      return 0;
    }

    // Store ownership when frame is hw_frame
    avcodec_frame_t hw_frame;

    avcodec_frame_t sw_frame;
    avcodec_frame_t sws_input_frame;
    avcodec_frame_t sws_output_frame;
    sws_t sws;

    // Offset of input image to output frame in pixels
    int offsetW;
    int offsetH;
  };

  enum flag_e : uint32_t {
    DEFAULT = 0,  ///< Default flags
    PARALLEL_ENCODING = 1 << 1,  ///< Capture and encoding can run concurrently on separate threads
    H264_ONLY = 1 << 2,  ///< When HEVC is too heavy
    LIMITED_GOP_SIZE = 1 << 3,  ///< Some encoders don't like it when you have an infinite GOP_SIZE. e.g. VAAPI
    SINGLE_SLICE_ONLY = 1 << 4,  ///< Never use multiple slices. Older intel iGPU's ruin it for everyone else
    CBR_WITH_VBR = 1 << 5,  ///< Use a VBR rate control mode to simulate CBR
    RELAXED_COMPLIANCE = 1 << 6,  ///< Use FF_COMPLIANCE_UNOFFICIAL compliance mode
    NO_RC_BUF_LIMIT = 1 << 7,  ///< Don't set rc_buffer_size
    REF_FRAMES_INVALIDATION = 1 << 8,  ///< Support reference frames invalidation
    ALWAYS_REPROBE = 1 << 9,  ///< This is an encoder of last resort and we want to aggressively probe for a better one
    YUV444_SUPPORT = 1 << 10,  ///< Encoder may support 4:4:4 chroma sampling depending on hardware
    ASYNC_TEARDOWN = 1 << 11,  ///< Encoder supports async teardown on a different thread
    FIXED_GOP_SIZE = 1 << 12,  ///< Use fixed small GOP size (encoder doesn't support on-demand IDR frames)
  };

  /// §REVIEW-1224 P2-7：在色彩轉換之前送出，讓向量盡早開始。兩者用同一個 GPU 佇列，轉換與編碼會不會因此排在向量後面，
  /// 要看驅動怎麼排，還沒有數字：[VIPLE-CAP] 的 srvMv 分得出這段有沒有在算向量，比較方法在 docs/specs/flat_fruc_server_assist.md §6.8.2。
  /// 差距確實接近 gpu_ms 時，改成「GL 轉換 flush 之後、cuGraphicsMapResources 之前」送出；只對調兩行會讓向量等轉換做完才開始。
  inline void flat_mv_observe_linux(platf::encode_device_t *dev, platf::img_t &img) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
    if (dev && dev->flat_mv_codec >= 0) {
      platf::flat_mv_vk::observe(*dev, img);
    }
#else
    (void) dev;
    (void) img;
#endif
  }

  inline void flat_mv_release_linux(platf::encode_device_t *dev) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
    if (dev) {
      platf::flat_mv_vk::release(*dev);
    }
#else
    (void) dev;
#endif
  }

  /// early＝硬體編碼進行中先取（take_early）。只讓 Linux 引擎的 10 秒行 pipe= 照實際的取用時機印（§FLAT-MV-SESSION）
  inline bool flat_mv_take_linux(platf::encode_device_t &dev, std::vector<uint8_t> &nal, bool early = false) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
    // codec 已交給 Vulkan 引擎時，take 回 false 代表這一張不附 SEI（匯入失敗或診斷抑制）。
    // 不可再落到裝置的 virtual，否則會把「沒有向量」誤送成靜止、client 的「2 秒收不到就停補」不會動。
    if (dev.flat_mv_codec >= 0) {
      return platf::flat_mv_vk::take(dev, nal, early);
    }
#else
    (void) early;
#endif
    return dev.flat_mv_take(nal);
  }

  /**
   * §FLAT-MV-OVERLAP（2026-12-18）：平面向量的讀回與打包（Map／等 fence＋MED 預測＋Exp-Golomb＋SEI／OBU）原本在編碼完成、
   * 封包交給送出端之前做，量到 0.1～0.9 ms 直接加在每一張的送出延遲上。
   *
   * 不能照字面「影像送出之後再送向量」：平面向量是接在同一個 AU 尾端的 SEI／OBU_PADDING，client 用它所在的 AU 對幀
   *（flatmvstore.cpp 的 frameNumber），沒有自己的幀號。晚一張送會被套到錯的幀，舊 client 也照樣會這樣解。
   * 相容的做法是把這段挪到硬體編碼「已送出、還沒取回位元流」的空檔：NVENC（Windows、Linux）用既有的 on_submitted。
   * AVCodec 沒有這個空檔（見 encode_avcodec），照舊編碼完才取。線上格式、順序、所在的 AU 都不變。先取好的結果記著幀號，只交給同一張的封包；
   * 對不上（編碼器延遲出張、這張沒編出來）就丟掉，退回原本「編碼完才取」的做法。
   * 10 秒（正常時 30 秒）一行 [VIPLE-FRUC-SRV-TX]：overlapped＝在空檔取好的張數，after_encode＝還是在編碼完才取的張數，
   * after_encode_ms＝這些張數平均多加在送出前的時間（舊版每一張都是這種）。
   */
  struct flat_mv_stash_t {
    std::shared_ptr<std::vector<uint8_t>> nal;
    int64_t frame = -1;
    uint32_t n_early = 0;
    uint32_t n_late = 0;
    double early_ms = 0;
    double late_ms = 0;
    bool logged = false;
    std::chrono::steady_clock::time_point t0 {};

    void reset() {
      nal.reset();
      frame = -1;
    }

    /// 硬體編碼的空檔：先取這一張的向量。
    void take_early(platf::encode_device_t &dev, int64_t frame_nr) {
      const auto t = std::chrono::steady_clock::now();
      auto out = std::make_shared<std::vector<uint8_t>>();
      nal = flat_mv_take_linux(dev, *out, true) ? std::move(out) : nullptr;
      frame = frame_nr;
      early_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
      ++n_early;
    }

    /// 封包組好時：同一張先取過就直接用（可能是 nullptr＝這張不附加），沒有就照舊現在取。
    std::shared_ptr<std::vector<uint8_t>> take_for(platf::encode_device_t &dev, int64_t frame_nr) {
      std::shared_ptr<std::vector<uint8_t>> out;
      if (frame == frame_nr) {
        out = std::move(nal);
        reset();
      } else {
        reset();
        const auto t = std::chrono::steady_clock::now();
        auto fresh = std::make_shared<std::vector<uint8_t>>();
        if (flat_mv_take_linux(dev, *fresh)) {
          out = std::move(fresh);
        }
        late_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        ++n_late;
      }
      log_if_due();
      return out;
    }

    void log_if_due() {
      const auto now = std::chrono::steady_clock::now();
      if (t0 == std::chrono::steady_clock::time_point {}) {
        t0 = now;
        return;
      }
      // §LOG-TRIM：第一次與有張數要等到編碼完才取時 10 秒一行，正常時 30 秒一行
      const auto elapsed = now - t0;
      if (elapsed < ((n_late > 0 || !logged) ? 10s : 30s)) {
        return;
      }
      logged = true;
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV-TX] "sv << std::lround(std::chrono::duration<double>(elapsed).count()) << "s: frames="sv << (n_early + n_late) << " overlapped="sv << n_early
                      << " overlap_ms="sv << (n_early ? early_ms / n_early : 0.0) << " after_encode="sv << n_late
                      << " after_encode_ms="sv << (n_late ? late_ms / n_late : 0.0);
      t0 = now;
      n_early = n_late = 0;
      early_ms = late_ms = 0;
    }
  };

  class avcodec_encode_session_t: public encode_session_t {
  public:
    avcodec_encode_session_t() = default;

    avcodec_encode_session_t(avcodec_ctx_t &&avcodec_ctx, std::unique_ptr<platf::avcodec_encode_device_t> encode_device, int inject):
        avcodec_ctx {std::move(avcodec_ctx)},
        device {std::move(encode_device)},
        inject {inject} {
    }

    avcodec_encode_session_t(avcodec_encode_session_t &&other) noexcept = default;

    ~avcodec_encode_session_t() {
      // Flush any remaining frames in the encoder
      // §REVIEW-1224 P1-1：編碼失敗過的不沖洗。裡面沒有要留的東西，而 Quick Sync 失敗之後再送一張就不會返回
      if (!failed && avcodec_send_frame(avcodec_ctx.get(), nullptr) == 0) {
        packet_raw_avcodec pkt;
        while (pkt.av_packet && avcodec_receive_packet(avcodec_ctx.get(), pkt.av_packet) == 0) {
          av_packet_unref(pkt.av_packet);
        }
      }

      // Order matters here because the context relies on the hwdevice still being valid
      avcodec_ctx.reset();
      flat_mv_release_linux(device.get());
      device.reset();
    }

    // Ensure objects are destroyed in the correct order
    avcodec_encode_session_t &operator=(avcodec_encode_session_t &&other) noexcept {
      if (this == &other) {
        return *this;
      }

      // Order matters: reset avcodec_ctx while hwdevice is still valid
      avcodec_ctx.reset();
      flat_mv_release_linux(device.get());
      device.reset();
      device = std::move(other.device);
      avcodec_ctx = std::move(other.avcodec_ctx);
      replacements = std::move(other.replacements);
      replacements_shared = std::move(other.replacements_shared);
      sps = std::move(other.sps);
      vps = std::move(other.vps);
      keep_param_sets = other.keep_param_sets;
      param_sets = std::move(other.param_sets);
      spare_packet = std::move(other.spare_packet);
      flat_mv_stash.reset();

      inject = other.inject;
      failed = other.failed;
      own_key_frame = other.own_key_frame;

      return *this;
    }

    int convert(platf::img_t &img) override {
      if (!device) {
        return -1;
      }
      flat_mv_observe_linux(device.get(), img);
      return device->convert(img);
    }

    void set_vr_mv_enc_div(int enc_div) override {
      if (device) {
        device->vr_mv_enc_div = enc_div;
      }
    }

    void set_vr_mv_live_fps(int fps) override {
      if (device) {
        device->vr_mv_live_fps = fps;
      }
    }

    void set_vr_mv_video_kbps(int kbps) override {
      if (device) {
        device->vr_mv_video_kbps = kbps;
      }
    }

    std::shared_ptr<vr_game_mv_job_t> vr_mv_begin_job() override {
      return (device && device->vr_mv_mode > 0) ? device->vr_mv_begin_job() : nullptr;
    }

    void vr_mv_finish_job(const std::shared_ptr<vr_game_mv_job_t> &job) override {
      if (device && device->vr_mv_mode > 0) {
        device->vr_mv_finish_job(job);
      } else if (job && job->state.load(std::memory_order_acquire) == vr_game_mv_job_t::pending) {
        job->state.store(vr_game_mv_job_t::failed, std::memory_order_release);
      }
    }

    void request_idr_frame() override {
      if (device && device->frame) {
        auto &frame = device->frame;
        frame->pict_type = AV_PICTURE_TYPE_I;
        frame->flags |= AV_FRAME_FLAG_KEY;
      }
    }

    void request_normal_frame() override {
      if (device && device->frame) {
        auto &frame = device->frame;
        frame->pict_type = AV_PICTURE_TYPE_NONE;
        frame->flags &= ~AV_FRAME_FLAG_KEY;
      }
    }

    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      BOOST_LOG(error) << "Encoder doesn't support reference frame invalidation";
      request_idr_frame();
    }

    avcodec_ctx_t avcodec_ctx;
    std::unique_ptr<platf::avcodec_encode_device_t> device;

    std::vector<packet_raw_t::replace_t> replacements;
    // §REVIEW-1103：給 packet 共同持有的複本（見 packet_raw_t::replacements）；replacements 變動時重建
    std::shared_ptr<const std::vector<packet_raw_t::replace_t>> replacements_shared;

    cbs::nal_t sps;
    cbs::nal_t vps;

    // inject sps/vps data into idr pictures
    int inject;

    /// §SF-PARAMSETS-HRD：level 已固定的 *_nvenc（H.264／HEVC），改碼率後的 IDR 換回場次開頭的 VPS／SPS（見 param_set_keep.h）
    bool keep_param_sets = false;
    param_set_keep::keeper_t param_sets;

    bool failed = false;  ///< 編碼失敗過：不可以再送任何東西給它
    bool own_key_frame = false;  ///< 最近一張是關鍵幀，但不是我們要的（換編碼器後的第一張、換碼率時驅動自己插的）

    // 緩存每幀結尾 EAGAIN 產生的空封包，避免熱路徑重複 heap alloc/free
    std::unique_ptr<packet_raw_avcodec> spare_packet;

    /// §FLAT-MV-OVERLAP：AVCodec 不提前取，只用它記 10 秒行的 after_encode
    flat_mv_stash_t flat_mv_stash;

    /// §FRUC-SRV-FPS：串流中就地改了幀率，向量估計器的預算跟著換（convert() 時讀 flat_mv_fps）
    void set_flat_mv_fps(int fps) override {
      if (device && device->flat_mv_codec >= 0 && fps > 0) {
        device->flat_mv_fps = fps;
      }
    }
  };

  class nvenc_encode_session_t: public encode_session_t {
  public:
    nvenc_encode_session_t(std::unique_ptr<platf::nvenc_encode_device_t> encode_device):
        device(std::move(encode_device)) {
    }

    ~nvenc_encode_session_t() {
      flat_mv_release_linux(device.get());
    }

    nvenc_encode_session_t(nvenc_encode_session_t &&) noexcept = default;
    nvenc_encode_session_t &operator=(nvenc_encode_session_t &&) noexcept = default;

    int convert(platf::img_t &img) override {
      if (!device) {
        return -1;
      }
      flat_mv_observe_linux(device.get(), img);
      return device->convert(img);
    }

    void set_vr_mv_enc_div(int enc_div) override {
      if (device) {
        device->vr_mv_enc_div = enc_div;
      }
    }

    void set_vr_mv_live_fps(int fps) override {
      if (device) {
        device->vr_mv_live_fps = fps;
      }
    }

    void set_vr_mv_video_kbps(int kbps) override {
      if (device) {
        device->vr_mv_video_kbps = kbps;
      }
    }

    std::shared_ptr<vr_game_mv_job_t> vr_mv_begin_job() override {
      return (device && device->vr_mv_mode > 0) ? device->vr_mv_begin_job() : nullptr;
    }

    void vr_mv_finish_job(const std::shared_ptr<vr_game_mv_job_t> &job) override {
      if (device && device->vr_mv_mode > 0) {
        device->vr_mv_finish_job(job);
      } else if (job && job->state.load(std::memory_order_acquire) == vr_game_mv_job_t::pending) {
        job->state.store(vr_game_mv_job_t::failed, std::memory_order_release);
      }
    }

    void request_idr_frame() override {
      force_idr = true;
    }

    void request_normal_frame() override {
      force_idr = false;
    }

    /// §P2：下一張是不是已經排定 IDR（編碼迴圈用它看 RFI 有沒有退回 IDR，記進 IDR 連發的帳）
    bool idr_pending() const {
      return force_idr;
    }

    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      if (!device || !device->nvenc) {
        return;
      }

      if (!device->nvenc->invalidate_ref_frames(first_frame, last_frame)) {
        force_idr = true;
      }
    }

    // VipleStream 2.0 §VR：下一幀帶 forceIntraRefreshWithFrameCnt。只有 encoder 建立時
    // 確實開了 intra refresh（vrProfile 且 GPU 支援）才接受，否則回 false 讓呼叫端改要 IDR。
    bool request_intra_refresh(int frameCnt) override {
      if (!device || !device->nvenc || frameCnt <= 0 || !device->nvenc->vr_intra_refresh_enabled()) {
        return false;
      }

      force_intra_refresh_frames = (uint32_t) frameCnt;
      return true;
    }

    // §VR-RFI：在 encode_run 同一條執行緒直接作廢（encode_frame 即使在 async 模式也會等完成並解鎖才返回）。
    // 作廢後若下一張編碼回傳空封包，nvenc_base 不更新 vr_rfi_range，下一張仍不能參考被作廢的幀。
    bool vr_invalidate_refs(uint32_t first_lost) override {
      if (!device || !device->nvenc) {
        return false;
      }
      return device->nvenc->vr_invalidate_from(first_lost);
    }

    nvenc::nvenc_encoded_frame encode_frame(uint64_t frame_index) {
      if (!device || !device->nvenc) {
        return {};
      }

      std::function<void()> on_submitted;
      if (device->vr_mv_mode > 0) {
        on_submitted = [dev = device.get()]() {
          dev->vr_mv_run_staged();
        };
      } else if (device->flat_mv_codec >= 0) {
        // §FLAT-MV-OVERLAP：硬體編碼進行中先把平面向量讀回、打包好，不再排在編碼完成之後
        on_submitted = [this, frame_index]() {
          flat_mv_stash.take_early(*device, (int64_t) frame_index);
        };
      }
      auto result = device->nvenc->encode_frame(frame_index, force_idr, force_intra_refresh_frames, on_submitted);
      // §REVIEW-1111：這一張沒有編出來時，要求的 IDR／intra refresh 留給下一張
      if (!result.data.empty()) {
        force_idr = false;
        force_intra_refresh_frames = 0;
      }
      return result;
    }

    /// §FLAT-FRUC-SRV／§FLAT-MV-OVERLAP：這一張的向量（硬體編碼期間取好的優先）；nullptr＝不附加
    std::shared_ptr<std::vector<uint8_t>> flat_mv_take_for(int64_t frame_nr) {
      if (!device || device->flat_mv_codec < 0) {
        return nullptr;
      }
      return flat_mv_stash.take_for(*device, frame_nr);
    }

    /// §FRUC-SRV-FPS：串流中就地改了幀率，向量估計器的預算跟著換（convert() 時讀 flat_mv_fps）
    void set_flat_mv_fps(int fps) override {
      if (device && device->flat_mv_codec >= 0 && fps > 0) {
        device->flat_mv_fps = fps;
      }
    }

    flat_mv_stash_t flat_mv_stash;

    // VipleStream §ABR: expose for mid-stream bitrate reconfigure
    platf::nvenc_encode_device_t *get_nvenc_device() const {
      return device.get();
    }

    // §REVIEW-1118B：桌面 IDX_FPS_CHANGE 改 NVENC 幀率。不走 reconfigure_bitrate，
    // 那支是 ABR 每一步都在叫的，塞進 frameRateNum 會把碼率調整的語意一起改掉。
    bool reconfigure_framerate(int framerate) {
      if (!device || !device->nvenc) {
        return false;
      }
      return device->nvenc->reconfigure_framerate(framerate);
    }

  private:
    std::unique_ptr<platf::nvenc_encode_device_t> device;
    bool force_idr = false;
    uint32_t force_intra_refresh_frames = 0;  // §VR：0 = 這一幀不強制 intra refresh
  };

  struct sync_session_ctx_t {
    safe::signal_t *join_event;
    safe::mail_raw_t::event_t<bool> shutdown_event;
    safe::mail_raw_t::queue_t<packet_t> packets;
    safe::mail_raw_t::event_t<bool> idr_events;
    safe::mail_raw_t::event_t<hdr_info_t> hdr_events;
    safe::mail_raw_t::event_t<input::touch_port_t> touch_port_events;

    config_t config;
    int frame_nr;
    void *channel_data;
  };

  struct sync_session_t {
    sync_session_ctx_t *ctx;
    std::unique_ptr<encode_session_t> session;
  };

  using encode_session_ctx_queue_t = safe::queue_t<sync_session_ctx_t>;
  using encode_e = platf::capture_e;

  struct capture_ctx_t {
    img_event_t images;
    config_t config;
  };

  struct capture_thread_async_ctx_t {
    std::shared_ptr<safe::queue_t<capture_ctx_t>> capture_ctx_queue;
    std::thread capture_thread;

    safe::signal_t reinit_event;
    const encoder_t *encoder_p;
    sync_util::sync_t<std::weak_ptr<platf::display_t>> display_wp;
  };

  struct capture_thread_sync_ctx_t {
    encode_session_ctx_queue_t encode_session_ctx_queue {30};
  };

  int start_capture_sync(capture_thread_sync_ctx_t &ctx);
  void end_capture_sync(capture_thread_sync_ctx_t &ctx);
  int start_capture_async(capture_thread_async_ctx_t &ctx);
  void end_capture_async(capture_thread_async_ctx_t &ctx);

  // Keep a reference counter to ensure the capture thread only runs when other threads have a reference to the capture thread
  auto capture_thread_async = safe::make_shared<capture_thread_async_ctx_t>(start_capture_async, end_capture_async);
  auto capture_thread_sync = safe::make_shared<capture_thread_sync_ctx_t>(start_capture_sync, end_capture_sync);

#ifdef _WIN32
  encoder_t nvenc {
    "nvenc"sv,
    std::make_unique<encoder_platform_formats_nvenc>(
      platf::mem_type_e::dxgi,
      platf::pix_fmt_e::nv12,
      platf::pix_fmt_e::p010,
      platf::pix_fmt_e::ayuv,
      platf::pix_fmt_e::yuv444p16
    ),
    {
      {},  // Common options
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_nvenc"s,
    },
    {
      {},  // Common options
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_nvenc"s,
    },
    {
      {},  // Common options
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_nvenc"s,
    },
    PARALLEL_ENCODING | REF_FRAMES_INVALIDATION | YUV444_SUPPORT | ASYNC_TEARDOWN  // flags
  };
#elif !defined(__APPLE__)
  encoder_t nvenc {
    "nvenc"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
  #ifdef _WIN32
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_D3D11,
  #else
      AV_HWDEVICE_TYPE_CUDA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_CUDA,
  #endif
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
  #if defined(__linux__) && !defined(__FreeBSD__)
      // §FLAT-NVENC-444：Linux 平面串流用原生路徑做 8／10-bit 4:4:4；擷取不支援時探測會失敗，不宣告
      AV_PIX_FMT_YUV444P,
      AV_PIX_FMT_YUV444P10,
  #else
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
  #endif
  #ifdef _WIN32
      dxgi_init_avcodec_hardware_input_buffer
  #else
      cuda_init_avcodec_hardware_input_buffer
  #endif
    ),
    {
      // Common options
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {std::string {nvenc::ffmpeg::k_spatial_aq_option}, &config::video.nv_legacy.spatial_aq},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_nvenc"s,
    },
    {
      // Common options
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {std::string {nvenc::ffmpeg::k_spatial_aq_option}, &config::video.nv_legacy.spatial_aq},
      },
      {
        // SDR-specific options
        {"profile"s, (int) nv::profile_hevc_e::main},
      },
      {
        // HDR-specific options
        {"profile"s, (int) nv::profile_hevc_e::main_10},
      },
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_nvenc"s,
    },
    {
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"coder"s, &config::video.nv_legacy.h264_coder},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {std::string {nvenc::ffmpeg::k_spatial_aq_option}, &config::video.nv_legacy.spatial_aq},
      },
      {
        // SDR-specific options
        {"profile"s, (int) nv::profile_h264_e::high},
      },
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_nvenc"s,
    },
#if defined(__linux__) && !defined(__FreeBSD__)
    PARALLEL_ENCODING | YUV444_SUPPORT  // §FLAT-NVENC-444：4:4:4 由探測與原生路徑決定
#else
    PARALLEL_ENCODING
#endif
  };
#endif

#ifdef _WIN32
  encoder_t quicksync {
    "quicksync"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_QSV,
      AV_PIX_FMT_QSV,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_VUYX,
      AV_PIX_FMT_XV30,
      dxgi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
      },
      {
        // SDR-specific options
        {"profile"s, (int) qsv::profile_av1_e::main},
      },
      {
        // HDR-specific options
        {"profile"s, (int) qsv::profile_av1_e::main},
      },
      {
        // YUV444 SDR-specific options
        {"profile"s, (int) qsv::profile_av1_e::high},
      },
      {
        // YUV444 HDR-specific options
        {"profile"s, (int) qsv::profile_av1_e::high},
      },
      {},  // Fallback options
      "av1_qsv"s,
    },
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
        {"recovery_point_sei"s, 0},
        {"pic_timing_sei"s, 0},
      },
      {
        // SDR-specific options
        {"profile"s, (int) qsv::profile_hevc_e::main},
      },
      {
        // HDR-specific options
        {"profile"s, (int) qsv::profile_hevc_e::main_10},
      },
      {
        // YUV444 SDR-specific options
        {"profile"s, (int) qsv::profile_hevc_e::rext},
      },
      {
        // YUV444 HDR-specific options
        {"profile"s, (int) qsv::profile_hevc_e::rext},
      },
      {
        // Fallback options
        {"low_power"s, []() {
           return config::video.qsv.qsv_slow_hevc ? 0 : 1;
         }},
      },
      "hevc_qsv"s,
    },
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"cavlc"s, &config::video.qsv.qsv_cavlc},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
        {"recovery_point_sei"s, 0},
        {"vcm"s, 1},
        {"pic_timing_sei"s, 0},
        {"max_dec_frame_buffering"s, 1},
      },
      {
        // SDR-specific options
        {"profile"s, (int) qsv::profile_h264_e::high},
      },
      {},  // HDR-specific options
      {
        // YUV444 SDR-specific options
        {"profile"s, (int) qsv::profile_h264_e::high_444p},
      },
      {},  // YUV444 HDR-specific options
      {
        // Fallback options
        {"low_power"s, 0},  // Some old/low-end Intel GPUs don't support low power encoding
      },
      "h264_qsv"s,
    },
    PARALLEL_ENCODING | CBR_WITH_VBR | RELAXED_COMPLIANCE | NO_RC_BUF_LIMIT | YUV444_SUPPORT
  };

  encoder_t amdvce {
    "amdvce"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_D3D11,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      dxgi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"filler_data"s, false},
        {"forced_idr"s, 1},
        {"latency"s, "lowest_latency"s},
        {"async_depth"s, 1},
        {"skip_frame"s, 0},
        {"log_to_dbg"s, []() {
           return config::sunshine.min_log_level < 2 ? 1 : 0;
         }},
        {"preencode"s, &config::video.amd.amd_preanalysis},
        {"quality"s, &config::video.amd.amd_quality_av1},
        {"rc"s, &config::video.amd.amd_rc_av1},
        {"usage"s, &config::video.amd.amd_usage_av1},
        {"enforce_hrd"s, &config::video.amd.amd_enforce_hrd},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_amf"s,
    },
    {
      // Common options
      {
        {"filler_data"s, false},
        {"forced_idr"s, 1},
        {"latency"s, 1},
        {"async_depth"s, 1},
        {"skip_frame"s, 0},
        {"log_to_dbg"s, []() {
           return config::sunshine.min_log_level < 2 ? 1 : 0;
         }},
        {"gops_per_idr"s, 1},
        {"header_insertion_mode"s, "idr"s},
        {"preencode"s, &config::video.amd.amd_preanalysis},
        {"quality"s, &config::video.amd.amd_quality_hevc},
        {"rc"s, &config::video.amd.amd_rc_hevc},
        {"usage"s, &config::video.amd.amd_usage_hevc},
        {"vbaq"s, &config::video.amd.amd_vbaq},
        {"enforce_hrd"s, &config::video.amd.amd_enforce_hrd},
        {"level"s, [](const config_t &cfg) {
           auto size = (int64_t) cfg.width * cfg.height;
           // For 4K and below, try to use level 5.1 or 5.2 if possible
           if (size <= 8912896) {
             if (size * cfg.framerate <= 534773760LL) {
               return "5.1"s;
             } else if (size * cfg.framerate <= 1069547520LL) {
               return "5.2"s;
             }
           }
           return "auto"s;
         }},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_amf"s,
    },
    {
      // Common options
      {
        {"filler_data"s, false},
        {"forced_idr"s, 1},
        {"latency"s, 1},
        {"async_depth"s, 1},
        {"frame_skipping"s, 0},
        {"log_to_dbg"s, []() {
           return config::sunshine.min_log_level < 2 ? 1 : 0;
         }},
        {"preencode"s, &config::video.amd.amd_preanalysis},
        {"quality"s, &config::video.amd.amd_quality_h264},
        {"rc"s, &config::video.amd.amd_rc_h264},
        {"usage"s, &config::video.amd.amd_usage_h264},
        {"vbaq"s, &config::video.amd.amd_vbaq},
        {"enforce_hrd"s, &config::video.amd.amd_enforce_hrd},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {
        // Fallback options
        {"usage"s, 2 /* AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY */},  // Workaround for https://github.com/GPUOpen-LibrariesAndSDKs/AMF/issues/410
      },
      "h264_amf"s,
    },
    PARALLEL_ENCODING
  };

  encoder_t mediafoundation {
    "mediafoundation"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_D3D11,
      AV_PIX_FMT_NV12,  // SDR 4:2:0 8-bit (only format Qualcomm supports)
      AV_PIX_FMT_NONE,  // No HDR - Qualcomm MF only supports 8-bit
      AV_PIX_FMT_NONE,  // No YUV444 SDR
      AV_PIX_FMT_NONE,  // No YUV444 HDR
      dxgi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options for AV1 - Qualcomm MF encoder
      {
        {"hw_encoding"s, 1},
        {"rate_control"s, "cbr"s},
        {"scenario"s, "display_remoting"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_mf"s,
    },
    {
      // Common options for HEVC - Qualcomm MF encoder
      {
        {"hw_encoding"s, 1},
        {"rate_control"s, "cbr"s},
        {"scenario"s, "display_remoting"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_mf"s,
    },
    {
      // Common options for H.264 - Qualcomm MF encoder
      {
        {"hw_encoding"s, 1},
        {"rate_control"s, "cbr"s},
        {"scenario"s, "display_remoting"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_mf"s,
    },
    PARALLEL_ENCODING | FIXED_GOP_SIZE  // MF encoder doesn't support on-demand IDR frames
  };
#endif

  encoder_t software {
    "software"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_NONE,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_YUV420P,
      AV_PIX_FMT_YUV420P10,
      AV_PIX_FMT_YUV444P,
      AV_PIX_FMT_YUV444P10,
      nullptr
    ),
    {
      // libsvtav1 takes different presets than libx264/libx265.
      // We set an infinite GOP length, use a low delay prediction structure,
      // force I frames to be key frames, and set max bitrate to default to work
      // around a FFmpeg bug with CBR mode.
      {
        {"svtav1-params"s, "keyint=-1:pred-struct=1:force-key-frames=1:mbr=0"s},
        {"preset"s, &config::video.sw.svtav1_preset},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options

#ifdef ENABLE_BROKEN_AV1_ENCODER
           // Due to bugs preventing on-demand IDR frames from working and very poor
           // real-time encoding performance, we do not enable libsvtav1 by default.
           // It is only suitable for testing AV1 until the IDR frame issue is fixed.
      "libsvtav1"s,
#else
      {},
#endif
    },
    {
      // x265's Info SEI is so long that it causes the IDR picture data to be
      // kicked to the 2nd packet in the frame, breaking Moonlight's parsing logic.
      // It also looks like gop_size isn't passed on to x265, so we have to set
      // 'keyint=-1' in the parameters ourselves.
      // aq-mode=1: re-enable Adaptive Quantization (disabled by 'superfast' preset),
      //            improves quality in flat regions (skies, walls) at no latency cost.
      // frame-threads=1：FFmpeg 把 thread_count（min_threads，預設 2）當成同時編幾張畫面，蓋掉 tune=zerolatency 的 1，
      //            每張就晚一格才吐出來；封包的幀號也因此對不上，時間戳與補幀向量都不會附上。一張之內仍會多執行緒編（WPP）。
      {
        {"forced-idr"s, 1},
        {"x265-params"s, "info=0:keyint=-1:aq-mode=1:aq-strength=1.0:frame-threads=1"s},
        {"preset"s, &config::video.sw.sw_preset},
        {"tune"s, &config::video.sw.sw_tune},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "libx265"s,
    },
    {
      // Common options
      // x264-params: re-enable Adaptive Quantization (disabled by 'superfast' preset)
      // and psy-rd for better perceptual quality without adding latency.
      {
        {"preset"s, &config::video.sw.sw_preset},
        {"tune"s, &config::video.sw.sw_tune},
        {"x264-params"s, "aq-mode=1:aq-strength=1.0:psy-rd=1.0"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "libx264"s,
    },
    H264_ONLY | PARALLEL_ENCODING | ALWAYS_REPROBE | YUV444_SUPPORT
  };

#if defined(__linux__) || defined(linux) || defined(__linux) || defined(__FreeBSD__)
  encoder_t vaapi {
    "vaapi"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VAAPI,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_VAAPI,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      vaapi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_vaapi"s,
    },
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"sei"s, 0},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_vaapi"s,
    },
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"sei"s, 0},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_vaapi"s,
    },
    // RC buffer size will be set in platform code if supported
    LIMITED_GOP_SIZE | PARALLEL_ENCODING | NO_RC_BUF_LIMIT
  };

  #ifdef SUNSHINE_BUILD_VULKAN
  encoder_t vulkan {
    "vulkan"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VULKAN,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_VULKAN,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      vulkan_init_avcodec_hardware_input_buffer
    ),
    {
      // AV1
      {
        {"idr_interval"s, std::numeric_limits<int>::max()},
        {"tune"s, &config::video.vk.tune},
        {"rc_mode"s, &config::video.vk.rc_mode},
        {"units"s, 0},
        {"usage"s, "stream"s},
        {"content"s, "rendered"s},
        {"async_depth"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_vulkan"s,
    },
    {
      // HEVC
      {
        {"idr_interval"s, std::numeric_limits<int>::max()},
        {"tune"s, &config::video.vk.tune},
        {"rc_mode"s, &config::video.vk.rc_mode},
        {"units"s, 0},
        {"usage"s, "stream"s},
        {"content"s, "rendered"s},
        {"async_depth"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_vulkan"s,
    },
    {
      // H.264
      {
        {"idr_interval"s, std::numeric_limits<int>::max()},
        {"tune"s, &config::video.vk.tune},
        {"rc_mode"s, &config::video.vk.rc_mode},
        {"units"s, 0},
        {"usage"s, "stream"s},
        {"content"s, "rendered"s},
        {"async_depth"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_vulkan"s,
    },
    LIMITED_GOP_SIZE | PARALLEL_ENCODING
  };
  #endif  // SUNSHINE_BUILD_VULKAN
#endif  // linux

#ifdef __APPLE__
  encoder_t videotoolbox {
    "videotoolbox"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_VIDEOTOOLBOX,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      vt_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"allow_sw"s, &config::video.vt.vt_allow_sw},
        {"require_sw"s, &config::video.vt.vt_require_sw},
        {"realtime"s, &config::video.vt.vt_realtime},
        {"prio_speed"s, 1},
        {"max_ref_frames"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_videotoolbox"s,
    },
    {
      // Common options
      {
        {"allow_sw"s, &config::video.vt.vt_allow_sw},
        {"require_sw"s, &config::video.vt.vt_require_sw},
        {"realtime"s, &config::video.vt.vt_realtime},
        {"prio_speed"s, 1},
        {"max_ref_frames"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_videotoolbox"s,
    },
    {
      // Common options
      {
        {"allow_sw"s, &config::video.vt.vt_allow_sw},
        {"require_sw"s, &config::video.vt.vt_require_sw},
        {"realtime"s, &config::video.vt.vt_realtime},
        {"prio_speed"s, 1},
        {"max_ref_frames"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {
        // Fallback options
        {"flags"s, "-low_delay"},
      },
      "h264_videotoolbox"s,
    },
    DEFAULT
  };
#endif

  static const std::vector<encoder_t *> encoders {
#ifndef __APPLE__
    &nvenc,
#endif
#ifdef _WIN32
    &quicksync,
    &amdvce,
    &mediafoundation,
#endif
#if defined(__linux__) || defined(linux) || defined(__linux) || defined(__FreeBSD__)
  #ifdef SUNSHINE_BUILD_VULKAN
    &vulkan,
  #endif
    &vaapi,
#endif
#ifdef __APPLE__
    &videotoolbox,
#endif
    &software
  };

  // §REVIEW-1223 R5-5：探測執行緒會改、串流的影像執行緒與控制執行緒會讀。完整探測期間是空的（幾秒），探測失敗就一直是空的；
  // 要用好幾次的地方先取一份，不要每次重讀
  static std::atomic<encoder_t *> chosen_encoder {nullptr};
  int active_hevc_mode;

  bool hevc_10bit_supported() {
    const auto *const encoder = chosen_encoder.load();
    return encoder && encoder->hevc[encoder_t::PASSED] && encoder->hevc[encoder_t::DYNAMIC_RANGE];
  }

  bool bitrate_change_rebuilds_encoder(int video_format) {
    const auto *const encoder = chosen_encoder.load();  // 控制執行緒也會問；重新探測時它會暫時變空
    if (!encoder) {
      return false;
    }
    return qsv_rebuild::encoder_rebuilds_for_bitrate(encoder->name, video_format);
  }

  bool active_encoder_is_software() {
    return chosen_encoder.load() == &software;
  }

  bool active_encoder_is_nvenc() {
#ifndef __APPLE__
    return chosen_encoder == &nvenc;
#else
    return false;
#endif
  }

  bool flat_fruc_srv_usable() {
    if (!config::video.flat_fruc_srv) {
      return false;
    }
#ifdef _WIN32
    // 向量是在編碼裝置的 D3D11 上算的；軟體編碼走記憶體擷取，沒有那個裝置
    const auto *const encoder = chosen_encoder.load();
    return encoder != &software;
#elif defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
    if (!platf::flat_mv_vk::available()) {
      return false;
    }
  #if !defined(__FreeBSD__)
    // NvFBC 的影像只在 CUDA 裡，Vulkan 估計器讀不到
    const auto *const encoder = chosen_encoder.load();
    if (encoder && platf::stream_capture_is_nvfbc(encoder->platform_formats->dev_type)) {
      return false;
    }
  #endif
    return true;
#else
    return false;
#endif
  }

  int active_av1_mode;
  bool last_encoder_probe_supported_ref_frames_invalidation = false;
  std::array<bool, 3> last_encoder_probe_supported_yuv444_for_codec = {};
  bool last_encoder_probe_supported_vr_intra_refresh = false;
  // Linux 平面探測真的用原生 CUDA NVENC 驗過且 GPU 支援 RFI 時才宣告 RFI
  static bool flat_nvenc_probe_rfi = false;
  // §FLAT-NVENC-444：最近一次桌面探測裡，各 codec 的 4:4:4 是否真的走原生、GPU 是否回報支援
  static std::array<bool, 3> flat_nvenc_probe_yuv444_native = {};
  static std::array<bool, 3> flat_nvenc_probe_yuv444_gpu = {};

  // M1b S1-09（§C.6 第 5 點）：上一次探測的來源（-1 = 還沒探測過）。桌面與 VR 的探測結果不能互相沿用。
  static int last_probe_capture_source = -1;
  // validate_encoder 的 VR 形狀驗證結果（只在 capture_source == 1 時有意義；validate_encoder 每次重設）
  static bool encoder_vr_shape_ok = false;
  // §PROBE-CACHE-2D：validate_encoder（桌面）最後一次驗的是哪個編碼器、它用的 display 在哪張卡、輸出是不是 HDR。
  // probe_encoders 選中的一定是最後一個驗過的編碼器，比對 encoder_probe_for 再取用（防呆）。
  static const void *encoder_probe_for = nullptr;
  static std::string encoder_probe_adapter;
  static bool encoder_probe_hdr = false;
  // §PROBE-CACHE-2D：行程裡第一次 probe_encoders 是 main.cpp 的啟動探測
  static bool probe_encoders_called = false;

  namespace {
    /// §C.6 第 6 點：桌面探測狀態快照（VR 探測前存、VR 探測結束或 VR session 結束時還原）
    struct desktop_probe_snapshot_t {
      encoder_t *chosen = nullptr;
      int hevc_mode = 0;
      int av1_mode = 0;
      bool ref_frames_invalidation = false;
      std::array<bool, 3> yuv444 = {};
      bool vr_intra_refresh = false;
      int capture_source = -1;
      struct caps_t {
        encoder_t *enc;
        std::bitset<encoder_t::MAX_FLAGS> h264, hevc, av1;
      };
      std::vector<caps_t> caps;
    };

    // 並行（§C.6 第 7 點）：VR 探測需要 session_count()==0，VR 與 selftest 期間其他 launch 一律 503，
    // 桌面探測不會與 VR 探測並行；這把鎖只保護快照本身的存取。
    std::mutex desktop_probe_snapshot_mtx;
    std::optional<desktop_probe_snapshot_t> desktop_probe_snapshot;
    // §REVIEW-1111：這份快照已經交給一場 VR session（之後由它結束時還原）
    bool desktop_probe_snapshot_handed_off = false;

    /// 把探測會改的那組全域抄成一份快照。桌面狀態的存檔與 §VR-PROBE-CACHE 共用這一對函式，新增欄位時兩邊不會漏。
    desktop_probe_snapshot_t capture_probe_globals() {
      desktop_probe_snapshot_t s;
      s.chosen = chosen_encoder;
      s.hevc_mode = active_hevc_mode;
      s.av1_mode = active_av1_mode;
      s.ref_frames_invalidation = last_encoder_probe_supported_ref_frames_invalidation;
      s.yuv444 = last_encoder_probe_supported_yuv444_for_codec;
      s.vr_intra_refresh = last_encoder_probe_supported_vr_intra_refresh;
      s.capture_source = last_probe_capture_source;
      for (auto *e : encoders) {
        s.caps.push_back({e, e->h264.capabilities, e->hevc.capabilities, e->av1.capabilities});
      }
      return s;
    }

    /// capture_probe_globals() 的反向：把快照寫回那組全域
    void apply_probe_globals(const desktop_probe_snapshot_t &s) {
      chosen_encoder = s.chosen;
      active_hevc_mode = s.hevc_mode;
      active_av1_mode = s.av1_mode;
      last_encoder_probe_supported_ref_frames_invalidation = s.ref_frames_invalidation;
      last_encoder_probe_supported_yuv444_for_codec = s.yuv444;
      last_encoder_probe_supported_vr_intra_refresh = s.vr_intra_refresh;
      last_probe_capture_source = s.capture_source;
      for (const auto &c : s.caps) {
        c.enc->h264.capabilities = c.h264;
        c.enc->hevc.capabilities = c.hevc;
        c.enc->av1.capabilities = c.av1;
      }
    }
  }  // namespace

  bool yuv444_offered(std::size_t codec) {
    if (codec >= last_encoder_probe_supported_yuv444_for_codec.size() || !last_encoder_probe_supported_yuv444_for_codec[codec]) {
      return false;
    }
#if defined(__linux__) && !defined(__FreeBSD__)
    // §FLAT-NVENC-444：探測用 KMS 擷取實體螢幕，KDE 上真的串流時卻改用 KWin 虛擬螢幕（PipeWire）。合成器跑在內顯時那條
    // 只給記憶體影像、原生 4:4:4 用不了，照探測結果宣告的話 client 一要就整場開不起來。每次宣告時才問，因為 KWin 可能在探測之後才起來
    if (chosen_encoder == &nvenc && !platf::stream_capture_allows_cuda_yuv444()) {
      return false;
    }
#endif
    return true;
  }

  void mark_desktop_probe_handed_off() {
    std::lock_guard lk {desktop_probe_snapshot_mtx};
    if (desktop_probe_snapshot) {
      desktop_probe_snapshot_handed_off = true;
    }
  }

  void save_desktop_probe_state() {
    std::lock_guard lk {desktop_probe_snapshot_mtx};
    if (desktop_probe_snapshot && desktop_probe_snapshot_handed_off) {
      // §REVIEW-1111：交出去的那場 VR launch 一直沒有建立 session（client 沒連上來、預約過期），所以沒有人還原。
      // VR 探測的前提是沒有 session 在跑，走到這裡就代表那份快照是孤兒；留著的話，這一場結束時會把「兩場之前」的
      // 桌面探測結果蓋回去。丟掉，照現在的狀態重新存（現在若還是 VR 探測的結果，還原後桌面下一次會自己重探）。
      BOOST_LOG(info) << "[VIPLE-VR-ENC] dropping a stale desktop probe snapshot (its VR launch never started a session)"sv;
      desktop_probe_snapshot.reset();
      desktop_probe_snapshot_handed_off = false;
    }
    if (desktop_probe_snapshot) {
      return;  // 巢狀：保留第一份（最外層的桌面狀態）
    }
    auto s = capture_probe_globals();
    desktop_probe_snapshot = std::move(s);
    BOOST_LOG(debug) << "[VIPLE-VR-ENC] desktop probe state saved (source="sv << s.capture_source << ')';
  }

  void restore_desktop_probe_state() {
    std::lock_guard lk {desktop_probe_snapshot_mtx};
    if (!desktop_probe_snapshot) {
      return;
    }
    const auto &s = *desktop_probe_snapshot;
    apply_probe_globals(s);
    BOOST_LOG(info) << "[VIPLE-VR-ENC] desktop probe state restored (source="sv << s.capture_source
                    << " encoder="sv << (s.chosen ? s.chosen->name : "none"sv) << ')';
    desktop_probe_snapshot.reset();
    desktop_probe_snapshot_handed_off = false;
  }

  // ── §VR-PROBE-CACHE：VR 形狀探測結果的行程內快取 ─────────────────────────────────
  // 每次 VR /launch、/resume 都重跑整套探測（H.264、HEVC、HEVC 10-bit、VR 形狀各建一次編碼器、各編一張），擋在
  // SteamVR 啟動之前約半秒。同一張卡、同一個形狀的結果在行程內幾乎不會變：把探測完成當下的那組全域存下來，
  // 命中時套回去，只留 VR 形狀那一次真的開編碼器（編碼器被佔滿之類的狀況 /launch 當下就要知道，不能整個跳過）。
  // 作廢的時機：顯示卡／驅動的列舉變了、命中後的那一次驗證失敗、串流時編碼器建不起來。
  namespace {
    struct vr_probe_cache_key_t {
      int packed_w = 0;
      int packed_h = 0;
      int hz = 0;
      unsigned codec_mask = 0;
      int ir_frames = 0;
      uint32_t luid_low = 0;  ///< display_vr_t 建 device 用的那張卡（session config 的 LUID）
      int32_t luid_high = 0;
      std::string adapter;  ///< Linux：編碼器會開在哪個 CUDA 裝置（platf::vr_probe_adapter_identity）；Windows 留空，用上面的 LUID
      std::string gpus;  ///< Linux：全部顯示卡與核心驅動版本；Windows 留空，另外問 vr_probe_gpu_changed()
      std::string encoder;  ///< config::video.encoder：指定的編碼器不同，選到的結果就不同
      int hevc_mode = 0;  ///< config::video.hevc_mode
      int av1_mode = 0;  ///< config::video.av1_mode

      bool operator==(const vr_probe_cache_key_t &) const = default;
    };

    struct vr_probe_cache_entry_t {
      vr_probe_cache_key_t key;
      desktop_probe_snapshot_t state;  ///< 探測成功結束當下的那組全域
      int full_ms = 0;  ///< §LAUNCH-FAST：存的那一次完整探測花了多久（log 估算省了多少）
    };

    constexpr size_t k_vr_probe_cache_max = 8;  // 形狀＝每眼尺寸×更新率×分塊，一台 host 實際只會有幾種
    // HTTP 執行緒（探測）與編碼執行緒（編碼器建不起來時作廢）都會碰
    std::mutex vr_probe_cache_mtx;
    std::vector<vr_probe_cache_entry_t> vr_probe_cache;

    /// 這次探測的快取鍵；回 nullopt＝不查也不存
    std::optional<vr_probe_cache_key_t> vr_probe_cache_key(const vr_probe_shape_t &shape) {
#if defined(_WIN32) && VIPLE_VR_BRIDGE_HAS_ABI
      // 還沒有 session config（服務啟動後的第一場）時 display_vr_t 是臨時挑一張卡，結果不綁在哪一張卡上，不快取
      // §LAUNCH-FAST（12-13）：session config 在 /launch 之後才由編排器設、session 結束就清掉，所以正常的 /launch 這裡
      // 幾乎都沒有（12-13 的 Frame 量測四場全是「no session adapter yet」，快取從來沒用到）。這時 display_vr_t::init 用的是
      // 快取選卡（vr_pick_adapter_luid_cached，同一套規則），鍵也用它選到的那張卡，兩邊一定是同一張。
      auto luid = ::vr::bridge::session_config_luid();
      if (!luid || luid->is_zero()) {
        uint32_t low = 0;
        int32_t high = 0;
        if (!platf::vr_probe_pick_luid(low, high) || (low == 0 && high == 0)) {
          return std::nullopt;
        }
        luid = ::vr::bridge::luid_t {low, high};
      }
#elif !defined(__linux__)
      return std::nullopt;  // 沒有 VR 擷取的平台
#endif
      vr_probe_cache_key_t k;
      k.packed_w = shape.packed_w;
      k.packed_h = shape.packed_h;
      k.hz = shape.hz;
      k.codec_mask = shape.codec_mask;
      k.ir_frames = shape.ir_frames;
#if defined(_WIN32) && VIPLE_VR_BRIDGE_HAS_ABI
      k.luid_low = luid->low;
      k.luid_high = luid->high;
#elif defined(__linux__)
      // §REVIEW-1224 P9-4：Linux 原本沒有鍵，每次 /launch 都完整探測一次（約 0.5 秒）。卡沒有 LUID，改用身分字串當鍵；
      // 說不出來就不快取。用的是 display 開編碼器時同一套選卡規則，兩邊一定是同一張
      if (!platf::vr_probe_adapter_identity(0, 0, k.adapter, k.gpus)) {
        return std::nullopt;
      }
#endif
      k.encoder = config::video.encoder;
      k.hevc_mode = config::video.hevc_mode;
      k.av1_mode = config::video.av1_mode;
      return k;
    }

    // ── §VR-PROBE-STORE（§LAUNCH-FAST 第 1 項）：同一份結果寫成檔案，服務重啟後第一場也能沿用 ──────────────
    // 鍵、壞檔與過期的規則在 vr/vr_probe_store.h（純函式、有單元測試）。命中後照樣要用 VR 形狀真的開一次編碼器。
    namespace ps = ::vr::probe_store;
    constexpr int64_t k_vr_probe_store_max_age_s = 14 * 24 * 3600;  ///< 鍵已含驅動版本與 server 版號；再加一個上限，兩週一定重探一次
    constexpr size_t k_vr_probe_store_max = 8;
    // 以下都由 vr_probe_cache_mtx 保護
    bool vr_probe_store_loaded = false;
    std::vector<ps::entry_t> vr_probe_store;

    std::filesystem::path vr_probe_store_path() {
      return platf::appdata() / "vr_probe_cache.txt";
    }

    /// 設定檔的內容（任何設定改過，落地的結果都不用）。看內容、不看修改時間：網頁上什麼都沒改就按儲存，不該讓下一場重新探測
    std::string vr_probe_config_stamp() {
      std::ifstream f {std::filesystem::path {config::sunshine.config_file}, std::ios::binary};
      if (!f) {
        return {};
      }
      const std::string content {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
      return f.bad() ? std::string {} : ps::content_stamp(content);
    }

    /// 落地用的鍵；回 nullopt＝這張卡問不到身分，不查也不存
    std::optional<ps::key_t> vr_probe_store_key(const vr_probe_cache_key_t &k) {
      ps::key_t s;
#if defined(__linux__)
      s.adapter = k.adapter;  // 組行程內的鍵時已經問過，同一份
      s.gpus = k.gpus;
#else
      if (!platf::vr_probe_adapter_identity(k.luid_low, k.luid_high, s.adapter, s.gpus)) {
        return std::nullopt;
      }
#endif
      s.adapter = ps::sanitize(s.adapter);
      s.gpus = ps::sanitize(s.gpus);
      s.packed_w = k.packed_w;
      s.packed_h = k.packed_h;
      s.hz = k.hz;
      s.codec_mask = k.codec_mask;
      s.ir_frames = k.ir_frames;
      // 版號＋commit＋這個檔的編譯時間：同版號的開發建置（--no-bump）編碼器清單或旗標可能不同，一樣作廢
      s.server = ps::sanitize(std::string {PROJECT_VERSION} + " " + PROJECT_VERSION_COMMIT + " " + __DATE__ + " " + __TIME__);
      s.encoder = ps::sanitize(k.encoder);
      s.hevc_mode = k.hevc_mode;
      s.av1_mode = k.av1_mode;
      s.adapter_name = ps::sanitize(config::video.adapter_name);
      s.config = vr_probe_config_stamp();
      return s;
    }

    ps::state_t vr_probe_state_to_store(const desktop_probe_snapshot_t &d) {
      ps::state_t s;
      s.chosen = d.chosen ? std::string {d.chosen->name} : std::string {};
      s.hevc_mode = d.hevc_mode;
      s.av1_mode = d.av1_mode;
      s.ref_frames_invalidation = d.ref_frames_invalidation;
      for (int i = 0; i < 3; ++i) {
        s.yuv444[i] = d.yuv444[i];
      }
      s.vr_intra_refresh = d.vr_intra_refresh;
      s.capture_source = d.capture_source;
      for (const auto &c : d.caps) {
        s.caps.push_back({std::string {c.enc->name}, c.h264.to_string(), c.hevc.to_string(), c.av1.to_string()});
      }
      return s;
    }

    /// 反向：名稱對回這一版的編碼器。編碼器清單和存的時候不一樣（多了、少了、改名）就不用
    std::optional<desktop_probe_snapshot_t> vr_probe_state_from_store(const ps::state_t &s) {
      desktop_probe_snapshot_t d;
      if (s.caps.size() != encoders.size()) {
        return std::nullopt;
      }
      for (auto *e : encoders) {
        const ps::caps_t *found = nullptr;
        for (const auto &c : s.caps) {
          if (c.encoder == e->name) {
            found = &c;
            break;
          }
        }
        if (!found || !ps::bits_ok(found->h264, encoder_t::MAX_FLAGS) || !ps::bits_ok(found->hevc, encoder_t::MAX_FLAGS) || !ps::bits_ok(found->av1, encoder_t::MAX_FLAGS)) {
          return std::nullopt;
        }
        d.caps.push_back({e, std::bitset<encoder_t::MAX_FLAGS>(found->h264), std::bitset<encoder_t::MAX_FLAGS>(found->hevc), std::bitset<encoder_t::MAX_FLAGS>(found->av1)});
        if (s.chosen == e->name) {
          d.chosen = e;
        }
      }
      if (!d.chosen) {
        return std::nullopt;
      }
      d.hevc_mode = s.hevc_mode;
      d.av1_mode = s.av1_mode;
      d.ref_frames_invalidation = s.ref_frames_invalidation;
      for (int i = 0; i < 3; ++i) {
        d.yuv444[i] = s.yuv444[i];
      }
      d.vr_intra_refresh = s.vr_intra_refresh;
      d.capture_source = s.capture_source;
      return d;
    }

    /// 第一次用時讀檔（呼叫端持有 vr_probe_cache_mtx）。讀不到、格式不對就當作空的
    void vr_probe_store_load_locked() {
      if (vr_probe_store_loaded) {
        return;
      }
      vr_probe_store_loaded = true;
      std::ifstream in(vr_probe_store_path(), std::ios::binary);
      if (!in) {
        return;
      }
      std::stringstream ss;
      ss << in.rdbuf();
      auto parsed = ps::parse(ss.str(), encoder_t::MAX_FLAGS);
      if (!parsed) {
        BOOST_LOG(warning) << "[VIPLE-LAUNCH-FAST] vr probe store unreadable or from another format; ignoring it"sv;
        return;
      }
      vr_probe_store = std::move(*parsed);
      BOOST_LOG(info) << "[VIPLE-LAUNCH-FAST] vr probe store loaded entries="sv << vr_probe_store.size();
    }

    /// 寫回檔案（呼叫端持有 vr_probe_cache_mtx）：先寫暫存檔再換名，寫到一半斷電也不會留下半個檔
    void vr_probe_store_save_locked() {
      const auto path = vr_probe_store_path();
      std::error_code ec;
      if (vr_probe_store.empty()) {
        std::filesystem::remove(path, ec);
        return;
      }
      auto tmp = path;
      tmp += ".tmp";
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << ps::serialize(vr_probe_store);
        if (!out) {
          BOOST_LOG(warning) << "[VIPLE-LAUNCH-FAST] vr probe store: could not write "sv << tmp.string();
          out.close();
          std::filesystem::remove(tmp, ec);
          return;
        }
      }
      std::filesystem::rename(tmp, path, ec);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-LAUNCH-FAST] vr probe store: could not replace "sv << path.string() << ": "sv << utf_utils::errmsg(ec);
        std::filesystem::remove(tmp, ec);
      }
    }

    /// 整個快取作廢（任何執行緒）
    void vr_probe_cache_invalidate(std::string_view why) {
      size_t dropped = 0;
      {
        std::lock_guard lk {vr_probe_cache_mtx};
        dropped = vr_probe_cache.size();
        vr_probe_cache.clear();
        // §VR-PROBE-STORE：串流時編碼器建不起來＝存的結果不可信，落地檔也一起清（下一場完整探測後重寫）
        vr_probe_store_load_locked();
        dropped += vr_probe_store.size();
        vr_probe_store.clear();
        vr_probe_store_save_locked();
      }
      if (dropped) {
        BOOST_LOG(info) << "[VIPLE-VR-ENC] probe cache cleared ("sv << why << ", entries="sv << dropped << ')';
      }
    }

    // ── §PROBE-CACHE-2D：2D（桌面）探測結果的行程內快取（規則與理由見 video_probe_cache_2d.h）──────────────
    // 每個擷取來源留一筆（上限見 pc2d::k_max_entries；Windows 只留最後一次成功的完整探測）。HTTP 執行緒（探測）與編碼執行緒（編碼器建不起來時作廢）都會碰。
    namespace pc2d = ::video::probe_cache_2d;
    struct desktop_probe_cache_entry_t {
      pc2d::key_t key;
      desktop_probe_snapshot_t state;  ///< 完整探測成功結束當下的那組全域（capture_source=0）
      int full_ms = 0;  ///< 那一次完整探測花了多久（log 估算省了多少）
    };
    std::mutex desktop_probe_cache_mtx;
    pc2d::entries_t<desktop_probe_cache_entry_t> desktop_probe_cache;
    // §REVIEW-1214 PROBE-DOWNGRADE：同一把鍵看過的最佳結果（持 desktop_probe_cache_mtx；作廢快取時不清，見 video_probe_cache_2d.h）
    pc2d::entries_t<pc2d::best_t> desktop_probe_best;

    /// 作廢（任何執行緒）
    void desktop_probe_cache_invalidate(std::string_view why) {
      bool dropped = false;
      {
        std::lock_guard lk {desktop_probe_cache_mtx};
        dropped = desktop_probe_cache.size() > 0;
        desktop_probe_cache.clear();
      }
      if (dropped) {
        BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] cleared ("sv << why << ')';
      }
    }

    /// 目前的編碼相關設定（adapter／hdr 由 display 填）
    pc2d::key_t desktop_probe_config_key() {
      pc2d::key_t k;
      k.encoder = config::video.encoder;
      k.hevc_mode = config::video.hevc_mode;
      k.av1_mode = config::video.av1_mode;
      k.adapter_name = config::video.adapter_name;
      k.output_name = config::video.output_name;
      return k;
    }

    /// 系統開機多久（秒）。steady_clock 在 Windows（QPC）與 Linux（CLOCK_MONOTONIC）都是從開機起算
    int64_t system_uptime_s() {
      return (int64_t) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
  }  // namespace

  namespace {
    /**
     * @brief §LAUNCH-WARM：探測編碼器用過的顯示卡裝置，先握到這一場的擷取開好。
     * @details /launch 探測完到擷取執行緒開擷取大約隔 0.25 秒。這中間行程裡沒有別的裝置活著的話，NVIDIA 會把驅動整個卸掉，
     *          開擷取時再載入一次（約 0.2 秒）。client 沒有接著連上來時，過一會兒自己放掉：筆電的獨顯照樣能休眠。
     */
    class launch_device_hold_t {
    public:
      void hold(std::shared_ptr<void> devices) {
        if (!devices) {
          return;
        }
        std::uint64_t gen;
        {
          std::lock_guard lk {mtx_};
          devices_.swap(devices);
          gen = ++gen_;
        }
        task_pool.pushDelayed([this, gen]() {
          release_if(gen);
        },
                              std::chrono::milliseconds {k_max_hold});
      }

#ifdef _WIN32
      /// 這次 /launch 不必重新探測，沒有裝置可以留：在背景先建一個，跟回應 client、RTSP 交握同時進行
      void warm_in_background() {
        {
          std::lock_guard lk {mtx_};
          if (devices_ || warming_) {
            return;
          }
          warming_ = true;
        }
        std::thread([this]() {
          platf::set_thread_name("video::warm_gpu");
          auto devices = platf::warm_capture_device();
          {
            std::lock_guard lk {mtx_};
            warming_ = false;
          }
          hold(std::move(devices));
        }).detach();  // 只碰不解構的 launch_devices()
      }
#endif

      /// 擷取開好了（或不需要了）
      void release() {
        std::shared_ptr<void> old;  // 解構在鎖外
        std::lock_guard lk {mtx_};
        old.swap(devices_);
      }

      /// log 用：0＝沒有、1＝已經握著、2＝背景正在建
      [[nodiscard]] int state() {
        std::lock_guard lk {mtx_};
        return devices_ ? 1 : warming_ ? 2 : 0;
      }

    private:
      static constexpr auto k_max_hold = 10s;

      void release_if(std::uint64_t gen) {
        std::shared_ptr<void> old;
        std::lock_guard lk {mtx_};
        if (gen == gen_) {
          old.swap(devices_);
        }
      }

      std::mutex mtx_;
      std::shared_ptr<void> devices_;
      std::uint64_t gen_ = 0;
      bool warming_ = false;
    };

    /// 故意不解構：行程結束時不要在靜態解構階段才去放 D3D11 裝置
    launch_device_hold_t &launch_devices() {
      static auto *const hold = new launch_device_hold_t;
      return *hold;
    }
  }  // namespace

  void reset_display(std::shared_ptr<platf::display_t> &disp, const platf::mem_type_e &type, const std::string &display_name, const config_t &config) {
    // We try this twice, in case we still get an error on reinitialization
    for (int x = 0; x < 2; ++x) {
      disp.reset();
      disp = platf::display(type, display_name, config);
      if (disp) {
        break;
      }

      // The capture code depends on us to sleep between failures
      std::this_thread::sleep_for(200ms);
    }
  }

  /**
   * @brief Update the list of display names before or during a stream.
   * @details This will attempt to keep `current_display_index` pointing at the same display.
   * @param dev_type The encoder device type used for display lookup.
   * @param display_names The list of display names to repopulate.
   * @param current_display_index The current display index or -1 if not yet known.
   */
  void refresh_displays(platf::mem_type_e dev_type, std::vector<std::string> &display_names, int &current_display_index) {
    // It is possible that the output name may be empty even if it wasn't before (device disconnected) or vice-versa
    const auto output_name {display_device::map_output_name(config::video.output_name)};
    std::string current_display_name;

    // If we have a current display index, let's start with that
    if (current_display_index >= 0 && current_display_index < display_names.size()) {
      current_display_name = display_names.at(current_display_index);
    }

    // Refresh the display names
    auto old_display_names = std::move(display_names);
    display_names = platf::display_names(dev_type);

    // If we now have no displays, let's put the old display array back and fail
    if (display_names.empty() && !old_display_names.empty()) {
      BOOST_LOG(error) << "No displays were found after reenumeration!"sv;
      display_names = std::move(old_display_names);
      return;
    } else if (display_names.empty()) {
      display_names.emplace_back(output_name);
    }

    // We now have a new display name list, so reset the index back to 0
    current_display_index = 0;

    // If we had a name previously, let's try to find it in the new list
    if (!current_display_name.empty()) {
      for (int x = 0; x < display_names.size(); ++x) {
        if (display_names[x] == current_display_name) {
          current_display_index = x;
          return;
        }
      }

      // The old display was removed, so we'll start back at the first display again
      BOOST_LOG(warning) << "Previous active display ["sv << current_display_name << "] is no longer present"sv;
    }

    // VipleStream §K.dd.select: 上游只在「之前沒有選定顯示器」時才回頭找設定的
    // output_name。一旦先前選定的顯示器消失（display-device 的 ensure_only_display
    // 每場串流都會改拓樸），就永遠停在 index 0，再也回不到使用者指定的顯示器。
    // 改成兩條路徑最後都試一次 output_name。
    //
    // 位置很重要：必須在上面「命中 current_display_name 就 return」之後，否則會蓋掉
    // 使用者剛用 Ctrl+Alt+Shift+F* 手動切換的選擇（input.cpp 的 switch_display 事件）。
    // output_name 為空時此迴圈等同 no-op：真實後端不會產出空的顯示器名稱，
    // 唯一例外是上面「兩份清單都空」時自己塞進去的那一筆，
    // 而該情況 index 本來就是 0 → 未設定 output_name 時行為完全不變。
    for (int x = 0; x < display_names.size(); ++x) {
      if (display_names[x] == output_name) {
        current_display_index = x;
        return;
      }
    }

    // VipleStream §K.dd.select: 走到這裡 = 使用者指定的顯示器沒被選上，而上游在這條
    // 路徑上任何 log level 都完全不出聲。實測因此花了數小時才定位到抓錯螢幕
    // （60Hz 的 HDMI 誘騙器被當成目標，client 要 180fps 卻永遠拿不到）。
    if (config::video.output_name.empty()) {
      return;  // 使用者沒指定，index 0 是正常預設，不是錯誤
    }

    // xdg-portal 後端的清單恆為單一 sentinel，該後端根本不吃 display_name，
    // 任何非空 output_name 都會在每次 reinit 誤報。用字串比對排除即可，不需要 #ifdef：
    // Windows 的 \\.\DISPLAYn 與 macOS 的 CGDirectDisplayID 十進位不可能產生這個名字。
    constexpr auto portal_sentinel {"org.freedesktop.portal.Desktop"sv};
    if (display_names.size() == 1 && display_names.front() == portal_sentinel) {
      return;
    }

    // 節流：reinit 迴圈在 reset_display 失敗時每 ~400ms 會重呼叫本函式，拓樸持續抖動
    // 時會洗版。記住上次警告過的「設定 + 映射結果 + 清單」狀態，沒變就不重印；
    // 清單一變就重印（那正是想知道的時機）。
    // thread_local 而非 static：captureThread 與 captureThreadSync 是兩條獨立執行緒，
    // 免掉 std::string 的 data race；capture thread 在最後一個 client 離線時銷毀，
    // 狀態自然歸零 → 每場串流的 log 至少會帶到一次診斷。
    // unit separator (0x1f) 不可能出現在顯示器名稱裡，避免拼接歧義。
    // §TLS-EXIT（2026-12-09）：原本是 static thread_local std::string，MinGW 上執行緒結束時 use-after-free，
    // 改用 util::thread_scratch（見 src/thread_scratch.h）
    struct refresh_displays_warn_tag;
    auto &last_warned_state = util::thread_scratch<std::string, refresh_displays_warn_tag>();
    std::string warned_state {config::video.output_name};
    warned_state += '\x1f';
    warned_state += output_name;
    for (const auto &name : display_names) {
      warned_state += '\x1f';
      warned_state += name;
    }
    if (warned_state == last_warned_state) {
      return;
    }
    last_warned_state = warned_state;

    std::string available;
    for (const auto &name : display_names) {
      if (!available.empty()) {
        available += ", ";
      }
      available += name;
    }

    if (output_name.empty()) {
      // raw 有設但映射後為空：Windows 的 device-id GUID 對不到實體顯示器
      // （顯示器沒開／GUID 過期／虛擬顯示器驅動沒起來）。
      BOOST_LOG(warning) << "[VIPLE-DD] §K.dd.select: configured output_name '"sv
                         << config::video.output_name
                         << "' could not be resolved to an active display -- capturing '"sv
                         << display_names[current_display_index]
                         << "' instead (available: "sv << available
                         << "). Check that the monitor is connected and powered on, or that "
                            "your virtual display driver is running."sv;
    } else {
      BOOST_LOG(warning) << "[VIPLE-DD] §K.dd.select: configured display '"sv << output_name
                         << "' is not among the capturable displays ("sv << available
                         << ") -- capturing '"sv << display_names[current_display_index]
                         << "' instead, so the client-requested refresh rate may be unreachable. "
                            "Set output_name to one of the listed names, or enable "
                            "dd_configuration_option so the target display is activated."sv;
    }
  }

  /**
   * @brief M1b S1-08（§C.5）：擷取執行緒建 display 時用哪個 ctx 的設定。
   * @details 預設回 front().config（舊行為）；只有最新加入的 ctx 的 captureSource 與 front 不同時，
   *          改回最新 ctx 的 config——前一個桌面 session 的擷取執行緒還沒完全結束時接上 VR ctx，
   *          要強制重建成 display_vr_t，不能拿到桌面畫面（反之亦然）。
   */
  const config_t &display_config_for(const std::vector<capture_ctx_t> &capture_ctxs) {
    const auto &front = capture_ctxs.front().config;  // 與舊版相同的前提：呼叫時至少有一個 ctx
    const auto &newest = capture_ctxs.back().config;
    if (newest.captureSource != front.captureSource) {
      BOOST_LOG(info) << "[VIPLE-VR-CAP] capture ctx mixed sources; using newest (source="sv << newest.captureSource << ')';
      return newest;
    }
    return front;
  }

  // §REVIEW-1127 video #8：還沒結束的 NVENC 非同步拆除執行緒數（卡在驅動裡的會一直算在內），印在 log 方便判讀
  static std::atomic<int> pending_async_teardowns {0};

  void captureThread(
    std::shared_ptr<safe::queue_t<capture_ctx_t>> capture_ctx_queue,
    sync_util::sync_t<std::weak_ptr<platf::display_t>> &display_wp,
    safe::signal_t &reinit_event,
    const encoder_t &encoder
  ) {
    std::vector<capture_ctx_t> capture_ctxs;

    auto fg = util::fail_guard([&]() {
      capture_ctx_queue->stop();

      // Stop all sessions listening to this thread
      for (auto &capture_ctx : capture_ctxs) {
        capture_ctx.images->stop();
      }
      for (auto &capture_ctx : capture_ctx_queue->unsafe()) {
        capture_ctx.images->stop();
      }
    });

    auto switch_display_event = mail::man->event<int>(mail::switch_display);

    // Wait for the initial capture context or a request to stop the queue
    auto initial_capture_ctx = capture_ctx_queue->pop();
    if (!initial_capture_ctx) {
      return;
    }
    capture_ctxs.emplace_back(std::move(*initial_capture_ctx));

#ifdef __linux__
    // §CAP-HEAL：匯入失敗時重建擷取的次數與「改成讀回記憶體」都只算這一條擷取執行緒的
    platf::cap_heal::with_state([](auto &s) {
      s.begin(platf::import_diag::ok_count(), platf::import_diag::fail_count());
    });
#endif

    // Get all the monitor names now, rather than at boot, to
    // get the most up-to-date list available monitors
    std::vector<std::string> display_names;
    int display_p = -1;
    // M1b S1-08（§C.5）：VR 擷取不列舉桌面顯示器（display_vr_t 依 adapter 規則選 adapter，不碰 output）
    // §REVIEW-1215 R024：palvr（captureSource=2）的 display_palvr_t 同樣依 palvr bridge 的 adapter 建 device、
    // 不讀 display_name（display_base.cpp／display_palvr.cpp 的契約），所以和 =1 一樣不列舉桌面輸出。
    int disp_source = capture_ctxs.front().config.captureSource;
    std::shared_ptr<platf::display_t> disp;
    // §REVIEW-1224 P11-1：列舉與開擷取共用同一張卡的裝置（原本各建各的，NVIDIA 每次約 0.2 秒），開好就放掉
    const auto open_t0 = std::chrono::steady_clock::now();
    const int launch_warm = launch_devices().state();
    std::optional<platf::capture_device_scope_t> open_devices {std::in_place};
    if (disp_source == 1 || disp_source == 2) {
      disp = platf::display(encoder.platform_formats->dev_type, "", capture_ctxs.front().config);
    } else {
      refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);
      disp = platf::display(encoder.platform_formats->dev_type, display_names[display_p], capture_ctxs.front().config);
    }
    if (!disp) {
      return;
    }
    display_wp = disp;
    BOOST_LOG(info) << "[VIPLE-CAP-OPEN] capture opened ms="sv
                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - open_t0).count()
                    << " source="sv << disp_source << " devices created="sv << open_devices->created() << " reused="sv << open_devices->reused()
                    << " warm="sv << launch_warm;
    open_devices.reset();
    launch_devices().release();  // display 自己握著裝置了

    // M1b S1-08（§C.3）：VR 影像 3456×1728×4 ≈ 23.9 MB，池子上限降到 6（省 ~140 MB VRAM）。
    // 執行緒啟動時決定，之後不變：前一個桌面擷取執行緒還在時接上的 VR ctx 仍是 12 張（ops-m16）。
    // §REVIEW-1215 R024：palvr（=2）暫維持 12 張（不影響正確性，只是多餘 VRAM；高負載下 6 張是否夠用需實機確認，先不動）。
    const int capture_buffer_size = disp_source == 1 ? 6 : 12;
    std::list<std::shared_ptr<platf::img_t>> imgs(capture_buffer_size);

    std::vector<std::optional<std::chrono::steady_clock::time_point>> imgs_used_timestamps;
    const std::chrono::seconds trim_timeot = 3s;
    auto trim_imgs = [&]() {
      // count allocated and used within current pool
      size_t allocated_count = 0;
      size_t used_count = 0;
      for (const auto &img : imgs) {
        if (img) {
          allocated_count += 1;
          if (img.use_count() > 1) {
            used_count += 1;
          }
        }
      }

      // remember the timestamp of currently used count
      const auto now = std::chrono::steady_clock::now();
      if (imgs_used_timestamps.size() <= used_count) {
        imgs_used_timestamps.resize(used_count + 1);
      }
      imgs_used_timestamps[used_count] = now;

      // decide whether to trim allocated unused above the currently used count
      // based on last used timestamp and universal timeout
      size_t trim_target = used_count;
      for (size_t i = used_count; i < imgs_used_timestamps.size(); i++) {
        if (imgs_used_timestamps[i] && now - *imgs_used_timestamps[i] < trim_timeot) {
          trim_target = i;
        }
      }

      // trim allocated unused above the newly decided trim target
      if (allocated_count > trim_target) {
        size_t to_trim = allocated_count - trim_target;
        // prioritize trimming least recently used
        for (auto it = imgs.rbegin(); it != imgs.rend(); it++) {
          auto &img = *it;
          if (img && img.use_count() == 1) {
            img.reset();
            to_trim -= 1;
            if (to_trim == 0) {
              break;
            }
          }
        }
        // forget timestamps that no longer relevant
        imgs_used_timestamps.resize(trim_target + 1);
      }
    };

    auto pull_free_image_callback = [&](std::shared_ptr<platf::img_t> &img_out) -> bool {
      img_out.reset();
      while (capture_ctx_queue->running()) {
        // pick first allocated but unused
        for (auto it = imgs.begin(); it != imgs.end(); it++) {
          if (*it && it->use_count() == 1) {
            img_out = *it;
            if (it != imgs.begin()) {
              // move image to the front of the list to prioritize its reusal
              imgs.splice(imgs.begin(), imgs, it);

            }
            break;
          }
        }
        // otherwise pick first unallocated
        if (!img_out) {
          for (auto it = imgs.begin(); it != imgs.end(); it++) {
            if (!*it) {
              // allocate image
              *it = disp->alloc_img();
              img_out = *it;
              if (it != imgs.begin()) {
                // move image to the front of the list to prioritize its reusal
                imgs.splice(imgs.begin(), imgs, it);
  
              }
              break;
            }
          }
        }
        if (img_out) {
          // trim allocated but unused portion of the pool based on timeouts
          trim_imgs();
          img_out->frame_timestamp.reset();
          img_out->vr.reset();  // §VR（M1b S1-03）：回收的影像不可帶著上一幀的 VR metadata
          return true;
        } else {
          // sleep and retry if image pool is full
          // §ENC-PACE：MinGW 的 sleep_for(1ms) 實際睡 15.6 ms（host 實測），編碼器稍微落後時擷取會漏好幾幀；
          // Windows 走原生 Sleep（platf::short_sleep；串流期間 1.1 ms）
          platf::short_sleep(1ms);
        }
      }
      return false;
    };

    // Capture takes place on this thread
    platf::set_thread_name("video::capture");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    // §REVIEW-1127 video #2：最近 10 秒內被轉成 reinit 的擷取錯誤時刻
    std::vector<std::chrono::steady_clock::time_point> recent_capture_errors;

    while (capture_ctx_queue->running()) {
      bool artificial_reinit = false;

      auto push_captured_image_callback = [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) -> bool {
        KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
          if (!capture_ctx->images->running()) {
            capture_ctx = capture_ctxs.erase(capture_ctx);

            continue;
          }

          if (frame_captured) {
            capture_ctx->images->raise(img);
          }

          ++capture_ctx;
        })

        if (!capture_ctx_queue->running()) {
          return false;
        }

        while (capture_ctx_queue->peek()) {
          // §REVIEW-1213 M16：peek 與 pop 之間別的執行緒可以 stop() 佇列（end_capture_async），pop 會回空的 optional；
          // 原本直接解參考＝讀未初始化的 capture_ctx_t。佇列停了就是整條擷取要結束，照上面 running() 的處理收掉。
          auto next_ctx = capture_ctx_queue->pop();
          if (!next_ctx) {
            return false;
          }
          capture_ctxs.emplace_back(std::move(*next_ctx));
          // M1b S1-08（§C.5）：新 ctx 的來源與目前 display 不同 → 重建 display（桌面↔VR）
          if (capture_ctxs.back().config.captureSource != disp_source) {
            artificial_reinit = true;
          }
        }
        if (artificial_reinit) {
          return false;
        }

        // M1b S1-08（§C.5）：VR 忽略 switch_display（Ctrl+Alt+Shift+F* 切換的是桌面顯示器）
        // §REVIEW-1215 R024：palvr（=2）也不截桌面 output，桌面切換事件不該讓它重建 display。
        if (disp_source != 1 && disp_source != 2 && switch_display_event->peek()) {
          artificial_reinit = true;
          return false;
        }

        return true;
      };

      auto status = disp->capture(push_captured_image_callback, pull_free_image_callback, &display_cursor);

      if (artificial_reinit && status != platf::capture_e::error) {
        status = platf::capture_e::reinit;

        artificial_reinit = false;
      }

      // §REVIEW-1127 video #2：桌面擷取的 capture_e::error（GetFramePointerShape、staging 貼圖、Map 等在
      // DEVICE_REMOVED／TDR 時失敗）原本直接結束整條擷取＝串流斷線。改成有上限的 reinit：10 秒內前兩次當 reinit
      // （重建 display 與編碼器、client 看到一次 IDR），第三次才照舊結束。VR（display_vr_t）不套用：它的 error
      // 包含刻意的停止（NETBENCH 片段解碼放棄），且 VR display 重建失敗時重建迴圈會無限重試，行為照舊。
      // §REVIEW-1215 R024：palvr（=2）的 capture_e::error 只代表裝置／資源失敗，不是刻意停止，仍套用這裡的
      // 有限次 reinit 重試；只有 display_vr_t（=1）排除。
      if (status == platf::capture_e::error && disp_source != 1) {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(recent_capture_errors, [&](const auto &t) {
          return now - t > 10s;
        });
        if (recent_capture_errors.size() < 2) {
          recent_capture_errors.push_back(now);
          BOOST_LOG(warning) << "[VIPLE-CAP-ERR] capture failed; reinitializing the display ("sv << recent_capture_errors.size() << "/2 in 10 s)"sv;
          status = platf::capture_e::reinit;
        } else {
          BOOST_LOG(error) << "[VIPLE-CAP-ERR] capture failed 3 times within 10 s; ending capture"sv;
        }
      }

      switch (status) {
        case platf::capture_e::reinit:
          {
            reinit_event.raise(true);

            // Some classes of images contain references to the display --> display won't delete unless img is deleted
            for (auto &img : imgs) {
              img.reset();
            }

            // display_wp is modified in this thread only
            // Wait for the other shared_ptr's of display to be destroyed.
            // New displays will only be created in this thread.
            // §REVIEW-1127 video N1／#4／#8：NVENC 非同步拆除執行緒卡在驅動裡時會永遠握著 display（session →
            // encode device → base.display），原本這裡沒有任何退出條件：之後所有 session 黑畫面，最後
            // end_capture_async 的 join() 也跟著卡死。佇列停止就直接離開；等太久就放棄等待、照常進下面的重建迴圈
            // （舊物件留給卡住的執行緒；DDA 拒絕第二個 duplication 時重建迴圈本來就會一直重試）。
            // 逾時取 10 秒：正常持有者（編碼執行緒）看到 reinit_event 後一幀內放手、最久卡在 async 事件 2.1 秒，
            // 超過 10 秒還握著的只會是掛在驅動裡、不會再取用影像的執行緒。
            const auto reinit_wait_started = std::chrono::steady_clock::now();
            bool reinit_wait_warned = false;
            while (display_wp->use_count() != 1) {
              if (!capture_ctx_queue->running()) {
                return;  // §REVIEW-1127 video N1：所有 session 都結束了，讓 join() 能完成
              }
              const auto reinit_waited = std::chrono::steady_clock::now() - reinit_wait_started;
              if (!reinit_wait_warned && reinit_waited >= 3s) {
                reinit_wait_warned = true;
                BOOST_LOG(warning) << "[VIPLE-REINIT-WAIT] display still referenced after 3 s (use_count="sv << display_wp->use_count()
                                   << ", pending async teardowns="sv << pending_async_teardowns.load() << ')';
              }
              if (reinit_waited >= 10s) {
                BOOST_LOG(error) << "[VIPLE-REINIT-WAIT] giving up waiting for the old display (use_count="sv << display_wp->use_count()
                                 << ", pending async teardowns="sv << pending_async_teardowns.load() << "); recreating it anyway"sv;
                break;
              }
              // Free images that weren't consumed by the encoders. These can reference the display and prevent
              // the ref count from reaching 1. We do this here rather than on the encoder thread to avoid race
              // conditions where the encoding loop might free a good frame after reinitializing if we capture
              // a new frame here before the encoder has finished reinitializing.
              KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
                if (!capture_ctx->images->running()) {
                  capture_ctx = capture_ctxs.erase(capture_ctx);
                  continue;
                }

                // §REVIEW-1215 R024：peek() 回傳後鎖已放開，編碼執行緒可能在這之間把最後一張影像取走；
                // 無參數 pop() 會阻塞等待下一次 raise()，但擷取執行緒是唯一 producer，等不到就死結。
                // 改用 pop(0ms) 非阻塞取出，peek() 先擋住 MinGW 上空佇列 pop(0ms) 多睡一個計時週期的問題。
                while (capture_ctx->images->peek()) {
                  if (!capture_ctx->images->pop(0ms)) {
                    break;
                  }
                }

                ++capture_ctx;
              });

              std::this_thread::sleep_for(20ms);
            }

            // Release the display before reenumerating displays, since some capture backends
            // only support a single display session per device/application.
            // §REVIEW-1224 P11-1：複製先放掉，裝置留到新的 display 開好。原本這一刻行程裡沒有任何裝置，NVIDIA 要把驅動
            // 整個重新載入（約 0.2 秒），改解析度、跳 UAC 時畫面就多停這麼久。
            const auto reopen_t0 = std::chrono::steady_clock::now();
            std::shared_ptr<void> old_device;
            if (disp_source == 0) {
              old_device = platf::release_display_keep_device(disp);
            }
            const bool old_device_kept = static_cast<bool>(old_device);
            int reopen_tries = 0;

            while (capture_ctx_queue->running()) {
              disp.reset();

              // 一直開不起來（沒有輸出、螢幕關著）：不要一直握著顯示卡
              if (old_device && std::chrono::steady_clock::now() - reopen_t0 > 3s) {
                old_device.reset();
              }

              // §REVIEW-1103：上面等 display 參照釋放時會 erase 掉已停止的 ctx；reinit 剛好碰上最後一個
              // client 離開時 capture_ctxs 會是空的，display_config_for 對空 vector 取 front() 是 UB。
              // 先收佇列裡新來的 ctx；還是空的就等下一個 client（佇列停止＝整條擷取結束）。
              while (capture_ctx_queue->peek()) {
                // §REVIEW-1213 M16：同上，peek 之後佇列可能被停掉，pop 回空就結束整條擷取
                auto queued_ctx = capture_ctx_queue->pop();
                if (!queued_ctx) {
                  return;
                }
                capture_ctxs.emplace_back(std::move(*queued_ctx));
              }
              if (capture_ctxs.empty()) {
                old_device.reset();  // 不知道要等多久
                auto next_ctx = capture_ctx_queue->pop();
                if (!next_ctx) {
                  return;
                }
                capture_ctxs.emplace_back(std::move(*next_ctx));
              }

              // M1b S1-08（§C.5）：與舊版同樣以 capture_ctxs 的設定建 display（舊版固定用 front()）
              const auto &cfg = display_config_for(capture_ctxs);
              disp_source = cfg.captureSource;
              ++reopen_tries;
              const platf::capture_device_scope_t open_devices;  // 每試一次重來：上一次失敗的裝置不要再拿來用

              if (disp_source == 1 || disp_source == 2) {
                // VR／palvr：不列舉桌面、不處理 switch_display（display 自己依 adapter 規則建 device）
                // §REVIEW-1215 R024：palvr 的 display_palvr_t 忽略 display_name，同 =1 不碰桌面 output。
                reset_display(disp, encoder.platform_formats->dev_type, "", cfg);
              } else {
                // Refresh display names since a display removal might have caused the reinitialization
                refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);

                // Process any pending display switch with the new list of displays
                if (switch_display_event->peek()) {
                  display_p = std::clamp(*switch_display_event->pop(), 0, (int) display_names.size() - 1);
                }

                // reset_display() will sleep between retries
                reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], cfg);
              }
              if (disp) {
                const auto now = std::chrono::steady_clock::now();
                const auto ms_since = [now](std::chrono::steady_clock::time_point from) {
                  return std::chrono::duration_cast<std::chrono::milliseconds>(now - from).count();
                };
                BOOST_LOG(info) << "[VIPLE-CAP-OPEN] capture reopened ms="sv << ms_since(reopen_t0) << " waitMs="sv << ms_since(reinit_wait_started) - ms_since(reopen_t0)
                                << " tries="sv << reopen_tries << " keptOld="sv << (old_device_kept ? 1 : 0) << " source="sv << disp_source
                                << " devices created="sv << open_devices.created() << " reused="sv << open_devices.reused();
                break;
              }
            }
            old_device.reset();
            if (!disp) {
              return;
            }

            display_wp = disp;

            reinit_event.reset();
            continue;
          }
        case platf::capture_e::error:
        case platf::capture_e::ok:
        case platf::capture_e::timeout:
        case platf::capture_e::interrupted:
          return;
        default:
          BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
          return;
      }
    }
  }

  int encode_avcodec(int64_t frame_nr, avcodec_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp, const vr_frame_meta_t *vr_meta) {
    // §HOST-STALL：只有真的收到對應 frame_nr 的封包才透過 publish_encode 標記已發布；
    // EAGAIN 或輸出幀號不合而提早返回時要留給 encode_run 補發布（不能一開始就先標已發布）。
    auto &frame = session.device->frame;
    frame->pts = frame_nr;

    auto &ctx = session.avcodec_ctx;

    auto &sps = session.sps;
    auto &vps = session.vps;

    const auto enc_start = std::chrono::steady_clock::now();
    // §VR-MV-AFTER-SEND：若 send_frame 失敗、receive EAGAIN 或出錯提前返回，也要收掉已 dispatch 的向量工作
    bool vr_mv_finished = false;
    auto vr_mv_guard = util::fail_guard([&]() {
      if (!vr_mv_finished) {
        session.vr_mv_finish_job(nullptr);
      }
    });
    session.own_key_frame = false;
    // send the frame to the encoder
    auto ret = avcodec_send_frame(ctx.get(), frame);
    if (ret < 0) {
      session.failed = true;
      char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
      BOOST_LOG(error) << "Could not send a frame for encoding: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, ret);

      return -1;
    }

    while (ret >= 0) {
      std::unique_ptr<packet_raw_avcodec> packet = std::move(session.spare_packet);
      if (!packet) {
        packet = std::make_unique<packet_raw_avcodec>();
      }
      if (!packet || !packet->av_packet) {
        return -1;
      }
      auto av_packet = packet.get()->av_packet;

      ret = avcodec_receive_packet(ctx.get(), av_packet);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        session.spare_packet = std::move(packet);
        return 0;
      } else if (ret < 0) {
        session.failed = true;
        return ret;
      }
      const auto enc_end = std::chrono::steady_clock::now();
      // §HOST-STALL：spare_packet 會重複使用；先清掉上一張留下的時間點，對不到 frame_nr 時
      // 也不可以把前一張的 present／ready／convert／encode 當成這一張的帶到廣播端
      packet->frame_timestamp.reset();
      packet->ready_timestamp.reset();
      packet->convert_end_timestamp.reset();
      packet->encode_start.reset();
      packet->encode_end.reset();

      if (av_packet->flags & AV_PKT_FLAG_KEY) {
        session.last_encode.key_frame = true;
        session.last_idr_bytes = av_packet->size > 0 ? (std::size_t) av_packet->size : 0;
        session.own_key_frame = !(frame->flags & AV_FRAME_FLAG_KEY);
        BOOST_LOG(debug) << "Frame "sv << frame_nr << ": IDR Keyframe (AV_FRAME_FLAG_KEY)"sv;
      }

      if ((frame->flags & AV_FRAME_FLAG_KEY) && !(av_packet->flags & AV_PKT_FLAG_KEY)) {
        BOOST_LOG(error) << "Encoder did not produce IDR frame when requested!"sv;
      }

      if (session.inject) {
        if (session.inject == 1) {
          auto h264 = cbs::make_sps_h264(ctx.get(), av_packet);

          sps = std::move(h264.sps);
        } else {
          auto hevc = cbs::make_sps_hevc(ctx.get(), av_packet);

          sps = std::move(hevc.sps);
          vps = std::move(hevc.vps);

          session.replacements.emplace_back(
            std::string_view((char *) std::begin(vps.old), vps.old.size()),
            std::string_view((char *) std::begin(vps._new), vps._new.size())
          );
        }

        session.inject = 0;

        session.replacements.emplace_back(
          std::string_view((char *) std::begin(sps.old), sps.old.size()),
          std::string_view((char *) std::begin(sps._new), sps._new.size())
        );

        // §REVIEW-1103：把替換內容複製成一份獨立、可共同持有的集合交給 packet
        struct replacement_store_t {
          std::vector<std::string> bytes;
          std::vector<packet_raw_t::replace_t> list;
        };
        auto store = std::make_shared<replacement_store_t>();
        store->bytes.reserve(session.replacements.size() * 2);  // 先保留：之後不再搬移，string_view 才不會失效
        for (const auto &r : session.replacements) {
          store->bytes.emplace_back(r.old);
          store->bytes.emplace_back(r._new);
        }
        for (std::size_t i = 0; i + 1 < store->bytes.size(); i += 2) {
          store->list.emplace_back(std::string_view(store->bytes[i]), std::string_view(store->bytes[i + 1]));
        }
        session.replacements_shared = std::shared_ptr<const std::vector<packet_raw_t::replace_t>>(store, &store->list);
      }

      std::shared_ptr<vr_game_mv_job_t> vr_mv_job;
      bool vr_mv_this_pkt = false;
      const bool host_stall_match = av_packet && av_packet->pts == frame_nr;
      if (host_stall_match) {
        packet->frame_timestamp = frame_timestamp;
        // §VIPLE-VR-LAT10：記錄編碼起訖時間
        packet->encode_start = enc_start;
        packet->encode_end = enc_end;
        // §HOST-STALL：擷取／轉色時間點也跟著封包走，環狀紀錄被覆寫時後備仍有完整資料
        // §VR：metadata 跟著 frame_timestamp 一樣只掛在這一幀自己的 packet 上
        if (vr_meta) {
          packet->vr_meta = *vr_meta;
        }
        // §FLAT-FRUC-SRV：這一張的向量。§FLAT-MV-OVERLAP：AVCodec 不提前取——編碼器都設 async_depth＝1，
        // avcodec_send_frame 返回前 FFmpeg 就先 receive 一次，這一張通常已編完，send 與 receive 之間沒有空檔可以藏；
        // 另外 Windows 的 AMF／QuickSync 可能在別的執行緒用同一個 D3D11 context。仍經過 stash 只為了 10 秒行把它記成 after_encode
        if (session.device && session.device->flat_mv_codec >= 0) {
          if (auto nal = session.flat_mv_stash.take_for(*session.device, frame_nr)) {
            session.last_encode.flat_mv = true;
            packet->flat_mv = std::move(nal);
          }
        }
        // §VR-MV-AFTER-SEND：先掛 pending 工作，影像送出之後再收尾（影像不等向量）
        if (!vr_mv_finished) {
          vr_mv_this_pkt = true;
          if (vr_meta && packet->vr_meta.valid && (packet->vr_meta.flags & VIPLE_VR_FF_REPEATED) == 0 &&
              (!packet->vr_meta.game_mv || config::vr.fruc_srv == config::vr_t::fruc_srv_e::force_image)) {
            if (auto job = session.vr_mv_begin_job()) {
              vr_mv_job = job;
              packet->vr_meta.game_mv = std::move(job);
              packet->vr_meta.game_mv_meta.k_step = 1;
              packet->vr_meta.game_mv_meta.gain_q10 = 1024;
              packet->vr_meta.game_mv_meta.repeat_marker = false;
            }
          }
        }
      }

      packet->replacements = session.replacements_shared;
      if (session.keep_param_sets && !packet->replacements && (av_packet->flags & AV_PKT_FLAG_KEY)) {
        auto swaps = session.param_sets.on_idr({(const char *) av_packet->data, (std::size_t) av_packet->size}, ctx->codec_id == AV_CODEC_ID_HEVC);
        if (!swaps.empty()) {
          // 跟上面的 replacements 一樣：位元組與 string_view 一起由 packet 持有
          struct swap_store_t {
            std::vector<param_set_keep::swap_t> bytes;
            std::vector<packet_raw_t::replace_t> list;
          };
          auto store = std::make_shared<swap_store_t>();
          store->bytes = std::move(swaps);
          for (const auto &[from, to] : store->bytes) {
            store->list.emplace_back(std::string_view(from), std::string_view(to));
          }
          BOOST_LOG(info) << "[VIPLE-ABR] linux: IDR f=" << frame_nr << " keeps the session's first parameter sets (" << store->list.size()
                          << " NAL differed only in HRD bitrate)";
          packet->replacements = std::shared_ptr<const std::vector<packet_raw_t::replace_t>>(store, &store->list);
        }
      }
      packet->channel_data = channel_data;
      // §HOST-STALL：在封包喚醒廣播執行緒之前把這一張的編碼端時間點發布出去（只發對到 frame_nr 的輸出）
      if (host_stall_match) {
        host_stall::fill_packet_stage_times(*packet, host_stall::current_encode);
        host_stall::publish_encode(host_stall::current_encode, frame_nr, host_stall::to_ns(enc_start), host_stall::to_ns(enc_end));
      }
      packets->raise(std::move(packet));
      if (vr_mv_this_pkt) {
        vr_mv_finished = true;
        session.vr_mv_finish_job(vr_mv_job);
      }
    }

    return 0;
  }

  int encode_nvenc(int64_t frame_nr, nvenc_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp, const vr_frame_meta_t *vr_meta) {
    // §HOST-STALL：輸出幀號對得上才發布；對不上時留給 encode_run 補發布
    const auto enc_start = std::chrono::steady_clock::now();
    auto encoded_frame = session.encode_frame(frame_nr);
    const auto enc_end = std::chrono::steady_clock::now();
    if (encoded_frame.data.empty()) {
      // §VR-MV-AFTER-SEND：編碼失敗時仍要把已 dispatch 的收掉或清掉 staged，不可留到下一張
      session.vr_mv_finish_job(nullptr);
      BOOST_LOG(error) << "NvENC returned empty packet";
      return -1;
    }

    if (frame_nr != encoded_frame.frame_index) {
      BOOST_LOG(error) << "NvENC frame index mismatch " << frame_nr << " " << encoded_frame.frame_index;
    }
    // §HOST-STALL：輸出幀號跟這一張對得上才有對應的擷取／轉色時間點
    const bool host_stall_match = frame_nr == encoded_frame.frame_index;

    session.last_encode.key_frame = encoded_frame.idr;
    if (encoded_frame.idr) {
      session.last_idr_bytes = encoded_frame.data.size();
    }

    // VipleStream §QLOG: IDR 診斷 log（v1.5.218 §Q-IDR-INIT-FIX 的驗證手段，
    // 保留供日後診斷 IDR 風暴/畫質震盪）。只記 IDR frame：頻率異常
    // （例如週期性 EMIT）即代表有非法 IDR 觸發源，搭配 IDR-REQ/IDR-EMIT/
    // IDR-SUPPRESS 行可定位來源。
    if (encoded_frame.idr) {
      // §VR-AV1-IDR-QUALITY：加上平均 QP（AV1 是 qindex），恢復 IDR 的畫質才比得出前後
      BOOST_LOG(info) << "[VIPLE-QLOG] f=" << frame_nr
        << " sz=" << encoded_frame.data.size() << " IDR"
        << (encoded_frame.avg_qp >= 0 ? std::format(" qp={}", encoded_frame.avg_qp) : std::string());
    }

    auto packet = std::make_unique<packet_raw_generic>(std::move(encoded_frame.data), encoded_frame.frame_index, encoded_frame.idr);
    packet->channel_data = channel_data;
    packet->after_ref_frame_invalidation = encoded_frame.after_ref_frame_invalidation;
    packet->frame_timestamp = frame_timestamp;
    // §VIPLE-VR-LAT10：記錄編碼起訖時間
    packet->encode_start = enc_start;
    packet->encode_end = enc_end;
    if (vr_meta) {
      packet->vr_meta = *vr_meta;
    }
    // §FLAT-FRUC-SRV：這一張的向量（§FLAT-MV-OVERLAP：通常在 NVENC 編碼期間就取好了）
    if (auto nal = session.flat_mv_take_for(frame_nr)) {
      session.last_encode.flat_mv = true;
      packet->flat_mv = std::move(nal);
    }
#if defined(__linux__) && !defined(__FreeBSD__)
    platf::flat_nvenc::log_native_path(session.get_nvenc_device());
#endif
    // §VR-MV-AFTER-SEND：先掛 pending 工作，影像送出之後再收尾（影像不等向量）
    std::shared_ptr<vr_game_mv_job_t> vr_mv_job;
    if (vr_meta && packet->vr_meta.valid && (packet->vr_meta.flags & VIPLE_VR_FF_REPEATED) == 0 &&
        (!packet->vr_meta.game_mv || config::vr.fruc_srv == config::vr_t::fruc_srv_e::force_image)) {
      if (auto job = session.vr_mv_begin_job()) {
        vr_mv_job = job;
        packet->vr_meta.game_mv = std::move(job);
        packet->vr_meta.game_mv_meta.k_step = 1;
        packet->vr_meta.game_mv_meta.gain_q10 = 1024;
        packet->vr_meta.game_mv_meta.repeat_marker = false;
      }
    }
    // §HOST-STALL：在封包喚醒廣播執行緒之前把這一張的編碼端時間點發布出去（輸出幀號對得上才發）
    if (host_stall_match) {
      host_stall::fill_packet_stage_times(*packet, host_stall::current_encode);
      host_stall::publish_encode(host_stall::current_encode, frame_nr, host_stall::to_ns(enc_start), host_stall::to_ns(enc_end));
    }
    packets->raise(std::move(packet));
    session.vr_mv_finish_job(vr_mv_job);

    return 0;
  }

  /**
   * @param vr_meta VipleStream 2.0 §VR：這一幀的 VR metadata；一般 session 傳 nullptr。
   */
  int encode(int64_t frame_nr, encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp, const vr_frame_meta_t *vr_meta = nullptr) {
#if defined(VIPLE_VR_CUDA_DISPLAY)
    if (const int linux_vr = platf::linux_vr::encode_if_ours(frame_nr, session, packets, channel_data, frame_timestamp, vr_meta); linux_vr != 1) {
      return linux_vr;
    }
#endif
    if (auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(&session)) {
      return encode_avcodec(frame_nr, *avcodec_session, packets, channel_data, frame_timestamp, vr_meta);
    } else if (auto nvenc_session = dynamic_cast<nvenc_encode_session_t *>(&session)) {
      return encode_nvenc(frame_nr, *nvenc_session, packets, channel_data, frame_timestamp, vr_meta);
    } else if (auto pyro_session = dynamic_cast<pyrowave::pyrowave_encode_session_t *>(&session)) {
      return pyrowave::encode_pyrowave(frame_nr, *pyro_session, packets, channel_data, frame_timestamp, vr_meta);
    }

    return -1;
  }

  std::unique_ptr<avcodec_encode_session_t> make_avcodec_encode_session(
    platf::display_t *disp,
    const encoder_t &encoder,
    const config_t &config,
    int width,
    int height,
    std::unique_ptr<platf::avcodec_encode_device_t> encode_device
  ) {
    auto platform_formats = dynamic_cast<const encoder_platform_formats_avcodec *>(encoder.platform_formats.get());
    if (!platform_formats) {
      return nullptr;
    }

    bool hardware = platform_formats->avcodec_base_dev_type != AV_HWDEVICE_TYPE_NONE;

    auto &video_format = encoder.codec_from_config(config);
    if (!video_format[encoder_t::PASSED] || !disp->is_codec_supported(video_format.name, config)) {
      // §LOGDROP-1127：探測（4:4:4／HDR／AV1 test）走到這裡是「不支援」，不是錯誤
      BOOST_LOG(info) << "probe: " << encoder.name << ": "sv << video_format.name << " mode not supported"sv;
      return nullptr;
    }

    if (config.dynamicRange && !video_format[encoder_t::DYNAMIC_RANGE]) {
      BOOST_LOG(info) << "probe: " << video_format.name << ": dynamic range (HDR) not supported"sv;
      return nullptr;
    }

    if (config.chromaSamplingType == 1 && !video_format[encoder_t::YUV444]) {
      BOOST_LOG(info) << "probe: " << video_format.name << ": YUV 4:4:4 not supported"sv;
      return nullptr;
    }

    auto codec = avcodec_find_encoder_by_name(video_format.name.c_str());
    if (!codec) {
      BOOST_LOG(error) << "Couldn't open ["sv << video_format.name << ']';

      return nullptr;
    }

    auto colorspace = encode_device->colorspace;
    auto sw_fmt = (colorspace.bit_depth == 8 && config.chromaSamplingType == 0)  ? platform_formats->avcodec_pix_fmt_8bit :
                  (colorspace.bit_depth == 8 && config.chromaSamplingType == 1)  ? platform_formats->avcodec_pix_fmt_yuv444_8bit :
                  (colorspace.bit_depth == 10 && config.chromaSamplingType == 0) ? platform_formats->avcodec_pix_fmt_10bit :
                  (colorspace.bit_depth == 10 && config.chromaSamplingType == 1) ? platform_formats->avcodec_pix_fmt_yuv444_10bit :
                                                                                   AV_PIX_FMT_NONE;

    // Allow up to 1 retry to apply the set of fallback options.
    //
    // Note: If we later end up needing multiple sets of
    // fallback options, we may need to allow more retries
    // to try applying each set.
    avcodec_ctx_t ctx;
    // §SF-PARAMSETS-AVC：明確的 level／tier 被驅動拒絕過一次，就不再固定（下面 avcodec_open2 失敗時設）
    bool level_pin_refused = false;
    for (int retries = 0; retries < 2; retries++) {
      ctx.reset(avcodec_alloc_context3(codec));
      // §REVIEW-1215 R024：OOM 時 avcodec_alloc_context3 會回 nullptr，原本直接解參考而崩潰。
      if (!ctx) {
        BOOST_LOG(error) << "Couldn't allocate AVCodecContext for ["sv << video_format.name << ']';
        return nullptr;
      }
      ctx->width = config.width;
      ctx->height = config.height;
      ctx->time_base = AVRational {1, config.framerate};
      ctx->framerate = AVRational {config.framerate, 1};
      if (config.framerateX100 > 0) {
        AVRational fps = video::framerateX100_to_rational(config.framerateX100);
        ctx->framerate = fps;
        ctx->time_base = AVRational {fps.den, fps.num};
      }

      switch (config.videoFormat) {
        case 0:
          // 10-bit h264 encoding is not supported by our streaming protocol
          assert(!config.dynamicRange);
          ctx->profile = (config.chromaSamplingType == 1) ? AV_PROFILE_H264_HIGH_444_PREDICTIVE : AV_PROFILE_H264_HIGH;
          break;

        case 1:
          if (config.chromaSamplingType == 1) {
            // HEVC uses the same RExt profile for both 8 and 10 bit YUV 4:4:4 encoding
            ctx->profile = AV_PROFILE_HEVC_REXT;
          } else {
            ctx->profile = config.dynamicRange ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN;
          }
          break;

        case 2:
          // AV1 supports both 8 and 10 bit encoding with the same Main profile
          // but YUV 4:4:4 sampling requires High profile
          ctx->profile = (config.chromaSamplingType == 1) ? AV_PROFILE_AV1_HIGH : AV_PROFILE_AV1_MAIN;
          break;
      }

      // B-frames delay decoder output, so never use them
      ctx->max_b_frames = 0;

      // Use an infinite GOP length since I-frames are generated on demand
      // Exception: encoders with FIXED_GOP_SIZE flag don't support on-demand IDR
      if (encoder.flags & FIXED_GOP_SIZE) {
        // Fixed GOP for encoders that don't support on-demand IDR (e.g. Media Foundation)
        ctx->gop_size = 60;   // VipleStream: ~1s at 60 FPS — faster IDR recovery on lossy networks
        ctx->keyint_min = 60;
      } else {
        ctx->gop_size = encoder.flags & LIMITED_GOP_SIZE ?
                          std::numeric_limits<std::int16_t>::max() :
                          std::numeric_limits<int>::max();
        ctx->keyint_min = std::numeric_limits<int>::max();
      }

      // Some client decoders have limits on the number of reference frames
      if (config.numRefFrames) {
        if (video_format[encoder_t::REF_FRAMES_RESTRICT]) {
          ctx->refs = config.numRefFrames;
        } else {
          BOOST_LOG(warning) << "Client requested reference frame limit, but encoder doesn't support it!"sv;
        }
      }

      // We forcefully reset the flags to avoid clash on reuse of AVCodecContext
      ctx->flags = 0;
      ctx->flags |= AV_CODEC_FLAG_CLOSED_GOP | AV_CODEC_FLAG_LOW_DELAY;

      ctx->flags2 |= AV_CODEC_FLAG2_FAST;

      auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);

      ctx->color_range = avcodec_colorspace.range;
      ctx->color_primaries = avcodec_colorspace.primaries;
      ctx->color_trc = avcodec_colorspace.transfer_function;
      ctx->colorspace = avcodec_colorspace.matrix;

      // Used by cbs::make_sps_hevc
      ctx->sw_pix_fmt = sw_fmt;

      if (hardware) {
        avcodec_buffer_t encoding_stream_context;

        ctx->pix_fmt = platform_formats->avcodec_dev_pix_fmt;

        // Create the base hwdevice context
        auto buf_or_error = platform_formats->init_avcodec_hardware_input_buffer(encode_device.get());
        if (buf_or_error.has_right()) {
          return nullptr;
        }
        encoding_stream_context = std::move(buf_or_error.left());

        // If this encoder requires derivation from the base, derive the desired type
        if (platform_formats->avcodec_derived_dev_type != AV_HWDEVICE_TYPE_NONE) {
          avcodec_buffer_t derived_context;

          // Allow the hwdevice to prepare for this type of context to be derived
          if (encode_device->prepare_to_derive_context(platform_formats->avcodec_derived_dev_type)) {
            return nullptr;
          }

#ifdef _WIN32
          // §QSV-OLD-DRIVER：Intel 的舊驅動過不了 FFmpeg 的裝置比對，要自己開工作階段
          auto err = platform_formats->avcodec_derived_dev_type == AV_HWDEVICE_TYPE_QSV ?
                       platf::qsv::derive_device(&derived_context, encoding_stream_context.get()) :
                       av_hwdevice_ctx_create_derived(&derived_context, platform_formats->avcodec_derived_dev_type, encoding_stream_context.get(), 0);
#else
          auto err = av_hwdevice_ctx_create_derived(&derived_context, platform_formats->avcodec_derived_dev_type, encoding_stream_context.get(), 0);
#endif
          if (err) {
            char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
            BOOST_LOG(error) << "Failed to derive device context: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, err);

            return nullptr;
          }

          encoding_stream_context = std::move(derived_context);
        }

        // Initialize avcodec hardware frames
        {
          avcodec_buffer_t frame_ref {av_hwframe_ctx_alloc(encoding_stream_context.get())};
          if (!frame_ref) {
            return nullptr;
          }

          auto frame_ctx = (AVHWFramesContext *) frame_ref->data;
          frame_ctx->format = ctx->pix_fmt;
          frame_ctx->sw_format = sw_fmt;
          frame_ctx->height = ctx->height;
          frame_ctx->width = ctx->width;
          frame_ctx->initial_pool_size = 0;

          // Allow the hwdevice to modify hwframe context parameters
          encode_device->init_hwframes(frame_ctx);

          if (auto err = av_hwframe_ctx_init(frame_ref.get()); err < 0) {
            return nullptr;
          }

          ctx->hw_frames_ctx = av_buffer_ref(frame_ref.get());
        }

        ctx->slices = config.slicesPerFrame;
      } else /* software */ {
        ctx->pix_fmt = sw_fmt;

        // Clients will request for the fewest slices per frame to get the
        // most efficient encode, but we may want to provide more slices than
        // requested to ensure we have enough parallelism for good performance.
        ctx->slices = std::max(config.slicesPerFrame, config::video.min_threads);
      }

      if (encoder.flags & SINGLE_SLICE_ONLY) {
        ctx->slices = 1;
      }

      ctx->thread_type = FF_THREAD_SLICE;
      ctx->thread_count = ctx->slices;

      AVDictionary *options {nullptr};
      auto handle_option = [&options, &config](const encoder_t::option_t &option) {
        std::visit(
          util::overloaded {
            [&](int v) {
              av_dict_set_int(&options, option.name.c_str(), v, 0);
            },
            [&](int *v) {
              av_dict_set_int(&options, option.name.c_str(), *v, 0);
            },
            [&](std::optional<int> *v) {
              if (*v) {
                av_dict_set_int(&options, option.name.c_str(), **v, 0);
              }
            },
            [&](const std::function<int()> &v) {
              av_dict_set_int(&options, option.name.c_str(), v(), 0);
            },
            [&](const std::string &v) {
              av_dict_set(&options, option.name.c_str(), v.c_str(), 0);
            },
            [&](std::string *v) {
              if (!v->empty()) {
                av_dict_set(&options, option.name.c_str(), v->c_str(), 0);
              }
            },
            [&](const std::function<const std::string(const config_t &cfg)> &v) {
              av_dict_set(&options, option.name.c_str(), v(config).c_str(), 0);
            }
          },
          option.value
        );
      };

      // Apply common options, then format-specific overrides
      for (auto &option : video_format.common_options) {
        handle_option(option);
      }
      for (auto &option : (config.dynamicRange ? video_format.hdr_options : video_format.sdr_options)) {
        handle_option(option);
      }
      if (config.chromaSamplingType == 1) {
        for (auto &option : (config.dynamicRange ? video_format.hdr444_options : video_format.sdr444_options)) {
          handle_option(option);
        }
      }
      if (retries > 0) {
        for (auto &option : video_format.fallback_options) {
          handle_option(option);
        }
      }

      auto bitrate = ((config::video.max_bitrate > 0) ? std::min(config.bitrate, config::video.max_bitrate) : config.bitrate) * 1000;
      BOOST_LOG(info) << "Streaming bitrate is " << bitrate;
      ctx->rc_max_rate = bitrate;
      ctx->bit_rate = bitrate;

      if (encoder.flags & CBR_WITH_VBR) {
        // Ensure rc_max_bitrate != bit_rate to force VBR mode
        ctx->bit_rate--;
      } else {
        ctx->rc_min_rate = bitrate;
      }

      if (encoder.flags & RELAXED_COMPLIANCE) {
        ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
      }

      if (!(encoder.flags & NO_RC_BUF_LIMIT)) {
        if (!hardware && (ctx->slices > 1 || config.videoFormat == 1)) {
          // Use a larger rc_buffer_size for software encoding when slices are enabled,
          // because libx264 can severely degrade quality if the buffer is too small.
          // libx265 encounters this issue more frequently, so always scale the
          // buffer by 1.5x for software HEVC encoding.
          auto divisor = std::max(1, (config.framerate * 10) / 15);
          ctx->rc_buffer_size = bitrate / divisor;
        } else {
          ctx->rc_buffer_size = bitrate / std::max(1, config.framerate);

#ifndef __APPLE__
          if (encoder.name == "nvenc" && config::video.nv_legacy.vbv_percentage_increase > 0) {
            ctx->rc_buffer_size += ctx->rc_buffer_size * config::video.nv_legacy.vbv_percentage_increase / 100;
          }
#endif
        }
      }

      // Allow the encoding device a final opportunity to set/unset or override any options
      encode_device->init_codec_options(ctx.get(), &options);

      // §SF-PARAMSETS-AVC：FFmpeg 的 *_nvenc 每次改碼率都 reset＋IDR，驅動在 reset 時照新碼率重選 level／tier，
      // 參數集（VPS／SPS、AV1 sequence header）就在場次中途改變（理由與算法見 avcodec_level_pin.h）。開啟前照整場
      // 最高碼率明確給 level 與 tier。Windows 的 NVENC 不走這裡（原生 SDK，見 nvenc_base 的 pin_level_for_reconfigure）。
      // 只處理 nvenc。vaapi／vulkan 的參數集只在初始化時產生，就地不會變；但 §ABR-REBUILD 用新碼率重建編碼器時
      // FFmpeg 會照新碼率重選 level，VPS／SPS 可能跟著變（逐位元組比對參數集的 client，例如頭盔的 v4l2m2m，
      // 會丟掉那張 IDR、重建解碼器再要一張，停頓比較久）。還沒處理：要把場次原始碼率另外傳進來才能對它們也固定 level
      // （重建時 config.bitrate 已被 encode_run 開頭覆寫成新碼率，不能直接拿來算）。
      bool level_pinned = false;
      const std::string_view codec_name = video_format.name;
      if (!level_pin_refused && codec_name.ends_with("_nvenc") && !av_dict_get(options, "level", nullptr, 0)) {
        const auto pin_codec = config.videoFormat == 2 ? avcodec_level_pin::codec_e::av1 :
                               config.videoFormat == 1 ? avcodec_level_pin::codec_e::hevc :
                                                         avcodec_level_pin::codec_e::h264;
        const double pin_fps = config.framerateX100 > 0 ? config.framerateX100 / 100.0 : (double) config.framerate;
        // ABR 的上限是 client 要求的碼率（config.bitrate）；max_bitrate 讓起始值較低時仍照上限算，之後往上調也成立
        const int64_t pin_kbps = std::max<int64_t>(config.bitrate, bitrate / 1000);
        const auto pin = avcodec_level_pin::pick(pin_codec, config.width, config.height, pin_fps, pin_kbps, config.chromaSamplingType == 1);
        char pin_name[8];
        avcodec_level_pin::level_name(pin_codec, pin.level, pin_name);
        const char *pin_codec_name = config.videoFormat == 2 ? "AV1" : config.videoFormat == 1 ? "HEVC" : "H.264";
        if (pin.ok) {
          av_dict_set_int(&options, "level", pin.level, 0);
          if (pin_codec != avcodec_level_pin::codec_e::h264) {
            av_dict_set_int(&options, "tier", pin.tier, 0);
          }
          level_pinned = true;
          BOOST_LOG(info) << "[VIPLE-ABR] linux: pinned " << pin_codec_name << ' ' << (pin_codec == avcodec_level_pin::codec_e::av1 ? "seq_level_idx=" : "level_idc=")
                          << pin.level << " (" << pin_name << ')' << (pin_codec != avcodec_level_pin::codec_e::h264 ? (pin.tier ? " tier=high" : " tier=main") : "")
                          << " for mid-stream reconfigure (" << config.width << 'x' << config.height << '@' << pin_fps << ", " << pin_kbps
                          << " kbps, level allows " << pin.max_kbps << " kbps)";
        } else {
          BOOST_LOG(warning) << "[VIPLE-ABR] linux: level not pinned for " << pin_codec_name << ' ' << config.width << 'x' << config.height << '@' << pin_fps << ", "
                             << pin_kbps << " kbps (beyond the level table); parameter sets may change when the bitrate changes";
        }
      }

      if (auto status = avcodec_open2(ctx.get(), codec, &options)) {
        char err_str[AV_ERROR_MAX_STRING_SIZE] {0};

        av_dict_free(&options);

        if (level_pinned) {
          // 帶著明確的 level／tier 開不起來：拿掉再開一次（同一輪，不吃掉 fallback 的那一次），行為回到原本的自動選擇。
          // 啟動探測時顯卡本來就不支援的格式（例如沒有 AV1 編碼的卡）也會走到這裡，所以只是 info；第二次也失敗就照原本的錯誤處理
          level_pin_refused = true;
          BOOST_LOG(info) << "[VIPLE-ABR] linux: level not pinned, [" << video_format.name << "] failed to open with an explicit level/tier ("
                          << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, status) << "); retrying with automatic level";
          retries--;
          continue;
        }

        if (!video_format.fallback_options.empty() && retries == 0) {
          BOOST_LOG(info)
            << "Retrying with fallback configuration options for ["sv << video_format.name << "] after error: "sv
            << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, status);

          continue;
        } else {
          BOOST_LOG(error)
            << "Could not open codec ["sv
            << video_format.name << "]: "sv
            << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, status);

          return nullptr;
        }
      }

      av_dict_free(&options);

      // Successfully opened the codec
      break;
    }

    avcodec_frame_t frame {av_frame_alloc()};
    if (!frame) {
      return nullptr;
    }
    frame->format = ctx->pix_fmt;
    frame->width = ctx->width;
    frame->height = ctx->height;
    frame->color_range = ctx->color_range;
    frame->color_primaries = ctx->color_primaries;
    frame->color_trc = ctx->color_trc;
    frame->colorspace = ctx->colorspace;
    frame->chroma_location = ctx->chroma_sample_location;

    // Attach HDR metadata to the AVFrame
    if (colorspace_is_hdr(colorspace)) {
      SS_HDR_METADATA hdr_metadata;
      if (disp->get_hdr_metadata(hdr_metadata)) {
        // §REVIEW-1215 R024：兩個 side data 配置失敗會回 nullptr，原本直接寫入欄位；失敗時記錯並跳過該段 metadata。
        auto mdm = av_mastering_display_metadata_create_side_data(frame.get());
        if (!mdm) {
          BOOST_LOG(error) << "Couldn't allocate mastering display metadata side data"sv;
        } else {
          mdm->display_primaries[0][0] = av_make_q(hdr_metadata.displayPrimaries[0].x, 50000);
          mdm->display_primaries[0][1] = av_make_q(hdr_metadata.displayPrimaries[0].y, 50000);
          mdm->display_primaries[1][0] = av_make_q(hdr_metadata.displayPrimaries[1].x, 50000);
          mdm->display_primaries[1][1] = av_make_q(hdr_metadata.displayPrimaries[1].y, 50000);
          mdm->display_primaries[2][0] = av_make_q(hdr_metadata.displayPrimaries[2].x, 50000);
          mdm->display_primaries[2][1] = av_make_q(hdr_metadata.displayPrimaries[2].y, 50000);

          mdm->white_point[0] = av_make_q(hdr_metadata.whitePoint.x, 50000);
          mdm->white_point[1] = av_make_q(hdr_metadata.whitePoint.y, 50000);

          mdm->min_luminance = av_make_q(hdr_metadata.minDisplayLuminance, 10000);
          mdm->max_luminance = av_make_q(hdr_metadata.maxDisplayLuminance, 1);

          mdm->has_luminance = hdr_metadata.maxDisplayLuminance != 0 ? 1 : 0;
          mdm->has_primaries = hdr_metadata.displayPrimaries[0].x != 0 ? 1 : 0;

          if (hdr_metadata.maxContentLightLevel != 0 || hdr_metadata.maxFrameAverageLightLevel != 0) {
            auto clm = av_content_light_metadata_create_side_data(frame.get());
            if (!clm) {
              BOOST_LOG(error) << "Couldn't allocate content light metadata side data"sv;
            } else {
              clm->MaxCLL = hdr_metadata.maxContentLightLevel;
              clm->MaxFALL = hdr_metadata.maxFrameAverageLightLevel;
            }
          }
        }
      } else {
        BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      }
    }

    std::unique_ptr<platf::avcodec_encode_device_t> encode_device_final;

    if (!encode_device->data) {
      auto software_encode_device = std::make_unique<avcodec_software_encode_device_t>();

      if (software_encode_device->init(width, height, frame.get(), sw_fmt, hardware)) {
        return nullptr;
      }
      software_encode_device->colorspace = colorspace;
      // 沒有 hwframe 時這個軟體裝置會換掉原本的 encode_device。平面向量的協商結果
      // （codec、格子、fps、裁切）是設在原本那份上的，不複製過去 observe/take 會看到 codec=-1，
      // 畫面有送、向量完全沒算。Windows 的硬體裝置走上面的 else，不會進這裡。
      software_encode_device->flat_mv_codec = encode_device->flat_mv_codec;
      software_encode_device->flat_mv_cell_log2 = encode_device->flat_mv_cell_log2;
      software_encode_device->flat_mv_fps = encode_device->flat_mv_fps;
      software_encode_device->flat_mv_open_fps = encode_device->flat_mv_open_fps;
      // 事件驅動擷取（portal）走軟體編碼備援時也要帶著，不然自動停用又回頭看出幀間隔
      software_encode_device->flat_mv_content_paced = encode_device->flat_mv_content_paced;
      software_encode_device->flat_mv_gpu_integrated = encode_device->flat_mv_gpu_integrated;
      software_encode_device->flat_mv_test_delay_ms = encode_device->flat_mv_test_delay_ms;
      software_encode_device->flat_mv_test_delay_secs = encode_device->flat_mv_test_delay_secs;
      software_encode_device->flat_mv_origin_x = encode_device->flat_mv_origin_x;
      software_encode_device->flat_mv_origin_y = encode_device->flat_mv_origin_y;
      software_encode_device->flat_mv_region_w = encode_device->flat_mv_region_w;
      software_encode_device->flat_mv_region_h = encode_device->flat_mv_region_h;
      // §FLAT-MV-LAYOUT：軟體裝置在 init() 裡一律以 sws 等比置中縮放，不沿用原裝置的值
      // （vulkan 編碼器原本維持 0 是針對直接拉伸的 vk_vram_t，退回軟體上傳時有黑邊）
      software_encode_device->flat_mv_enc_w = frame->width;
      software_encode_device->flat_mv_enc_h = frame->height;
      // §FLAT-MV-HINT-SESSION：選卡只看編碼裝置自己的節點，不複製過去這條路（擷取讀回記憶體、sws 轉換）就沒有提示可用
      software_encode_device->capture_drm_rdev = encode_device->capture_drm_rdev;
      software_encode_device->encoder_drm_rdev = encode_device->encoder_drm_rdev;

      encode_device_final = std::move(software_encode_device);
    } else {
      encode_device_final = std::move(encode_device);
    }

    if (encode_device_final->set_frame(frame.release(), ctx->hw_frames_ctx)) {
      return nullptr;
    }

    encode_device_final->apply_colorspace();

    auto session = std::make_unique<avcodec_encode_session_t>(
      std::move(ctx),
      std::move(encode_device_final),

      // 0 ==> don't inject, 1 ==> inject for h264, 2 ==> inject for hevc
      config.videoFormat <= 1 ? (1 - (int) video_format[encoder_t::VUI_PARAMETERS]) * (1 + config.videoFormat) : 0
    );
    // §SF-PARAMSETS-HRD：level 沒固定成功也可以開——profile／tier／level 不同時 keeper 不會換
    session->keep_param_sets = config.videoFormat <= 1 && std::string_view {video_format.name}.ends_with("_nvenc");

    return session;
  }

  std::unique_ptr<nvenc_encode_session_t> make_nvenc_encode_session(const config_t &client_config, std::unique_ptr<platf::nvenc_encode_device_t> &encode_device) {
    if (!encode_device->init_encoder(client_config, encode_device->colorspace)) {
      return nullptr;
    }

    return std::make_unique<nvenc_encode_session_t>(std::move(encode_device));
  }

  std::unique_ptr<encode_session_t> make_encode_session(platf::display_t *disp, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> encode_device) {
#if defined(VIPLE_VR_CUDA_DISPLAY)
    if (auto linux_vr_session = platf::linux_vr::adopt_session(encode_device)) {
      return linux_vr_session;
    }
#endif
#if defined(__linux__) && !defined(__FreeBSD__)
    // §FLAT-NVENC-444：4:4:4 絕不可落到 FFmpeg 的 4:2:0 裝置
    if (config.chromaSamplingType == 1 && encoder.name == "nvenc"sv && !platf::flat_nvenc::is_native(encode_device.get())) {
      platf::flat_nvenc::log_failed_reason("yuv444-native-required", config.streamCapture);
      return nullptr;
    }
#endif
    // §VR-DUAL-EYE：協商成「一幀兩張影像」時只有原生 NVENC（與上面的 Linux VR 擷取）做得到。其他編碼器會送出一張並排的影像，
    // client 的兩個解碼器都解不了，所以寧可明確失敗
    if (config.vrDualEye && !dynamic_cast<platf::nvenc_encode_device_t *>(encode_device.get())) {
      BOOST_LOG(error) << "[VIPLE-VR-DUAL] two pictures per frame need the NVENC encoder (using "sv << encoder.name << ")"sv;
      return nullptr;
    }
    if (dynamic_cast<platf::avcodec_encode_device_t *>(encode_device.get())) {
      auto avcodec_encode_device = boost::dynamic_pointer_cast<platf::avcodec_encode_device_t>(std::move(encode_device));
      return make_avcodec_encode_session(disp, encoder, config, width, height, std::move(avcodec_encode_device));
    } else if (dynamic_cast<platf::nvenc_encode_device_t *>(encode_device.get())) {
      auto nvenc_encode_device = boost::dynamic_pointer_cast<platf::nvenc_encode_device_t>(std::move(encode_device));
#if defined(__linux__) && !defined(__FreeBSD__)
      // §FLAT-NVENC-444：4:4:4 只走原生，不退回 FFmpeg 的 4:2:0。建不起來交回空值，由 capture_async 既有的重建重試
      // （連續 30 次快速失敗才結束）處理；下一輪仍然只會是原生 4:4:4
      if (config.chromaSamplingType == 1 && encoder.name == "nvenc"sv) {
        return make_nvenc_encode_session(config, nvenc_encode_device);  // 失敗原因由裝置自己印（path=failed）
      }
#endif
      auto session = make_nvenc_encode_session(config, nvenc_encode_device);
      if (!session) {
#if defined(__linux__) && !defined(__FreeBSD__)
        // 原生 CUDA 開不起來時，同一場直接退回 FFmpeg（包裝保留原本的編碼裝置）
        if (platf::flat_nvenc::is_native(nvenc_encode_device.get())) {
          auto legacy = platf::flat_nvenc::take_fallback(nvenc_encode_device.get());
          nvenc_encode_device.reset();
          if (legacy) {
            return make_avcodec_encode_session(disp, encoder, config, width, height, std::move(legacy));
          }
        }
#endif
      }
      return session;
    } else if (config.videoFormat == 3) {
      return pyrowave::make_encode_session(disp, config, width, height, std::move(encode_device));
    }

    return nullptr;
  }

#if defined(__linux__) && !defined(__FreeBSD__)
  /// 原生 CUDA 開場轉換／編碼失敗時，同一場換回原本的 avcodec 裝置（session 會被替換）。
  /// §FLAT-NVENC-444：4:4:4 例外，不退回 FFmpeg，回 false 讓呼叫端重建編碼器再試。
  bool flat_nvenc_fallback_session(
    std::unique_ptr<encode_session_t> &session,
    platf::display_t *disp,
    const encoder_t &encoder,
    const config_t &config,
    platf::img_t *img_to_convert
  ) {
    auto *nvenc_session = dynamic_cast<nvenc_encode_session_t *>(session.get());
    if (!nvenc_session || !platf::flat_nvenc::is_native(nvenc_session->get_nvenc_device())) {
      return false;
    }
    // §FLAT-NVENC-444：4:4:4 不退回 FFmpeg（那條只有 4:2:0，client 已照 4:4:4 建解碼器）。回 false 讓 encode_run 返回、重建編碼器再試
    if (config.chromaSamplingType == 1) {
      return false;
    }
    auto legacy = platf::flat_nvenc::take_fallback(nvenc_session->get_nvenc_device());
    if (!legacy) {
      return false;
    }
    session.reset();
    auto avcodec_session = make_avcodec_encode_session(disp, encoder, config, disp->width, disp->height, std::move(legacy));
    if (!avcodec_session) {
      platf::flat_nvenc::log_ffmpeg_reason("opening-encode-failed", config.streamCapture);
      return false;
    }
    session = std::move(avcodec_session);
    // FFmpeg 的 *_nvenc 每次改碼率都會強制 IDR；開場時是照原生路徑填的，這裡改回來
    abr_signals::rate_change_forces_idr.store(true, std::memory_order_relaxed);
    if (img_to_convert && session->convert(*img_to_convert)) {
      session.reset();
      return false;
    }
    session->request_idr_frame();
    platf::flat_nvenc::log_ffmpeg_reason("opening-encode-failed", config.streamCapture);
    return true;
  }
#endif

  // ── VipleStream 2.0 §VR：encode 端（docs/vr_architecture.md §3.4）────────────

  // IDR cooldown 的具名常數。桌面沿用 §S.19 的 1500 ms（行為與舊版相同）；VR session 的
  // IDR 只在起播、decoder reset、改解析度、或 encoder 不支援 intra refresh 時才送，
  // cooldown 縮到 300 ms，避免恢復被卡住一秒半。
  constexpr std::chrono::milliseconds kDesktopIdrCooldownMs {1500};
  constexpr std::chrono::milliseconds kVrIdrCooldownMs {300};
  // §IDR-FAST（2026-11-20）：桌面 session 平常時（最近 kIdrCalmWindow 內送出的 IDR 不到 kIdrCalmMax 張）的最短間隔，
  // 以及「落在間隔內的請求延後補送」的規則。說明見 encode_run 的 §S.19 註解。
  constexpr std::chrono::milliseconds kDesktopIdrFastGapMs {250};
  constexpr std::chrono::seconds kIdrCalmWindow {10};
  constexpr int kIdrCalmMax = 3;

  namespace {
    /**
     * @brief 一個 encoder 生命期內進行中的 intra-refresh wave（只在 encode 執行緒存取）。
     */
    struct vr_wave_state_t {
      int remaining = 0;  // 還沒編的幀數；0 = 沒有 wave
      bool first = false;  // 下一幀是 wave 的第一幀
      uint8_t len = 0;  // wave 長度（REFRESH_START.frameCnt）
      uint8_t reason = 0;  // VIPLE_VR_REFRESH_*
      bool rfi = false;  // §VR-RFI：這一張靠作廢參考恢復（不是 intra refresh）

      // 開始（或重啟）一波：從下一個編碼的幀算起
      void start(int frames, uint8_t why, bool ref_invalidated = false) {
        remaining = frames;
        first = true;
        len = (uint8_t) frames;
        reason = why;
        rfi = ref_invalidated;
      }
    };

    /**
     * @brief 取出屬於這個 stream session 的 VR 狀態。一般 session（vrProfile=0）一律回
     *        nullptr，呼叫端所有 VR 分支都不會進去（不變式 5）。
     */
    std::shared_ptr<::vr::session_state_t> vr_state_for(const config_t &config, void *channel_data) {
      if (!config.vrProfile) {
        return nullptr;
      }
      auto state = ::vr::active();
      if (!state || state->stream_session() != channel_data) {
        BOOST_LOG(warning) << "[VIPLE-VR-ENC] vrProfile is set but no matching active VR session — frames will carry no pose"sv;
        return nullptr;
      }
      return state;
    }

    /**
     * @brief encode 前取最新的 tracking 樣本填入這一幀的 metadata（M1a 回聲：不外插、
     *        不做 POS_RELATIVE，位置的夾值在組 0x81 header 時做）。
     */
    void vr_fill_pose(::vr::session_state_t &state, vr_frame_meta_t &meta) {
      auto sample = state.snapshot();
      if (sample) {
        meta.valid = true;
        meta.echoSampleId = sample->sample_id;
        std::copy(std::begin(sample->pos), std::end(sample->pos), std::begin(meta.pos));
        std::copy(std::begin(sample->rot), std::end(sample->rot), std::begin(meta.rot));
        meta.flags = VIPLE_VR_FF_POSE_VALID | VIPLE_VR_FF_ECHO_MATCHED;
      } else {
        meta.valid = false;
        meta.echoSampleId = 0;
        meta.flags = VIPLE_VR_FF_POSE_FALLBACK;
      }
      state.count_frame(sample.has_value());
    }
  }  // namespace

  /**
   * @brief §ENC-PACE（2026-11-27）：在指定時刻呼叫 wake() 叫醒在 queue_t::pop_until 等待的編碼執行緒。
   * @details MinGW 的 condition_variable 逾時一律被拉長到約 16 ms（見 thread_safe.h 的 pop_until），所以逾時改由
   *          一條執行緒用平台的高精度計時器等到 deadline 再 wake()。有新影像進來時 raise() 的 notify 照樣立刻喚醒，
   *          不增加延遲；arm() 只是換掉下一個 deadline。高精度計時器建不起來時 armed 永遠不觸發，退回原本的行為。
   */
  template<class Q>
  class pop_waker_t {
  public:
    explicit pop_waker_t(Q *q):
        q_ {q} {
      th_ = std::thread([this]() {
        run();
      });
    }

    ~pop_waker_t() {
      {
        std::lock_guard lk {m_};
        stop_ = true;
      }
      cv_.notify_all();
      if (th_.joinable()) {
        th_.join();
      }
    }

    void arm(std::chrono::steady_clock::time_point deadline) {
      {
        std::lock_guard lk {m_};
        deadline_ = deadline;
        armed_ = true;
      }
      cv_.notify_all();
    }

  private:
    void run() {
      platf::set_thread_name("enc_pop_waker");
      auto timer = platf::create_high_precision_timer();
      if (!timer || !*timer) {
        return;  // 沒有高精度計時器：pop_until 退回 wait_until（約 16 ms 一格），行為同修正前
      }
      std::unique_lock lk {m_};
      while (!stop_) {
        cv_.wait(lk, [this]() {
          return stop_ || armed_;
        });
        if (stop_) {
          break;
        }
        const auto d = deadline_;
        armed_ = false;
        lk.unlock();
        // §REVIEW-1215 R024：原本直接 timer->sleep_for(d - now)，解構設定 stop_ 後 join 仍要等原 deadline
        // （事件驅動桌面最長 1 秒）。Windows 的 condition_variable 逾時在 MinGW 會被拉長到約 16 ms（§ENC-PACE），
        // 不能改用 wait_until；改成短段 timer 睡眠並在段間檢查 stop_（最多延後一段）。非 Windows 用可被 notify 喚醒的
        // wait_until，解構時立即結束。
#ifdef _WIN32
        constexpr auto kMaxTimerSlice = std::chrono::milliseconds {5};
        while (true) {
          const auto now = std::chrono::steady_clock::now();
          if (now >= d) {
            break;
          }
          {
            std::lock_guard wait_lk {m_};
            if (stop_ || (armed_ && deadline_ != d)) {
              break;
            }
          }
          const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(d - now);
          const auto slice = remaining < kMaxTimerSlice ?
                               remaining :
                               std::chrono::duration_cast<std::chrono::nanoseconds>(kMaxTimerSlice);
          timer->sleep_for(slice);
        }
#else
        {
          std::unique_lock wait_lk {m_};
          while (!stop_) {
            if (armed_ && deadline_ != d) {
              break;  // 睡的期間被重新 arm 成不同時刻：回到外圈照新 deadline 重排
            }
            if (std::chrono::steady_clock::now() >= d) {
              break;
            }
            cv_.wait_until(wait_lk, d);
          }
        }
#endif
        lk.lock();
        if (stop_) {
          break;
        }
        // 睡的期間被重新 arm 成不同時刻：這一次不叫醒（下一圈照新的 deadline 睡）
        if (armed_ && deadline_ != d) {
          continue;
        }
        lk.unlock();
        q_->wake();
        lk.lock();
      }
    }

    Q *q_;
    std::mutex m_;
    std::condition_variable cv_;
    std::chrono::steady_clock::time_point deadline_ {};
    bool armed_ = false;
    bool stop_ = false;
    std::thread th_;
  };

  /**
   * §FPS-CHANGE（2026-12-14）：0x5504 改過的幀率要跨編碼器重建保留（同 applied_kbps）。
   * encode_run 每次重進都拿 capture_async 的原始 config（Android 補幀場次是 30），顯示器 reinit 也會換一個節拍回到原值的新物件；
   * 沒保留的話任何一次重建就默默退回原本的幀率。fps＝0 表示這一場沒改過。
   */
  struct fps_change_state_t {
    int fps = 0;  ///< 最後一次套用的整數幀率
    int x100 = 0;  ///< 同時的 clientRefreshRateX100（59.94 配 60 這種才會留，其餘是 0）
    bool rebuild = false;  ///< encode_run 為了改幀率而返回（外層迴圈不算快速失敗）
    // §REVIEW-1214 FPS-FALLBACK：上一次真的建成功（或就地改成功）的幀率；0＝原始設定。新幀率建不起來就退回這個。
    int good_fps = 0;
    int good_x100 = 0;
  };

  /**
   * @brief §QSV-INPLACE：Quick Sync 不重建、直接換碼率與幀率。這裡只寫進 AVCodecContext，下一次 avcodec_send_frame 才送進驅動，
   *        所以成不成功要看下一張編不編得出來（encode_run 用 in_place->on_failure() 接手）。條件不合回 false，呼叫端照舊重建。
   */
  static bool qsv_change_in_place(AVCodecContext *ctx, qsv_rebuild::in_place_t *in_place, int kbps, AVRational framerate) {
    const double fps = framerate.den > 0 ? av_q2d(framerate) : 0;
    if (!in_place || !in_place->fits(kbps, fps)) {
      return false;
    }
    ctx->rc_max_rate = kbps * 1000LL;
    ctx->bit_rate = ctx->rc_max_rate - 1;  // CBR_WITH_VBR，同開啟時
    ctx->framerate = framerate;  // time_base 不動：它只換算時間戳，封包的 pts 要換得回同一個幀號
    av_opt_set_int(ctx->priv_data, "max_frame_size", qsv_rebuild::max_frame_bytes(kbps, fps), 0);
    in_place->on_change(kbps);
    return true;
  }

  void encode_run(
    int &frame_nr,  // Store progress of the frame number
    safe::mail_t mail,
    img_event_t images,
    config_t config,
    std::shared_ptr<platf::display_t> disp,
    std::unique_ptr<platf::encode_device_t> encode_device,
    safe::signal_t &reinit_event,
    const encoder_t &encoder,
    void *channel_data,
    int *qsv_rebuild_kbps = nullptr,
    int *applied_kbps = nullptr,
    fps_change_state_t *fps_state = nullptr,
    std::shared_ptr<platf::img_t> *carry_img = nullptr,
    qsv_rebuild::in_place_t *in_place = nullptr
  ) {
    // §QSV-ABR：上一輪因為碼率改變而重建時，用那個碼率建立，不要回到 session 起始碼率又被調降一次。
    if (qsv_rebuild_kbps && *qsv_rebuild_kbps > 0) {
      config.bitrate = *qsv_rebuild_kbps;
    }
    // §HOST-STALL：這一場的輕量分段落點（每個 encoder 生命期固定；channel_data 為 stream::session_t*）
    auto *const host_stall_log = host_stall::for_channel(channel_data);
    auto &t_encode_stall = host_stall::current_encode;
    t_encode_stall = {};
    const auto host_stall_guard = util::fail_guard([&]() {
      t_encode_stall = {};
    });
    // §VR-DUAL-AUTO：新場次／編碼器重建＝新一代的延遲窗口（上一場的 p95 不漏進下一場；
    // 桌面場次也一樣重來，只是沒有任何人讀它）
    ::vr::dualgpu_latency::reset_for_session(
      ::vr::clk::ticks_to_ns(platf::vr_clock_ticks(), platf::vr_clock_frequency()));
    // §FPS-CHANGE：之前套用過 0x5504 的幀率，這個編碼器直接用它建立（level、VBV、time_base 都照新幀率選）。
    // 事件驅動（VR）不會記錄（見下面的 fps_events 處理），這裡也就不會動到 VR 場次。
    const bool fps_rebuilt = fps_state && fps_state->rebuild;
    // §REVIEW-1214：改幀率的新路徑只給 2D 桌面串流。三處原本各看各的（captureSource、vr_state、is_event_driven），
    // 非 pcvr 的 VR 場次（vrProfile=1、captureSource 0）的 0x5504 早到時會走進桌面路徑；統一用這一個條件。
    // §FPS-CHANGE-LINUX：Linux 的 portal／KWin 虛擬螢幕也回報事件驅動，但那是桌面串流，擷取節拍一樣要跟著改。
#if defined(__linux__)
    constexpr bool event_driven_desktop_ok = true;
#else
    constexpr bool event_driven_desktop_ok = false;
#endif
    const bool desktop_fps_path = (event_driven_desktop_ok || !disp->is_event_driven()) && !config.vrProfile && config.captureSource != 1 && config.captureSource != 2;
    // §FPS-CHANGE：0x5504 比編碼器早到（Android 補幀起不來、連線一建立就要全速）時，在建立編碼器之前就吃掉，
    // 直接用新幀率建立：不必先建舊幀率、就地改被拒（H.264 釘住的 level 不夠）再重建一次，client 也不會看到參數集換掉。
    // 只限桌面擷取（VR 的 captureSource 1／2 與事件驅動的擷取維持原本的處理）。
    if (fps_state && desktop_fps_path) {
      auto early_fps = mail->event<int>(mail::fps_change);
      if (early_fps->peek()) {
        if (auto v = early_fps->pop(0ms); v && *v > 0) {
          const int base_fps = fps_state->fps > 0 ? fps_state->fps : config.framerate;
          const int base_x100 = fps_state->fps > 0 ? fps_state->x100 : config.framerateX100;
          const int new_x100 = session_rules::refresh_x100_after_fps_change(*v, base_fps, base_x100);
          if (*v != base_fps || new_x100 != base_x100) {
            fps_state->fps = *v;
            fps_state->x100 = new_x100;
            BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << base_fps << " -> " << *v << " fps (x100 " << base_x100 << " -> " << new_x100
                            << "): requested before the encoder was created, creating it at the new rate";
          }
        }
      }
    }
    const int session_fps = config.framerate;  // §REVIEW-1214 FPS-FALLBACK：這一場原始的幀率（退回時的 log 用）
    const int session_x100 = config.framerateX100;
    if (fps_state) {
      fps_state->rebuild = false;
      if (fps_state->fps > 0 && desktop_fps_path) {
        config.framerate = fps_state->fps;
        config.framerateX100 = fps_state->x100;
      }
    }
    auto session = make_encode_session(disp.get(), encoder, config, disp->width, disp->height, std::move(encode_device));
    if (session && fps_state && fps_state->fps > 0 && fps_state->fps == config::video.dev_fps_change_fail) {
      session.reset();  // （dev）假裝這個幀率建不起來，驗下面的退回
    }
    if (!session && fps_state && desktop_fps_path && session_rules::fps_change_should_fall_back(fps_state->fps, fps_state->x100, fps_state->good_fps, fps_state->good_x100)) {
      // §REVIEW-1214 FPS-FALLBACK：用 client 中途要求的幀率建不起來（例如 level／驅動不接受）：不是編碼器壞了，
      // 不作廢 2D 探測快取、外層也不算快速失敗（rebuild），退回上一個建成功的幀率再建，串流繼續。
      const int back_fps = fps_state->good_fps > 0 ? fps_state->good_fps : session_fps;
      const int back_x100 = fps_state->good_fps > 0 ? fps_state->good_x100 : session_x100;
      BOOST_LOG(warning) << "[VIPLE-FPS-CHANGE] could not create the encoder at " << fps_state->fps << " fps (x100 " << fps_state->x100
                         << "); falling back to " << back_fps << " fps (x100 " << back_x100 << ")"
                         << (fps_state->good_fps > 0 ? "" : ", the session's original rate") << "; probe cache kept";
      fps_state->fps = fps_state->good_fps;
      fps_state->x100 = fps_state->good_x100;
      fps_state->rebuild = true;
      return;
    }
    if (!session) {
      // §VR-PROBE-CACHE：探測說可以、真的要用時卻建不起來——快取的結果不可信了，下一次 /launch 重新完整探測
      // §REVIEW-1215 R024：captureSource=2（palvr）也是 VR 擷取來源，失敗時清 VR 快取而非桌面快取。
      if (config.captureSource == 1 || config.captureSource == 2) {
        vr_probe_cache_invalidate("the stream could not create its encoder"sv);
      } else {
        desktop_probe_cache_invalidate("the stream could not create its encoder"sv);  // §PROBE-CACHE-2D：同上
      }
      return;
    }
    if (config.flatFrucSrv) {
      // §FRUC-SRV-FPS：編碼裝置在外層照開場的幀率建；中途改過幀率之後又重建（例如遊戲換解析度）時，向量預算要跟著現在的幀率
      session->set_flat_mv_fps(fruc_srv_auto::session_fps(config.framerate, config.framerateX100));
    }
    if (fps_state && desktop_fps_path) {
      // §REVIEW-1214 FPS-FALLBACK：這個幀率建得起來，之後再改失敗就退回它
      fps_state->good_fps = fps_state->fps;
      fps_state->good_x100 = fps_state->x100;
    }

    // As a workaround for NVENC hangs and to generally speed up encoder reinit,
    // we will complete the encoder teardown in a separate thread if supported.
    // This will move expensive processing off the encoder thread to allow us
    // to restart encoding as soon as possible. For cases where the NVENC driver
    // hang occurs, this thread may probably never exit, but it will allow
    // streaming to continue without requiring a full restart of Sunshine.
    auto fail_guard = util::fail_guard([&encoder, &session] {
      if (encoder.flags & ASYNC_TEARDOWN) {
        // §REVIEW-1127 video #8：計數未完成的拆除執行緒，log 帶出目前數量（判斷是否有卡在驅動裡的）
        const int pending = ++pending_async_teardowns;
        std::thread encoder_teardown_thread {[session = std::move(session), pending]() mutable {
          BOOST_LOG(info) << "Starting async encoder teardown (pending="sv << pending << ')';
          session.reset();
          const int left = --pending_async_teardowns;
          BOOST_LOG(info) << "Async encoder teardown complete (pending="sv << left << ')';
        }};
        encoder_teardown_thread.detach();
      }
    });

    // §FPS-CHANGE：改過幀率的場次，新的編碼器（重建或顯示器 reinit 之後）把擷取節拍也帶到同一個幀率。
    // X100 保留的情況（59.94 配 60）顯示器 init 本來就用同一個 X100，不必呼叫。
    if (fps_state && fps_state->fps > 0 && fps_state->x100 == 0 && desktop_fps_path) {
      disp->set_client_frame_rate(fps_state->fps);
      BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] encoder " << (fps_rebuilt ? "rebuilt" : "recreated") << " at " << fps_state->fps
                      << " fps; capture pacing follows";
    }

    // set max frame time based on client-requested target framerate (or 0.5fps/2000ms for event-driven capture)
    // M1b S1-08（§C.4）：VR（display_vr_t）沒有新幀 100 ms 就重編上一張並標 REPEATED（除非設了 minimum_fps_target）
    // captureSource=2 與 =1 一樣：沒有新幀就 10 fps 重編上一張。=1 的取值不變。
    double def_fps_target = (config.captureSource == 1 || config.captureSource == 2) ? 10 : (disp->is_event_driven() ? 1 : config.framerate);
    double minimum_fps_target = (config::video.minimum_fps_target > 0.0) ? config::video.minimum_fps_target : def_fps_target;
    std::chrono::duration<double, std::milli> max_frametime {1000.0 / minimum_fps_target};
    // VipleStream §K.dd.select: 上游這行印的是實際值的一半（除以 2／乘以 2），
    // 180fps 的 session 會印成 "~90fps (11.1111ms)"，而真正用在 images->pop() 的
    // max_frametime 是 5.56ms。照 log 推算填充比例會錯一倍 —— 實測差點被誤導。
    // 只改 log，不動除數（改除數會改變實際行為）。
    BOOST_LOG(info) << "Minimum FPS target set to ~"sv << minimum_fps_target << "fps ("sv << max_frametime.count() << "ms)"sv;

    auto shutdown_event = mail->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<packet_t>(mail::video_packets);
    auto idr_events = mail->event<bool>(mail::idr);
    auto invalidate_ref_frames_events = mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);
    auto bitrate_events = mail->event<int>(mail::bitrate_change);
    auto fps_events = mail->event<int>(mail::fps_change);
    auto view_phase_events = mail->event<view_phase::report_t>(mail::view_phase);  // §VIEW-PHASE
    auto cap_status_events = mail->event<cap_verdict::status_t>(mail::capture_status);  // §SRV-LIMIT

    // VipleStream 2.0 §VR：VR session 的 encode 端狀態。一般 session 的 vr_state 永遠是
    // nullptr，下面所有 VR 分支都不會進去（不變式 5）。
    auto vr_state = vr_state_for(config, channel_data);
    // §CONTENT-FPS：只有 2D 場次、NVENC、而且碼率控制不是 VR 那套（vr_state 為空、非
    // vrProfile、擷取來源不是 VR 的 1／2）才啟用。實際是不是 NVENC 在每一張餵入時才
    // 確認（Linux 開場退回 FFmpeg 時 session 會被換掉，屆時自動停用）；
    // 這裡只改編碼器的幀率與 VBV，不動擷取節拍、送出節拍、顯示模式與 config.framerate。
    const bool content_fps_candidate = config::video.content_fps && !vr_state && !config.vrProfile && config.captureSource == 0;
    ::content_fps::controller_t content_fps_ctrl {content_fps_candidate ? config.framerate : 0};
    int content_fps_applied_fps = config.framerate;  // 編碼器建立時的幀率（就地改幀率成功時在餵入點對齊）
    std::uint32_t content_fps_switch_total = 0;
    std::uint32_t content_fps_switch_suppressed = 0;
    std::chrono::steady_clock::time_point content_fps_log_at {};
    bool content_fps_disabled = !content_fps_candidate;
    safe::mail_raw_t::event_t<int> vr_refresh_events;
    vr_wave_state_t vr_wave;
    bool vr_idr_retry_pending = false;  // encoder 沒有 IR、IDR 又在 VR cooldown 內：cooldown 一到就補送
    // §VR-AV1-IDR-FAST（2026-12-14）：LOSS 只能用 IDR 恢復時（AV1 lossHold、作廢參考做不到、encoder 沒有 IR）的間隔，
    // 平常 50 ms、連發退回 300 ms（規則與理由在 vr/vr_loss_idr_gate.h）。上面的 vr_idr_retry_pending 補送也照這個間隔
    // §REVIEW-1215 R024：依設計 burst 視窗只計 LOSS 路徑換來的 IDR（vr_loss_idr_gate.h 第 17、21 行），
    // idr_events（client 要求、起播）走 300 ms 冷卻那條路、不計入 burst，所以這裡只有 LOSS 分支呼叫 note()。
    ::vr::loss_idr::pacer_t vr_loss_idr;
    const auto vr_ms = [](std::chrono::steady_clock::time_point t) {
      return (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
    };
    std::chrono::steady_clock::time_point vr_wave_log_last {};
    uint32_t vr_wave_log_suppressed = 0;
    std::chrono::steady_clock::time_point vr_rfi_log_last {};  // §VR-RFI：每秒最多一行
    uint32_t vr_rfi_log_suppressed = 0;
    // M1b S1-08（§C.4）：pcvr 最近一次 pop 到的影像帶的 metadata（逾時重編時沿用並標 REPEATED）
    std::optional<vr_frame_meta_t> vr_last_img_meta;
    // §VR-MV-HALF：這一場的向量是不是「只在半速時才算、才送」（client 只帶 vrMvHalf=1 的自動半速場次），
    // 以及最近一次交給估計器的分頻（0＝這一張不估、不送；見 vr/vr_mv_half.h）
    const bool vr_mv_half_only = vr_state && vr_state->negotiated().mv_half;
    int vr_mv_div = 1;
    // §VR-HALF-STRIDE：半速場次讓遊戲照送出的節拍跑的判斷（vr/vr_half_stride.h）。只有編碼執行緒碰，
    // 跟著 encoder 生命期走：encoder 重建就重新量；離開時由下面的 guard 把 stride 寫回 0
    ::vr::half_stride::controller_t vr_half_stride;
    uint32_t vr_half_stride_prev = 0;  // 上一次算出的 stride（變了才印一行）
    if (vr_state) {
      vr_state->set_next_frame((uint32_t) frame_nr);
      vr_refresh_events = mail->event<int>(mail::vr_refresh);
      // 新的 encoder 生命期：上一個 encoder 沒走完的 wave 作廢（client 會照逾時重送 LOSS）
      vr_state->on_wave_abort();
    }
    // §PERF-1113：給擷取端提早丟影像用的副本（video.h）。進來時先清成「全速、還沒有送過」，擷取端這時一張都不會提早丟；
    // 離開時（session 結束、encoder 重建）也清掉，沒有編碼執行緒在更新的期間擷取端不會拿著舊的分頻自己丟。
    vr_rate_pub_div.store(1, std::memory_order_relaxed);
    vr_rate_pub_last_sent_ns.store(0, std::memory_order_relaxed);
    auto vr_rate_pub_guard = util::fail_guard([]() {
      vr_rate_pub_div.store(1, std::memory_order_relaxed);
      vr_rate_pub_last_sent_ns.store(0, std::memory_order_relaxed);
      ::vr::bridge::set_pace_stride(0);  // §VR-HALF-STRIDE：場次（含 encoder）結束歸零（沒有 runtime 場次時不動作）
    });

    // 第一張編碼失敗時（Linux 換編碼裝置重試）要重新轉換的影像：佔位圖，或沿用的那張。編完第一張就放掉
    std::shared_ptr<platf::img_t> opening_img;
    // 編碼器的輸入已經有內容（佔位圖或真影像）。編第一張之前一定要是 true
    bool input_ready = false;
    const auto load_placeholder = [&]() -> bool {
      // Load a dummy image into the AVFrame to ensure we have something to encode
      // even if we timeout waiting on the first frame. This is a relatively large
      // allocation which can be freed immediately after convert(), so we do this
      // in a separate scope.
      auto dummy_img = disp->alloc_img();
      if (!dummy_img || disp->dummy_img(dummy_img.get())) {
        return false;
      }
      if (session->convert(*dummy_img) != 0) {
        bool converted = false;
#if defined(__linux__) && !defined(__FreeBSD__)
        if (flat_nvenc_fallback_session(session, disp.get(), encoder, config, dummy_img.get())) {
          converted = true;
        }
#endif
        if (!converted) {
          return false;
        }
      }
      opening_img = std::move(dummy_img);
      input_ready = true;
      return true;
    };
    bool opening_frame = true;
    // §ENC-REBUILD-CARRY（2026-12-16）：同一個顯示器上重建編碼器（QuickSync 改碼率、§FPS-CHANGE 改幀率）時擷取沒有重來，
    // 桌面靜止就不會有新影像，新的編碼器會一直重編上面那張全黑的佔位圖，到畫面有變化才恢復——client 看到的是整個畫面黑掉。
    // 實測：Intel UHD 主機經 VPN 串流，丟包後 ABR 連續調碼率，一分鐘重建 25 次，畫面反覆變黑。
    // 所以把上一個編碼器最後編的那張影像帶過來先放進去；顯示器重新初始化時外層會清掉（舊顯示器的影像不能再用）。
    if (carry_img && *carry_img) {
      if (session->convert(**carry_img)) {
#if defined(__linux__) && !defined(__FreeBSD__)
        if (flat_nvenc_fallback_session(session, disp.get(), encoder, config, carry_img->get())) {
          BOOST_LOG(info) << "[VIPLE-ENC-CARRY] rebuilt encoder starts from the last captured image on the FFmpeg fallback";
        } else
#endif
        {
          BOOST_LOG(warning) << "[VIPLE-ENC-CARRY] could not reuse the last captured image for the rebuilt encoder";
          carry_img->reset();
          return;
        }
      } else {
        BOOST_LOG(info) << "[VIPLE-ENC-CARRY] rebuilt encoder starts from the last captured image";
      }
      opening_img = *carry_img;
      input_ready = true;
    }

    // §REVIEW-1224 P11-2：輸入已經有內容就不建佔位圖。佔位圖的貼圖建在擷取裝置上，擷取執行緒在等下一張畫面時握著那個
    // 裝置的鎖（桌面靜止時一次最久 0.2 秒），建一張用不到的圖要排隊等它。第一張真影像已經在佇列裡就由下面的迴圈取來轉換；
    // 萬一它在取走之前被清掉（擷取剛好要重開），迴圈會在編第一張之前補建佔位圖。
    // 只在 Windows 的桌面擷取這樣做：Linux 沒有這個鎖，而且靠佔位圖提早發現原生 NVENC 轉換不了、改走備援。
#ifdef _WIN32
    const bool first_image_queued = !input_ready && config.captureSource == 0 && images->peek();
#else
    constexpr bool first_image_queued = false;
#endif
    if (!input_ready && !first_image_queued && !load_placeholder()) {
      return;
    }

    // §FPS-CHANGE（2026-12-14）：桌面串流中途收到 0x5504。原本 framerateX100 > 0（Android 一律送）時只改了 config.framerate 與
    // max_frametime，NVENC 與擷取節拍都沒動：擷取停在 30、編碼端每 16.7 ms 逾時重編上一張（[VIPLE-CAP] copied=300 dup=300）。
    // 現在：X100 跟新幀率對不上就清掉改用整數；NVENC 就地改 frameRateNum（不 reset，封包處理端已要求 IDR），PyroWave 就地改，
    // QuickSync 的 H.264／HEVC 也可以就地改（§QSV-INPLACE），
    // 其他編碼器（AVCodec：AMF／軟體）在 Windows 用新幀率重建（建立後 time_base／VBV 改了編碼器也不會照新的算），
    // NVENC 就地改被拒時也重建。擷取節拍一律跟著（display_base 的 set_client_frame_rate）。
    // 成功（含不必改）回 true；要重建回 false（fps_state 已寫好，呼叫端 return）。
    auto apply_desktop_fps_change = [&](int new_fps) -> bool {
      const int old_fps = config.framerate;
      const int old_x100 = config.framerateX100;
      const int new_x100 = session_rules::refresh_x100_after_fps_change(new_fps, old_fps, old_x100);
      if (new_fps == old_fps && new_x100 == old_x100) {
        BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << new_fps << " fps requested, already streaming at that rate (x100=" << old_x100 << ')';
        return true;
      }
      auto commit = [&]() {
        config.framerate = new_fps;
        config.framerateX100 = new_x100;
        const double def_fps = disp->is_event_driven() ? 1.0 : (double) new_fps;  // 事件驅動：沒有新畫面就不重複送（同開場）
        const double min_fps = (config::video.minimum_fps_target > 0.0) ? config::video.minimum_fps_target : def_fps;
        max_frametime = std::chrono::duration<double, std::milli> {1000.0 / min_fps};
        if (fps_state) {
          fps_state->fps = new_fps;
          fps_state->x100 = new_x100;
        }
        // §FRUC-SRV-FPS：平面協力向量的每幀預算跟著換（跟下面建編碼裝置時同一個算法）。要重建時這一行對舊裝置無害
        if (session) {
          session->set_flat_mv_fps(fruc_srv_auto::session_fps(new_fps, new_x100));
        }
      };
      // §REVIEW-1214 FPS-FALLBACK：就地改成功才算「建得起來的幀率」（rebuild 也會 commit，但那時還沒證明建得起來）
      auto mark_good = [&]() {
        if (fps_state) {
          fps_state->good_fps = new_fps;
          fps_state->good_x100 = new_x100;
        }
      };
      auto rebuild = [&](const char *why) {
        if (!fps_state) {
          // 沒有外層狀態可以帶（同步編碼路徑不會走到這裡）：退回原本的行為，只改擷取逾時
          commit();
          BOOST_LOG(warning) << "[VIPLE-FPS-CHANGE] " << old_fps << " -> " << new_fps << " fps: " << why
                             << "; no rebuild state, encoder keeps the old rate";
          return true;
        }
        commit();
        fps_state->rebuild = true;
        BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << old_fps << " -> " << new_fps << " fps (x100 " << old_x100 << " -> " << new_x100
                        << "): " << why << "; rebuilding the encoder";
        return false;
      };

      if (new_fps == config::video.dev_fps_change_fail) {
        return rebuild("dev_fps_change_fail");
      }
      if (auto nvenc_session = dynamic_cast<nvenc_encode_session_t *>(session.get())) {
        if (!nvenc_session->reconfigure_framerate(new_fps)) {
          return rebuild("NVENC in-place reconfigure failed");
        }
        commit();
        mark_good();
        if (new_x100 == 0) {
          disp->set_client_frame_rate(new_fps);
        }
        BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << old_fps << " -> " << new_fps << " fps (x100 " << old_x100 << " -> " << new_x100
                        << "): NVENC reconfigured in place, capture pacing follows";
        return true;
      }
      if (auto pyro_session = dynamic_cast<pyrowave::pyrowave_encode_session_t *>(session.get())) {
        pyro_session->reconfigure_fps(new_fps);
        commit();
        mark_good();
        if (new_x100 == 0) {
          disp->set_client_frame_rate(new_fps);
        }
        BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << old_fps << " -> " << new_fps << " fps: PyroWave reconfigured, capture pacing follows";
        return true;
      }
#ifdef _WIN32
      // §REVIEW-1224 P1-1：不叫 mark_good()，因為還沒編出一張。編不出來時離開 encode_run 用新幀率重建，
      // 重建也不行就退回上一個建得起來的幀率。編出第一張之後才在 encode 成功那裡記成「建得起來」
      if (auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(session.get()); avcodec_session && avcodec_session->avcodec_ctx && in_place) {
        const AVRational rate = new_x100 > 0 ? video::framerateX100_to_rational(new_x100) : AVRational {new_fps, 1};
        if (qsv_change_in_place(avcodec_session->avcodec_ctx.get(), in_place, in_place->kbps(), rate)) {
          commit();
          if (new_x100 == 0) {
            disp->set_client_frame_rate(new_fps);
          }
          BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << old_fps << " -> " << new_fps << " fps (x100 " << old_x100 << " -> " << new_x100
                          << "): Quick Sync reconfigured in place, capture pacing follows";
          return true;
        }
      }
      return rebuild("encoder cannot change its frame rate in place");
#else
      // VAAPI、Vulkan 與軟體編碼器只在開啟時讀幀率：就地改的話每張仍照舊幀率分配位元，40 改 60 後實際碼率約 1.5 倍。
      // FFmpeg 的 *_nvenc 也是（中途只認長寬比、碼率與 VBV，而且 VBV 一變就重來一張關鍵幀）；原生 NVENC 在上面就地改掉了
      if (encoder.name == "vaapi"sv || encoder.name == "vulkan"sv || encoder.name == "software"sv || encoder.name == "nvenc"sv) {
        return rebuild("this encoder only reads its frame rate when it is opened");
      }
      // AVCodec 改 time_base／VBV；擷取節拍跟著改（§FPS-CHANGE-LINUX；macOS 的擷取沒有覆寫，只改擷取逾時）
      if (auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(session.get()); avcodec_session && avcodec_session->avcodec_ctx) {
        auto &ctx = avcodec_session->avcodec_ctx;
        avcodec_session->param_sets.reset();  // §SF-PARAMSETS-HRD：VUI 的時間欄位會變
        ctx->time_base = AVRational {1, new_fps};
        ctx->framerate = AVRational {new_fps, 1};
        if (!(encoder.flags & NO_RC_BUF_LIMIT)) {
          ctx->rc_buffer_size = ctx->bit_rate / std::max(1, new_fps);
        }
      }
      commit();
      mark_good();
      if (new_x100 == 0) {
        disp->set_client_frame_rate(new_fps);
      }
      BOOST_LOG(info) << "[VIPLE-FPS-CHANGE] " << old_fps << " -> " << new_fps << " fps: encoder timing updated in place, capture pacing follows";
      return true;
#endif
    };

    // VipleStream: §S.19 IDR cooldown. Under heavy packet loss the client + ABR
    // both raise idr_events at kHz rates, and IDR frames are 5-15× the size of
    // P-frames — emitting one per request piles megabytes of keyframe onto an
    // already-congested link and creates a self-reinforcing loss storm. Cap
    // real submissions to one per idr_cooldown; requests inside the window
    // are dropped. That is safe because the client keeps re-requesting on its
    // own (§FRZ-WATCHDOG every 1 s, CONSECUTIVE_DROP_LIMIT ≈ 0.7-0.9 s, ENet
    // reliable), so a dropped request costs at most ~1 s. Do NOT "coalesce"
    // dropped requests into a deferred IDR: client requests arrive in pairs
    // (watchdog + drop-limit, 5-30 ms apart) and a deferred trailing IDR would
    // fire 1.5 s after every normal recovery (§Q-IDR-INIT-FIX 類的模糊震盪).
    //
    // §S.19-INIT-FIX 2026-09-21（凍結事故）：初值原本是
    // steady_clock::time_point::min()，`now - min()` 有號 64 位元相減必溢位
    // 成負值（GCC -O3 實際發出 sub/cmp/jle，反組譯已證實未折疊）→
    // 「cooldown active」永遠成立。§K.14 在 frame 16 會把 last_idr_emit
    // 設成合法值掩蓋此事，但 frame_nr 跨 encoder 重建（capture_async 的
    // reinit 迴圈）持續累加，重建後的 encode_run 再也走不到 frame 16 →
    // 該 encoder 生命期內 client 的每一個 IDR 請求都被壓制（log：
    // IDR-SUPPRESS ×22、IDR-EMIT ×0；每個 session 的 f=1 都 SUPPRESS 是鐵證）。
    // 網路閃斷 3 秒後 client 要不到 IDR，畫面永久凍結直到使用者退出。
    // 初值改為「一個 cooldown 之前」，第一個請求必通過；比較式改成
    // now >= last + cooldown，任何 steady_clock 值下都不溢位。
    // §VR：cooldown 改成具名常數，依 vrProfile 選用（桌面 1500 ms 與舊版相同，VR 300 ms）。
    const auto idr_cooldown = config.vrProfile ? kVrIdrCooldownMs : kDesktopIdrCooldownMs;
    auto last_idr_emit = std::chrono::steady_clock::now() - idr_cooldown;
    // 審查 11-21：初值只往前推一個 idr_cooldown（1500 ms），壅塞提示卻可把 gap 拉到 6000 ms。
    // 開場 IDR（frame_nr == 1）與這個 encoder 生命期還沒送過非開場 IDR 的第一個請求，會被上一場留下的提示
    // 或開場就壅塞延後最多 4.5 秒。還沒送過就放行；開場那張仍不啟動冷卻。host 記帳若也更新 last_idr_emit，同樣算送出過。
    bool idr_emitted_once = false;
    // §IDR-FAST（2026-11-20）：上面「被丟掉的請求最多多等 1 秒」在零星丟包時不成立。頭盔→開發機實測（Wi-Fi、
    // 120 fps）：一張丟了 → IDR 送出 → 45～60 ms 後同一陣丟包又丟一張 → 這次請求落在 1500 ms 冷卻裡被丟掉 →
    // client 等滿連續丟幀上限（約 1.06 秒）再要，還在冷卻裡、又被丟掉 → 第三次才過，畫面凍結 2.3 秒；網路上
    // 實際只丟了 2 張。所以桌面 session 分兩種狀況：
    //   平常（最近 kIdrCalmWindow 內送出的 IDR 不到 kIdrCalmMax 張）：間隔縮到 kDesktopIdrFastGapMs，落在間隔內的
    //   請求不丟、間隔一到就補送（250 ms 也剛好等那一陣丟包過去）。
    //   丟包連發（視窗內已經送了 kIdrCalmMax 張）：間隔照 IDR 的大小與碼率算（§IDR-BURST，最長 1500 ms），請求一樣到期補送。IDR 的頻率上限
    //   （§S.19 要擋的風暴）沒有變，只是不再讓 client 白等。
    // 同日審查後拿掉的兩條規則：
    //   「距離上一張不到 35 ms 的請求當成成對請求丟掉」——IDR 本身丟了的時候，區網上 client 的再請求 15～30 ms 就到，
    //   正好落在裡面，凍結約 1 秒。成對請求只在已經凍結的恢復時出現，多補一張的代價小得多。
    //   「丟包連發時丟掉請求」——10 秒內第 4 張起又回到等兩輪的 2 秒凍結，client 的凍結看門狗還會清掉收包佇列。
    // VR session 不走這裡（有自己的 300 ms 與 intra refresh）。
    const bool idr_fast = !config.vrProfile;
    std::array<std::chrono::steady_clock::time_point, kIdrCalmMax> idr_recent;
    idr_recent.fill(std::chrono::steady_clock::now() - std::chrono::hours(1));
    bool idr_deferred = false;
    const auto idr_calm = [&](std::chrono::steady_clock::time_point now) {
      // idr_recent 存最近 kIdrCalmMax 張的送出時間；最舊的那張超過視窗＝視窗內不到 kIdrCalmMax 張
      return idr_fast && now - *std::min_element(idr_recent.begin(), idr_recent.end()) > kIdrCalmWindow;
    };
    // 第三輪審查 C10：同一幀（frame_nr）只會編出一張 IDR，不論是 RFI 退回、閘門放行、延後補送還是降碼強制。
    // 以前延後補送與降碼強制兩條路沒看「這一輪已經記過」，同一張記兩格，10 秒內再一張就被當成丟包連發（間隔回到 1500 ms）。
    // 這裡以幀號去重，四條路與以後新增的路一起涵蓋。這一輪沒編碼時 frame_nr 不變、IDR 也還在排，本來就是同一張。
    int idr_noted_frame = -1;
    const auto idr_note_emit = [&](std::chrono::steady_clock::time_point now) {
      if (idr_noted_frame == frame_nr) {
        return;
      }
      idr_noted_frame = frame_nr;
      *std::min_element(idr_recent.begin(), idr_recent.end()) = now;
    };
    // §P2（2026-11-20）：閘門不知道網路塞住。RTT 幾秒的時候 client 每秒都在要，上面的規則讓壅塞開頭 10 秒內
    // 250 ms 一張連出 3 張、之後 1.5 秒一張，全部排進同一條已經滿的佇列。ABR 那一側（stream.cpp 的 run_abr_aimd，
    // 握 abrMutex）每輪把壅塞等級對應的最短間隔寫進 abr_cong::idr_gap_hint（atomic），這裡（編碼執行緒）讀：
    //   沒有提示（L0、沒有 RTT 樣本、ABR 關閉、提示超過 2 秒沒更新）→ 上面的規則，一點都不變。
    //   L2 → 不走 250 ms，間隔 1500 ms（L1 不提示）。
    //   L3 → 間隔 clamp(1.5 × RTT + 500, 1500, 6000) ms。
    //   審查 11-20：L2／L3 的提示另外要求 RTT 本身夠長（150 ms 開、100 ms 以下關）——RTT 只有幾十毫秒時 250 ms 已經
    //   比一個來回長，照上面的快速補送；行程內同時超過一場 session 時也不提示（提示只有一份）。
    // 落在間隔內的請求照舊延後補送；間隔每一輪重算，提示一消失就回到原本的間隔。最長 6 秒一定放行一張，
    // 提示來源一停 2 秒內自動解除（§S.19 的前科是冷卻永遠成立）。VR 不讀提示。
    bool idr_congested = false;  // 上一次算間隔時有沒有提示（只用來在變化時印一行）
    int idr_bitrate_kbps = config.bitrate;  // 跟著 last_applied_bitrate_kbps（宣告在後面）；§IDR-BURST 用
    const auto idr_gap = [&](std::chrono::steady_clock::time_point now) {
      const int hint_ms = idr_fast ? abr_cong::idr_hint_load(now) : 0;
      if ((hint_ms > 0) != idr_congested) {
        idr_congested = hint_ms > 0;
        BOOST_LOG(info) << "[VIPLE-QLOG] IDR-GAP congestion hint " << (idr_congested ? "on" : "off") << " f=" << frame_nr
                        << (idr_congested ? std::format(" (min gap {} ms, fast path off)", hint_ms) : std::string {" (back to the normal gap)"});
      }
      return std::chrono::milliseconds {abr_cong::idr_gate_gap_ms(idr_calm(now), (int) idr_cooldown.count(),
                                                                   (int) kDesktopIdrFastGapMs.count(), hint_ms,
                                                                   idr_fast ? abr_cong::idr_burst_gap_ms(session->last_idr_bytes, idr_bitrate_kbps, (int) kDesktopIdrFastGapMs.count(), (int) idr_cooldown.count()) : 0)};
    };
    constexpr int STARTUP_IDR_RETRY_FRAME = 16;  // §K.14（見下方）
    // §S.19 診斷：標示本 encoder 生命期的 frame_nr 起點，一眼看出
    // §K.14 會不會再觸發（encoder 重建後 frame_nr 已 >16 就不會）。
    // §LOGDROP-1127：IDR cooldown 的例行行（armed／REQ）降到 debug；只留 IDR-EMIT 在 info。
    BOOST_LOG(debug) << "[VIPLE-QLOG] §S.19 cooldown armed f=" << frame_nr
                    << (frame_nr < STARTUP_IDR_RETRY_FRAME ? " (K.14 pending)" : " (K.14 skipped: rebuilt encoder)");

    // §ABR-RAMP：追蹤上次套用的 bitrate，判斷本次變更是降速（cut，需
    // forceIDR 快速收斂）還是回升（ramp，平滑過渡不打斷畫面）
    int last_applied_bitrate_kbps = config.bitrate;

    // §VR-RATE-ENC（2026-11-14）：半速（§VR-RATE-AUTO，每 div 張只編一張）時編碼器的碼率控制仍照建立時的幀率分配每一張的
    // 位元，實際輸出只剩目標的一半。11-14 配戴場次（72 fps）：目標 2.0～3.9 Mbps，編碼器實際輸出 0.75～1.5 Mbps
    // （平均是目標的 42%；同一場全速時是 66～89%）——半速時畫質白白少了一半位元。
    // 所以分頻大於 1 時，交給編碼器的設定值乘上分頻（NVENC／AVCodec：每一張的預算與 VBV 跟著變成兩倍，剛好是 72 fps
    // 一張的份量）；PyroWave 自己用幀率算每張的上限，改傳實際的幀率。設定值不超過這個 session 建立時的碼率
    // （編碼器的 level 是照它選的）。
    int vr_enc_div = 1;
    // §VR-RATE-HZ（2026-12-05）：場次中途換了更新率（144 → 90 Hz 之類）也是同一件事：編碼器照建立時的幀率分配位元，
    // 實際每秒的張數少了，設定值要乘「建立時的幀率 ÷ 現在的更新率」（換算在 vr_refresh.h 的 enc_setting_kbps）。
    // 0＝沒換過（和協商值相同）
    int vr_enc_hz_x10 = 0;
    // §QSV-ABR（2026-11-25）：Intel QuickSync 執行中改碼率有條件：改的幅度跨過 FFmpeg 的 16 位元倍數時 MFX Reset 回
    // 「incompatible video parameters」。當時沒有處理失敗，重建又用 session 起始碼率（VR 是 150 Mbps 上限），
    // ABR 再調降又失敗——實機（UHD 770、眼鏡 VR）每秒只剩約 10 張，連續 30 次後整場結束。
    // §QSV-INPLACE（2026-12-23）：條件合的直接改（qsv_rebuild::in_place_t），不合或失敗才走下面的重建。
    // §ABR-REBUILD：不只 QuickSync，FFmpeg 裡除了 *_nvenc 與 libx264 之外（*_amf、*_vaapi、*_mf、*_vulkan、
    // *_videotoolbox、libx265、libsvtav1 等）只在開編碼器時讀一次碼率，之後改 avctx->bit_rate 不生效。
    // 所以這些編碼器的碼率變動都改成「用新碼率重建編碼器」：變動不到 10% 不動；時機沿用 qsv_rebuild::due
    // （調降滿 2 秒、回升到 2 倍或滿 10 秒），期間到的變動只留最後一個。
    // 直接看實際開啟的 codec 名稱；原生 NVENC、Linux VR CUDA、PyroWave 與 *_nvenc／libx264 不受影響。
    const auto *const rebuild_ff_session = dynamic_cast<avcodec_encode_session_t *>(session.get());
    const char *const rebuild_codec_name = rebuild_ff_session && rebuild_ff_session->avcodec_ctx && rebuild_ff_session->avcodec_ctx->codec && rebuild_ff_session->avcodec_ctx->codec->name ?
                                             rebuild_ff_session->avcodec_ctx->codec->name :
                                             nullptr;
    const bool rebuild_mode = qsv_rebuild_kbps != nullptr && rebuild_codec_name != nullptr && !qsv_rebuild::takes_bitrate_in_place(rebuild_codec_name);
    if (in_place) {
      // 每個編碼器都登記（不是 Quick Sync 的只是記下「不能直接改」）。碼率用實際開啟的值：主機的 max_bitrate 已經夾過
      in_place->on_open(rebuild_mode ? std::string_view {rebuild_codec_name} : std::string_view {},
                        rebuild_mode ? (int) (rebuild_ff_session->avcodec_ctx->rc_max_rate / 1000) : 0);
    }
    const auto encoder_created_at = std::chrono::steady_clock::now();
    int qsv_pending_kbps = 0;
    // 還沒輪到重建就因為別的原因離開（改解析度、改幀率）：把待套用的碼率交給下一個編碼器。控制端已經當成套用了，
    // 不帶出去的話會一直停在舊碼率
    const auto qsv_keep_pending = util::fail_guard([&]() {
      if (rebuild_mode && qsv_pending_kbps > 0) {
        *qsv_rebuild_kbps = qsv_pending_kbps;
      } else if (const int reopen_kbps = rebuild_mode && in_place ? in_place->reopen_kbps() : 0; reopen_kbps > 0) {
        *qsv_rebuild_kbps = reopen_kbps;
      }
    });
    // §REVIEW-1119：回傳編碼器有沒有真的套用。NVENC 重設失敗時呼叫端不可以把 last_applied_bitrate_kbps 往前推，
    // 否則之後的升降方向（要不要 IDR）會拿一個沒生效的值來比。
    // §ENC-KBPS（2026-11-26）：只有 NVENC 建立時會 abr_signals::reset()，AVCodec／PyroWave 場次的 enc=、平均 QP、
    // codec 一直是 -1 或「上一個 NVENC 場次」留下的值。這裡替非 NVENC 編碼器補一次，下面調碼率時也記下套用值。
    if (!dynamic_cast<nvenc_encode_session_t *>(session.get())) {
      abr_signals::reset(config.videoFormat, config.bitrate);
    }
    // §NVENC-FF-RAMP：告訴控制端「這個編碼器改碼率會強制 IDR」（FFmpeg 的 *_nvenc，原因在下面 apply_encoder_bitrate 的註解）。
    // 每個編碼器都寫一次（原生 NVENC、其他 FFmpeg 編碼器、VR 都是 false），放在上面的 reset() 之後才不會被清掉
    {
      const auto *const ff_session = dynamic_cast<avcodec_encode_session_t *>(session.get());
      const char *const ff_name = ff_session && ff_session->avcodec_ctx && ff_session->avcodec_ctx->codec ? ff_session->avcodec_ctx->codec->name : nullptr;
      const bool forces_idr = nvenc_ff_ramp::encoder_forces_idr(ff_name != nullptr, ff_name ? std::string_view {ff_name} : std::string_view {}, config.vrProfile != 0 || config.captureSource != 0);
      abr_signals::rate_change_forces_idr.store(forces_idr, std::memory_order_relaxed);
      if (forces_idr) {
        BOOST_LOG(info) << "[VIPLE-ABR] linux nvenc: " << ff_name << " forces an IDR on every bitrate change; ramp-ups are merged on the control side (sent at "
                        << nvenc_ff_ramp::k_big_step_num << '/' << nvenc_ff_ramp::k_big_step_den << "x or after " << nvenc_ff_ramp::k_settle_ms << " ms, at least "
                        << nvenc_ff_ramp::k_min_gap_ms << " ms apart)";
      }
    }
    // 換碼率帶出來的關鍵幀不經閘門，也要記進「最近送了幾張」：Quick Sync 直接改碼率時跨過 level、
    // 驅動自己插的那一張（§REVIEW-1224 P1-1）。
    // 審查 11-20：這一張是 host 在降碼（多半是壅塞）當下主動送的完整恢復點，所以也啟動間隔（last_idr_emit）、
    // 並取消延後中的 client 請求。以前兩者都不動：IDR 請求觸發緊急降碼時，同一輪閘門先把請求延後、接著這裡
    // 強制一張，幾秒後延後的那張又送一次——每次緊急降碼都是兩張大幀，L3 的長間隔等於沒有作用。
    // 這一張丟了的話 client 會再要，照間隔放行或延後補送。只在有壅塞提示時這樣做（緊急降碼會先發布提示再送
    // 碼率事件）；沒有提示的降碼（例如單純丟包）照舊只記進 idr_recent。
    const auto host_idr_sent = [&](const char *why) {
      const auto now = std::chrono::steady_clock::now();
      idr_note_emit(now);
      const bool congested = idr_fast && abr_cong::host_idr_cancels_deferred(abr_cong::idr_hint_load(now));  // VR 不讀提示
      const bool had_deferred = congested && idr_deferred;
      if (congested) {
        last_idr_emit = now;
        idr_deferred = false;
        // 審查 11-21：這一張更新了 last_idr_emit，算已送出非開場 IDR，下一張請求不可再走「還沒送過」的放行
        idr_emitted_once = true;
      }
      BOOST_LOG(info) << "[VIPLE-QLOG] IDR-HOST f=" << frame_nr << " (" << why << ", counted as a recent IDR"
                      << (congested ? ", congested: gap restarted" : "") << (had_deferred ? ", deferred request dropped)" : ")");
    };
    const auto apply_encoder_bitrate = [&](int kbps, bool is_decrease) -> bool {
      const int div = std::max(1, vr_enc_div);
      const int enc_kbps = ::vr::refresh::enc_setting_kbps(kbps, config.bitrate, config.framerate * 10, vr_enc_hz_x10, div);
      // 第二輪審查 C11：半速時每秒實際送出＝enc_kbps ÷ div。目標高過「建立時的碼率 ÷ div」的部分送不出去。
      // 第三輪審查 C13：這個提示不在這裡印（每次調碼率都會走這裡；沒開 vr_abr_fast 時沒有控制器夾上限，會整段半速洗版），
      // 改在分頻剛變動的那一次（下方 vr_rate_applied）照實印一行
      auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(session.get());
      // 主機自己設的上限：開啟時夾過，之後往上調也要夾，不然第一次回升就衝過去
      const int capped_kbps = config::video.max_bitrate > 0 ? std::min(enc_kbps, config::video.max_bitrate) : enc_kbps;
      if (rebuild_mode && avcodec_session && avcodec_session->avcodec_ctx) {
        if (qsv_change_in_place(avcodec_session->avcodec_ctx.get(), in_place, capped_kbps, avcodec_session->avcodec_ctx->framerate)) {
          qsv_pending_kbps = 0;
          abr_signals::enc_kbps.store(capped_kbps, std::memory_order_relaxed);
          BOOST_LOG(info) << "[VIPLE-ABR] AVCodec bitrate updated to " << kbps << " kbps (" << (is_decrease ? "cut" : "ramp") << ", " << rebuild_codec_name
                          << " in place" << (capped_kbps != kbps ? std::format(", encoder setting {} kbps", capped_kbps) : std::string {}) << ")";
          return true;
        }
        const int64_t current_kbps = std::max<int64_t>(1, avcodec_session->avcodec_ctx->rc_max_rate / 1000);
        // 建立編碼器時碼率會被主機的 max_bitrate 夾過（rc_max_rate 是夾過的值），這裡要用同一把尺比：
        // 不夾的話目標高過上限時每次調整都算「差超過 10%」，重建出碼率一模一樣的編碼器，白送一張關鍵幀
        const int want_kbps = qsv_rebuild::rebuild_target_kbps(enc_kbps, config::video.max_bitrate, current_kbps);
        if (want_kbps == 0) {
          qsv_pending_kbps = 0;
          return true;  // 差不到 10%：維持目前的編碼器，當作已套用
        }
        // §REVIEW-1215 SV-R024：不修——這裡存的是換算後的編碼器設定值（目標×分頻÷更新率比），重建後被 encode_run 開頭
        // 寫進 config.bitrate，而 enc_setting_kbps 把 config.bitrate 當場次上限；半速（vr_enc_div=2）或換過更新率的 QuickSync
        // 場次重建後，之後往上調的碼率可能只送得出一部分。要改成存控制器目標、另留場次上限、重建後重新換算一次，
        // 動到 QSV 重建與 ABR 的整條路徑；只有 Intel QuickSync 的主機跑半速 VR 場次才驗得了（看 [VIPLE-ABR] quicksync
        // 重建行與實際送出碼率），手邊沒有。分頻 1 且沒換更新率時 enc_kbps 等於目標，不受影響。
        qsv_pending_kbps = want_kbps;
        BOOST_LOG(info) << "[VIPLE-ABR] " << rebuild_codec_name << ": " << kbps << " kbps needs an encoder rebuild (in-place change is not supported)";
        return true;
      }
      // §REVIEW-1219：不修——FFmpeg 的 *_nvenc 只要 bit_rate／rc_max_rate／rc_buffer_size 有變，nvenc.c 的 reconfig_encoder()
      // 就用寫死的 resetEncoder=1、forceIDR=1 重設，沒有選項可以關，編碼器的 handle 在 FFmpeg 的私有結構裡也拿不到；Linux 連結的是
      // 預編譯的 FFmpeg，帶不了補丁。所以這條路徑升、降碼率都是一張 IDR（Windows 原生 NVENC 改碼率不送 IDR），
      // 而且這一張是 FFmpeg 自己插的，不經 IDR 閘門。調降不能延後（壅塞時要盡快降）；回升在控制端合併成較少次
      // （§NVENC-FF-RAMP：上面發布 abr_signals::rate_change_forces_idr，stream.cpp 的 run_abr_aimd 照 nvenc_ff_ramp_policy.h 決定
      // 這一輪送不送。不可在這裡留值——applied 要維持「真的送出過的值」）。
      // 要根治只能讓 Linux 平面串流改走原生 NVENC（比照 platform/linux/nvenc_cuda.cpp）。
      if (avcodec_session && avcodec_session->avcodec_ctx) {
        auto &ctx = avcodec_session->avcodec_ctx;
        int64_t newBitrate = capped_kbps * 1000LL;
        ctx->bit_rate = newBitrate;
        ctx->rc_max_rate = newBitrate;
        // §REVIEW-1103：比照初始化——CBR_WITH_VBR 要讓 bit_rate≠rc_max_rate 維持 VBR 模擬 CBR，
        // 其他編碼器 rc_min_rate 要跟著改，否則留在舊值（降速後 min > max）
        if (encoder.flags & CBR_WITH_VBR) {
          ctx->bit_rate--;
        } else {
          ctx->rc_min_rate = newBitrate;
        }
        if (!(encoder.flags & NO_RC_BUF_LIMIT)) {
          ctx->rc_buffer_size = newBitrate / std::max(1, config.framerate);
        }
        abr_signals::enc_kbps.store(capped_kbps, std::memory_order_relaxed);
        BOOST_LOG(info) << "[VIPLE-ABR] AVCodec bitrate updated to " << kbps
                        << " kbps (" << (is_decrease ? "cut" : "ramp") << (div > 1 ? std::format(", encoder setting {} kbps for 1/{} rate", enc_kbps, div) : std::string {}) << ")";
        return true;
      }
      if (auto nvenc_session = dynamic_cast<nvenc_encode_session_t *>(session.get())) {
        auto nvenc_dev = nvenc_session->get_nvenc_device();
        if (nvenc_dev && nvenc_dev->nvenc) {
          // §VR F13：VR session 降碼也走平滑過渡（不 reset、不 IDR）；一幀大 IDR 在 VR
          // 就是一次明顯卡頓，恢復交給 intra refresh。2D 降碼同樣平滑（§LAT-2D 當年的 abr_cut_idr
          // 2026-12-30 覆測後移除，預設一直是關的）；升碼率也一樣，不送 IDR。
          const bool ok = nvenc_dev->nvenc->reconfigure_bitrate(enc_kbps, config.framerate, false);
          return ok;
        }
        return false;
      }
#if defined(VIPLE_VR_CUDA_DISPLAY)
      // §REVIEW-1204 U002#2：Linux VR 擷取的 session（NvencCuda）上面三個 dynamic_cast 都落空，以前直接走到最後的 return true：
      // 編碼器整場停在建立時的碼率（vr_abr_fast 時是 vr_abr_ceiling_kbps），last_applied_bitrate_kbps 卻記成新值。
      // 跟 Windows 的 VR NVENC 一樣平滑過渡（不 reset、不 IDR），半速時同樣交乘過分頻的 enc_kbps；驅動接受才回 true。
      if (const int linux_vr = platf::linux_vr::reconfigure_bitrate_if_ours(*session, enc_kbps); linux_vr != 1) {
        if (linux_vr != 0) {
          return false;  // NvencCuda 已印 [VIPLE-VR-LINUX] 失敗原因；呼叫端會留住上一個已套用的值
        }
        abr_signals::enc_kbps.store(enc_kbps, std::memory_order_relaxed);
        return true;
      }
#endif
      if (auto pyro_session = dynamic_cast<pyrowave::pyrowave_encode_session_t *>(session.get())) {
        // §VR-RATE-HZ：PyroWave 用實際的幀率算每張的上限；場次中途換過更新率時用換過的值
        pyro_session->reconfigure_bitrate(kbps, (vr_enc_hz_x10 > 0 ? (vr_enc_hz_x10 + 5) / 10 : config.framerate) / div);
        abr_signals::enc_kbps.store(kbps, std::memory_order_relaxed);
      }
      return true;
    };
    // §REVIEW-1204：編碼器在場次中途重建（解析度、HDR、擷取裝置改變）時，新的編碼器從場次建立時的碼率起跑；控制器的值沒變就
    // 不會重送，經 Tailscale 這類窄路徑等於突然跳回上限（VR 是 150 Mbps）。把上一個編碼器實際套用的值先套回去。
    // 改碼率要重建的編碼器有自己的重建路徑（上面的 qsv_rebuild_kbps）；Quick Sync 直接改過之後那個值是舊的，也要套。
    if (applied_kbps && *applied_kbps > 0 && *applied_kbps != last_applied_bitrate_kbps && (!rebuild_mode || (in_place && in_place->usable()))) {
      const int carry_kbps = *applied_kbps;
      if (apply_encoder_bitrate(carry_kbps, carry_kbps < last_applied_bitrate_kbps)) {
        BOOST_LOG(info) << "[VIPLE-ABR] rebuilt encoder continues at " << carry_kbps << " kbps (session start was " << last_applied_bitrate_kbps << ')';
        last_applied_bitrate_kbps = carry_kbps;
      }
    }
    // 編碼器在半速期間重建（解析度／格式變更）時，新的編碼器是照全速建立的：一開始就換算一次
    if (vr_state && (config.captureSource == 1 || config.captureSource == 2) && vr_state->rate_div() > 1) {
      vr_enc_div = vr_state->rate_div();
      apply_encoder_bitrate(last_applied_bitrate_kbps, false);
      // 第三輪審查 C13：重建後的編碼器從 session 建立時的碼率起跑（last_applied_bitrate_kbps＝config.bitrate），不是控制器
      // 目前的值；控制器的值沒變就不會重送。照實寫，不說「等控制器夾住」
      BOOST_LOG(info) << "[VIPLE-VR-RATE] encoder bitrate setting rescaled for 1/" << vr_enc_div << " rate (new encoder starts from the session bitrate "
                      << last_applied_bitrate_kbps << " kbps, setting " << std::min(last_applied_bitrate_kbps * vr_enc_div, config.bitrate)
                      << " kbps; the controller value is re-sent only when it changes)";
    }

    // §ENC-DUP（量測，行為不變）：2D 來源等滿一個幀間隔沒有新畫面就重編上一張（重複幀）；重複幀編碼期間才到的
    // 真畫面要等它編完才輪得到。這裡只數兩者各發生幾次，給「第一張重複幀要不要晚一點發」的評估用。
    // VR 來源另有 REPEATED 旗標的統計，不在這裡算。
    const bool enc_dup_track = config.captureSource == 0;
    uint32_t enc_dup_frames = 0;  // 這一段編了幾張（含重複幀）
    uint32_t enc_dup_count = 0;  // 其中等到逾時、重編上一張的
    uint32_t enc_dup_late = 0;  // 重複幀編完時已經有真畫面在等的
    auto enc_dup_log_at = std::chrono::steady_clock::now();

    // §LOGDROP-1127 [VIPLE-CAP]：2D 擷取端 10 秒統計（對照 VR 的 [VIPLE-VR-CAP]）。
    // 目的是把「主機跟不上（convert／encode 慢）」和「重複幀路徑慢」分開；只加統計，不改節拍。
    const bool cap_track = config.captureSource == 0;
    std::unique_ptr<pop_waker_t<std::remove_reference_t<decltype(*images)>>> pop_waker;  // §ENC-PACE：第一次用到才建
    std::chrono::steady_clock::time_point pop_anchor {};  // §ENC-PACE：上一次取得影像（或逾時）的時刻
    // §ENC-PACE-CAP（2026-11-29）：下一張重複幀最早可以送出的時刻。每送一張（真畫面或重複幀）往後推一個週期，
    // 真畫面照樣一到就編；重複幀要等到這個時刻。沒有它時，畫面更新率低於串流幀率的內容每兩張真畫面之間都會
    // 多補一張（匿名 log：要求 144 實收 188～193、要求 60 實收 63～72）。只管 2D；VR 的逾時是 100 ms，不受影響。
    std::chrono::steady_clock::time_point pop_budget {};
    const bool pop_cap = config.captureSource == 0;
    // §ENC-STILL：畫面不動時重複幀放慢（只有 stillFps＞0 的場次）。使用者自己設了最低張數就照他的
    const bool pop_desktop = pop_cap && !vr_state;
    still_pace::pace_t still {pop_desktop && config::video.minimum_fps_target <= 0.0 ? config.stillFps : 0, std::chrono::steady_clock::now()};
    still_pace::log_gate_t still_log;
    const auto still_activity = [&](const char *why) {
      const auto now = std::chrono::steady_clock::now();
      if (still.on_activity(now) && still_log.off()) {
        BOOST_LOG(info) << "[VIPLE-ENC-STILL] off f=" << frame_nr << " (" << why << "): slow for "
                        << std::chrono::duration_cast<std::chrono::milliseconds>(now - still.since()).count() << " ms, " << still.duplicates() << " duplicates";
      }
    };
    uint32_t cap_copied = 0;  // pop 到新影像的次數
    uint32_t cap_dup = 0;  // 逾時重編上一張的次數
    uint32_t cap_pop_timeout = 0;  // pop(max_frametime) 逾時的次數
    uint32_t cap_encoded = 0;  // 這 10 秒實際編出去的張數（算 fps）
    uint32_t cap_srv_mv = 0;  // 其中附了主機補幀向量的（§REVIEW-1224 P2-7）
    std::vector<double> cap_convert_ms;
    std::vector<double> cap_encode_ms;
    std::vector<double> cap_key_ms;  // cap_encode_ms 裡的關鍵幀（§REVIEW-1224 P4v-1：停頓不算它）
    auto cap_log_at = std::chrono::steady_clock::now();
    const auto cap_pct = [](std::vector<double> &v, double q) {
      if (v.empty()) {
        return 0.0;
      }
      std::sort(v.begin(), v.end());
      return v[std::min(v.size() - 1, static_cast<std::size_t>(q * (double) (v.size() - 1) + 0.5))];
    };
    // §LOG-TRIM：[VIPLE-CAP] 還沒印出去的累計（一到三個 10 秒視窗，都是同一種判定）
    struct {
      cap_verdict::verdict_e verdict = cap_verdict::verdict_e::unknown;
      double secs = 0;
      uint32_t copied = 0, dup = 0, pop_timeout = 0, encoded = 0, srv_mv = 0;
      int target = 0;
      bool event_driven = false;
      std::vector<double> convert_ms, encode_ms, key_ms;
    } cap_log;
    auto cap_log_last_printed = cap_verdict::verdict_e::unknown;
    const auto cap_log_flush = [&]() {
      if (cap_log.secs <= 0) {
        return;
      }
      // §REVIEW-1224 P4v-1：停頓的次數與最長的一次。轉色看絕對值；編碼看比這一行自己的中位數多多少（單張要多久跟尺寸、格式有關）。
      // cap_pct 會排序，stalls 要排過的
      const double convert_p50 = cap_pct(cap_log.convert_ms, 0.50), encode_p50 = cap_pct(cap_log.encode_ms, 0.50);
      std::sort(cap_log.key_ms.begin(), cap_log.key_ms.end());
      const auto convert_stalls = cap_verdict::stalls(cap_log.convert_ms, cap_verdict::stall_ms);
      const auto encode_stalls = cap_verdict::stalls(cap_log.encode_ms, encode_p50 + cap_verdict::stall_ms, cap_log.key_ms);
      BOOST_LOG(info) << "[VIPLE-CAP] " << std::lround(cap_log.secs) << "s: copied=" << cap_log.copied
                      << " dup=" << cap_log.dup
                      << " popTimeout=" << cap_log.pop_timeout
                      << " convertMs p50/p95=" << std::format("{:.2f}", convert_p50) << '/' << std::format("{:.2f}", cap_pct(cap_log.convert_ms, 0.95))
                      << " encodeMs p50/p95=" << std::format("{:.2f}", encode_p50) << '/' << std::format("{:.2f}", cap_pct(cap_log.encode_ms, 0.95))
                      << " fps=" << std::format("{:.1f}", cap_log.encoded / cap_log.secs)
                      << " target=" << cap_log.target << " eventDriven=" << (cap_log.event_driven ? 1 : 0)
                      << " verdict=" << cap_verdict::name(cap_log.verdict)
                      << " stalls convert=" << convert_stalls.count << '/' << std::format("{:.1f}", convert_stalls.max_ms)
                      << "ms encode=" << encode_stalls.count << '/' << std::format("{:.1f}", encode_stalls.max_ms) << "ms"
                      << " srvMv=" << cap_log.srv_mv;
      cap_log_last_printed = cap_log.verdict;
      cap_log = {};
    };
    // 編碼迴圈有好幾個出口：還沒印的累計在離開時印掉，場次最後半分鐘的數字才不會不見
    const auto cap_log_guard = util::fail_guard(cap_log_flush);

    while (true) {
      // Break out of the encoding loop if any of the following are true:
      // a) The stream is ending
      // b) Sunshine is quitting
      // c) The capture side is waiting to reinit and we've encoded at least one frame
      //
      // If we have to reinit before we have received any captured frames, we will encode
      // the blank dummy frame just to let Moonlight know that we're alive.
      if (shutdown_event->peek() || !images->running() || (reinit_event.peek() && frame_nr > 1)) {
        break;
      }

      // §HOST-STALL：這一輪各段的時間點（重複幀 pull 不到新影像時只有 encode 段）
      bool frame_new_image = false;
      bool frame_bitrate_changed = false;
      std::int64_t frame_present_ns = 0;
      std::int64_t frame_ready_ns = 0;
      std::int64_t frame_convert_end_ns = 0;

      bool requested_idr_frame = false;
      bool refs_invalidated = false;  // 這一輪作廢過參考，要有下一張 client 才接得回來
      // §P2：這一輪 host 自己排了一張 IDR、而且已經記進 idr_recent（下面的閘門同一輪又放行時不重複記）
      bool host_idr_noted = false;
      // 審查 11-20：這一輪 RFI 退回的 IDR 發生在壅塞提示存在時——同一輪到的 client 請求由它代替，不另外延後補送
      bool host_idr_covers = false;

      while (invalidate_ref_frames_events->peek()) {
        if (auto frames = invalidate_ref_frames_events->pop(0ms)) {
          BOOST_LOG(info) << "[VIPLE-QLOG] REF-INVAL f=" << frame_nr
            << " [" << frames->first << "," << frames->second << "]";
          // §P2：NVENC 的 RFI 做不到（參考幀已經不在 DPB）時會退回 IDR，這張不經閘門、以前也不算進「最近送了幾張」，
          // 丟包連發的判斷因此偏樂觀（RFI 啟用的 client 在遠端路徑上常走這裡）。只記進 idr_recent；last_idr_emit 不動，
          // client 接著要的 IDR 不會因此多等。VR 沒有人讀 idr_recent，不記。
          auto nvenc_rfi = idr_fast ? dynamic_cast<nvenc_encode_session_t *>(session.get()) : nullptr;
          const bool idr_was_pending = nvenc_rfi && nvenc_rfi->idr_pending();
          session->invalidate_ref_frames(frames->first, frames->second);
          refs_invalidated = true;
          if (nvenc_rfi && !idr_was_pending && nvenc_rfi->idr_pending()) {
            if (!host_idr_noted) {
              idr_note_emit(std::chrono::steady_clock::now());
              host_idr_noted = true;
            }
            // 審查 11-20：有壅塞提示（長間隔）時，這一張就當成延後中那個請求的恢復點——不取消的話間隔到期後會再補
            // 一張，第二張大幀排進同一條塞住的佇列。last_idr_emit 仍然不動：這一張丟了，client 再要時照原本的期限
            // 放行或重新延後。沒有提示（平常的 250 ms 快速路徑）時不取消，行為與以前相同。
            if (abr_cong::host_idr_cancels_deferred(abr_cong::idr_hint_load(std::chrono::steady_clock::now()))) {
              host_idr_covers = true;
            }
            const bool drop_deferred = host_idr_covers && idr_deferred;
            if (drop_deferred) {
              idr_deferred = false;
            }
            BOOST_LOG(info) << "[VIPLE-QLOG] IDR-HOST f=" << frame_nr << " (RFI fell back to IDR, counted as a recent IDR"
                            << (drop_deferred ? ", congested: deferred request dropped)" : ")");
          }
        }
      }

      idr_bitrate_kbps = last_applied_bitrate_kbps;
      if (idr_events->peek()) {
        requested_idr_frame = true;
        idr_events->pop();
        // §QLOG: IDR 被 idr_events 觸發（來自 AIMD / client 請求 / §K.14 外的其他路徑）
        // §LOGDROP-1127：例行請求降到 debug（真正的 IDR-EMIT 仍留在 info）
        BOOST_LOG(debug) << "[VIPLE-QLOG] IDR-REQ via idr_events f=" << frame_nr;
      }

      if (requested_idr_frame) {
        // VipleStream: §S.19 cooldown gate (see top of run() for rationale).
        auto now = std::chrono::steady_clock::now();
        const bool calm = idr_calm(now);
        const auto gap = idr_gap(now);  // §P2：沒有壅塞提示時＝calm ? 250 ms : 冷卻（原本的式子）
        // 審查 11-21：開場、或這個 encoder 還沒送過非開場 IDR，不看 gap。gap 可能被上一場的壅塞提示拉到 6 秒，
        // 而 last_idr_emit 初值只退一個冷卻，第一張會被延後最多 4.5 秒。
        const bool opening_idr = frame_nr == 1;
        const bool time_ok = now >= last_idr_emit + gap;
        const bool first_gate_bypass = !opening_idr && !idr_emitted_once && !time_ok;
        if (frame_nr == 1 || !idr_emitted_once || time_ok) {
          session->request_idr_frame();
          idr_deferred = false;
          // §IDR-OPEN：f=1 是 capture() 開場自己要的那一張（frame_nr 跨 encoder 重建累加，1 只出現在 session 的第一個
          // encoder）。這時 client 的解碼器還沒建好、一定解不到；讓它啟動冷卻的話，client 建好解碼器後要的第一張 IDR
          // 會落在冷卻裡被丟掉（2D 1.5 s）。冷卻要擋的是丟包時成串的請求，不是 host 自己發的這一張。
          if (!opening_idr) {
            last_idr_emit = now;
            idr_emitted_once = true;  // 審查 11-21：非開場 IDR 已送出
            if (!host_idr_noted) {  // §P2：同一張（RFI 退回的 IDR）已經記過
              idr_note_emit(now);
            }
          }
          BOOST_LOG(info) << "[VIPLE-QLOG] IDR-EMIT f=" << frame_nr
                          << (opening_idr ? " (opening, cooldown not started)" :
                              first_gate_bypass ? " (first, gate bypassed)" :
                              " (cooldown OK)");
          if (vr_state) {
            // idr_events 的來源：起播、client 的 IDR 要求、recovery=idr 的 LOSS
            BOOST_LOG(info) << "[VIPLE-VR-ENC] idr reason=request f=" << frame_nr;
            if (vr_idr_retry_pending) {
              // 等 cooldown 補送的那一張 IDR 被這一張取代了（它本身就是完整的恢復點）：不清掉的話 cooldown
              // 到期後會再多送一張
              vr_idr_retry_pending = false;
              vr_wave.start(1, VIPLE_VR_REFRESH_IDR);
            }
          }
        }
        else {
          requested_idr_frame = false;  // suppress for this iteration; client will re-request
          if (idr_fast && host_idr_covers) {
            // 這一幀已經會是 IDR（RFI 退回的那一張），而且現在是壅塞中的長間隔：不再排一張延後補送的
            BOOST_LOG(info) << "[VIPLE-QLOG] IDR-DEFER skipped f=" << frame_nr << " (congested, the RFI fallback IDR of this frame covers the request)";
          } else if (idr_fast) {
            if (!idr_deferred) {
              BOOST_LOG(info) << "[VIPLE-QLOG] IDR-DEFER f=" << frame_nr << " ("
                              << std::chrono::duration_cast<std::chrono::milliseconds>(now - last_idr_emit).count() << " ms after the last one, "
                              << (idr_congested ? "congested" : calm ? "calm" : "burst") << ", gap " << gap.count() << " ms)";
            }
            idr_deferred = true;  // §IDR-FAST：間隔一到就補送
          } else {
            BOOST_LOG(info) << "[VIPLE-QLOG] IDR-SUPPRESS f=" << frame_nr << " (cooldown active)";
          }
        }
      }
      if (idr_deferred && !requested_idr_frame) {
        const auto now = std::chrono::steady_clock::now();
        // 間隔每一輪重算：等待期間變成丟包連發就改等 1500 ms；§P2 壅塞提示出現或消失也在這裡跟著變
        if (now >= last_idr_emit + idr_gap(now)) {
          session->request_idr_frame();
          requested_idr_frame = true;
          last_idr_emit = now;
          idr_emitted_once = true;  // 審查 11-21：非開場 IDR 已送出
          idr_note_emit(now);  // 這一幀若已是 RFI 退回的 IDR（已記過），idr_note_emit 依幀號略過
          idr_deferred = false;
          BOOST_LOG(info) << "[VIPLE-QLOG] IDR-EMIT f=" << frame_nr << " (deferred request)";
        }
      }

      // VipleStream 2.0 §VR：LOSS 觸發的 intra-refresh wave（control 執行緒 raise mail::vr_refresh，
      // 值是 wave 長度）。成功 → 下一幀起 N 幀是 wave；encoder 做不到 → 改送 IDR（套 VR cooldown）。
      if (vr_state && vr_refresh_events->peek()) {
        if (auto wave_frames = vr_refresh_events->pop(0ms)) {
          const int frames = std::clamp(*wave_frames, 1, 255);
          // §VR-AV1-LOSS（2026-12-03）：頭盔上 AV1 的 VR 場次靠 intra refresh 波恢復不了（12-03 配戴，畫面一路花到結束），
          // 所以 AV1 的 LOSS 用 IDR 當恢復點，照樣套下面的 VR cooldown。一張卡的 VR 現在預設就是 AV1（§VR-AV1-DEFAULT），
          // 靠的就是這一條加上 client 在 IDR 到之前停送。調校用設定 vr_av1_recovery = wave 可以退回用波（已知會壞，只當對照）；
          // 要整個改回 HEVC 是 client 的「影像編碼」、主機網頁的「AV1 Support」或 vr_av1 = disabled（vr/vr_av1_policy.h）。
          // 政策用這一場協商時的值（client 的 recovery 與 lossHold 也是那時定的），不重讀全域設定
          const bool wave_needs_idr = ::vr::loss_wave_needs_idr(config.videoFormat == 2, vr_state->negotiated().av1_recovery);
          // §VR-RFI（2026-12-08）：這一場協商成「作廢參考」——下一張改參考丟張之前那張，一張就是恢復點（長度 1 的 wave）。
          // 做不到（範圍超過參考緩衝、編碼器不支援）就走下面的 IDR；不退回多張的波，因為 client 拿到的波長是 1。
          const bool rfi = vr_state->negotiated().rfi;
          bool rfi_done = false;
          if (rfi && !requested_idr_frame) {
            if (const auto first = vr_state->take_rfi_first()) {
              rfi_done = session->vr_invalidate_refs(*first);
              const auto now = std::chrono::steady_clock::now();
              if (vr_rfi_log_last == std::chrono::steady_clock::time_point {} || now - vr_rfi_log_last >= 1s) {
                BOOST_LOG(info) << "[VIPLE-VR-RFI] f=" << frame_nr << " first lost=" << *first << " span=" << (uint32_t) ((uint32_t) frame_nr - *first)
                                << (rfi_done ? " -> references invalidated"sv : " -> not possible, IDR instead"sv)
                                << " (+" << vr_rfi_log_suppressed << " suppressed)";
                vr_rfi_log_last = now;
                vr_rfi_log_suppressed = 0;
              } else {
                ++vr_rfi_log_suppressed;
              }
            }
          }
          if (requested_idr_frame) {
            // 這一幀本來就要送 IDR：IDR 本身就是完整的恢復點，當成長度 1 的 wave
            vr_wave.start(1, VIPLE_VR_REFRESH_IDR);
          } else if (rfi_done) {
            vr_wave.start(1, VIPLE_VR_REFRESH_LOSS, true);
          } else if (!rfi && !wave_needs_idr && session->request_intra_refresh(frames)) {
            vr_wave.start(frames, VIPLE_VR_REFRESH_LOSS);
          } else {
            auto now = std::chrono::steady_clock::now();
            // §VR-AV1-IDR-FAST：原本一律等 300 ms 冷卻；AV1 lossHold 的 client 在這段時間整個定格（頭盔實測 271～318 ms）
            const int gap_ms = vr_loss_idr.gap_ms(vr_ms(now), (int) idr_cooldown.count());
            const auto since_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(now - last_idr_emit).count();
            if (::vr::loss_idr::may_emit(since_ms, gap_ms)) {
              session->request_idr_frame();
              requested_idr_frame = true;
              last_idr_emit = now;
              idr_emitted_once = true;  // 審查 11-21：非開場 IDR 已送出
              vr_loss_idr.note(vr_ms(now));
              vr_wave.start(1, VIPLE_VR_REFRESH_IDR);
              BOOST_LOG(info) << "[VIPLE-VR-ENC] idr reason=refresh-fallback f=" << frame_nr
                              << (rfi ? " (reference invalidation not possible)"sv : wave_needs_idr ? " (AV1 recovers with an IDR)"sv : " (encoder has no intra refresh)"sv)
                              << " gap=" << gap_ms << "ms since=" << since_ms << "ms";
            } else {
              // LOSS handler 已經回過 REFRESH_START，放棄會讓 client 空等 1 秒：間隔一到就補送
              // IDR（wave 維持 pending，期間的 LOSS 一律吸收）
              vr_idr_retry_pending = true;
              BOOST_LOG(info) << "[VIPLE-VR-ENC] idr reason=refresh-fallback deferred f=" << frame_nr << " (VR cooldown active: gap=" << gap_ms
                              << "ms since=" << since_ms << "ms" << (gap_ms <= ::vr::loss_idr::kFastGapMs ? ""sv : ", burst"sv) << ')';
            }
          }
        }
      }
      if (vr_state && vr_idr_retry_pending && !requested_idr_frame) {
        auto now = std::chrono::steady_clock::now();
        // §VR-AV1-IDR-FAST：補送與立即判斷用同一個間隔（每一輪重算：等待期間變成連發就改等 100 ms）
        const int gap_ms = vr_loss_idr.gap_ms(vr_ms(now), (int) idr_cooldown.count());
        const auto since_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(now - last_idr_emit).count();
        if (::vr::loss_idr::may_emit(since_ms, gap_ms)) {
          session->request_idr_frame();
          requested_idr_frame = true;
          last_idr_emit = now;
          idr_emitted_once = true;  // 審查 11-21：非開場 IDR 已送出
          vr_idr_retry_pending = false;
          vr_loss_idr.note(vr_ms(now));
          vr_wave.start(1, VIPLE_VR_REFRESH_IDR);
          BOOST_LOG(info) << "[VIPLE-VR-ENC] idr reason=refresh-fallback-retry f=" << frame_nr << " gap=" << gap_ms << "ms since=" << since_ms << "ms";
        }
      }
      // 這一輪的 wave 決定已定案：之後才到的 LOSS 最早從下一幀開始。LOSS handler 用它當
      // REFRESH_START.startFrame，估計值因此幾乎總是精確（encode 後也會再設一次）
      // §REVIEW-1111：半速（分頻 > 1）時先不發布。等影像的那段有一半會「等到了又跳過」（不編碼、幀號不前進），
      // 這時下一輪的 wave 其實從同一個幀號開始；先發布了 +1，等待期間到的 LOSS 就把起點多報一幀，client 等不到
      // 對得上的 REFRESH_DONE，一秒後再要一波。少報一幀 client 可以接受，多報不行，所以半速時留到確定要編才發布。
      // =2 與 =1 同一條半速規則：分頻 > 1 時先不發布，等下面確定要編再發布。=0 與 =1 的條件結果不變。
      if (vr_state && ((config.captureSource != 1 && config.captureSource != 2) || vr_state->rate_div() <= 1)) {
        vr_state->set_next_frame((uint32_t) frame_nr + 1);
      }

      // VipleStream: Adaptive Bitrate — apply new bitrate from control thread
      // §ABR-RAMP：依方向決定 IDR 策略——降速（擁塞救援）reset + forceIDR
      // 快速收斂；回升平滑過渡不打斷畫面（修掉舊版回升路上每步閃 IDR）。
      if (bitrate_events->peek()) {
        if (auto newBitrateKbps = bitrate_events->pop(0ms)) {
          bool isDecrease = *newBitrateKbps < last_applied_bitrate_kbps;
          if (apply_encoder_bitrate(*newBitrateKbps, isDecrease)) {
            last_applied_bitrate_kbps = *newBitrateKbps;
            frame_bitrate_changed = true;  // §HOST-STALL
            // §ENC-STILL：換碼率會強制 IDR 的編碼器（Linux 的 FFmpeg nvenc），新的關鍵幀比較糊，要照原速補
            if (abr_signals::rate_change_forces_idr.load(std::memory_order_relaxed)) {
              still_activity("key frame");
            }
            if (applied_kbps) {
              *applied_kbps = last_applied_bitrate_kbps;  // 編碼器重建時從這裡接著跑
            }
          } else {
            BOOST_LOG(warning) << "[VIPLE-ABR] encoder did not take " << *newBitrateKbps << " kbps - keeping "
                               << last_applied_bitrate_kbps << " kbps as the applied value";
          }
        }
      }
      // §QSV-ABR／§ABR-REBUILD：到時間就用最後一個待套用的碼率重建（離開 encode_run，外層迴圈會照 *qsv_rebuild_kbps 建新的編碼器）
      // 12-16：回升改成夠大一步才重建（qsv_rebuild_policy.h），不再每一步都重建。
      if (rebuild_mode && qsv_rebuild::due(in_place && in_place->usable() ? in_place->kbps() : config.bitrate, qsv_pending_kbps, (long) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - encoder_created_at).count())) {
        *qsv_rebuild_kbps = qsv_pending_kbps;
        BOOST_LOG(info) << "[VIPLE-ABR] " << rebuild_codec_name << ": rebuilding the encoder at " << qsv_pending_kbps << " kbps";
        return;
      }

      // §VIEW-PHASE：觀看端回報的等待（約每秒一則）轉交給擷取端政策狀態機。
      // event 只留最新一則，編碼執行緒每圈取走一次；VR／事件驅動場次協商本來就排除，直接丟棄不套用。
      if (view_phase_events->peek()) {
        if (auto vp = view_phase_events->pop(0ms)) {
          if (desktop_fps_path && !vr_state) {
            disp->on_view_phase_report(*vp, (std::uint64_t) (uintptr_t) channel_data);
          }
        }
      }

      // VipleStream: Dynamic FPS change — apply new framerate from client (FRUC toggle)
      // §FPS-CHANGE（2026-12-14）：桌面（非事件驅動）擷取另走下面的 apply_desktop_fps_change，事件驅動（VR）維持原本的路徑。
      if (fps_events->peek() && desktop_fps_path && !vr_state) {
        if (auto newFps = fps_events->pop(0ms); newFps && *newFps > 0) {
          if (!apply_desktop_fps_change(*newFps)) {
            return;  // 這個編碼器不能就地改：用新幀率重建（外層迴圈照 fps_state 建）
          }
        }
      } else if (fps_events->peek()) {
        if (auto newFps = fps_events->pop(0ms)) {
          if (*newFps > 0) {
            int oldFps = config.framerate;
            config.framerate = *newFps;
            // §FRUC-SRV-FPS：事件驅動擷取的平面場次也走這裡；向量預算照新的幀率（這條路不改 framerateX100）
            session->set_flat_mv_fps(*newFps);

            // Update capture timing
            double new_fps_target = (disp->is_event_driven() ? 1 : config.framerate);
            double new_min_fps = (config::video.minimum_fps_target > 0.0) ? config::video.minimum_fps_target : new_fps_target;
            max_frametime = std::chrono::duration<double, std::milli> {1000.0 / new_min_fps};

            // Update encoder timebase and framerate
            auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(session.get());
            if (avcodec_session && avcodec_session->avcodec_ctx) {
              auto &ctx = avcodec_session->avcodec_ctx;
              avcodec_session->param_sets.reset();  // §SF-PARAMSETS-HRD：VUI 的時間欄位會變
              ctx->time_base = AVRational {1, config.framerate};
              ctx->framerate = AVRational {config.framerate, 1};

              // Update rc_buffer_size for the new framerate
              if (!(encoder.flags & NO_RC_BUF_LIMIT)) {
                ctx->rc_buffer_size = ctx->bit_rate / std::max(1, config.framerate);
              }

              BOOST_LOG(info) << "[VIPLE-FPS] Encoder framerate updated: " << oldFps << " -> " << *newFps << " fps";
            } else if (auto pyro_session = dynamic_cast<pyrowave::pyrowave_encode_session_t *>(session.get())) {
              pyro_session->reconfigure_fps(*newFps);
            } else if (auto nvenc_session = dynamic_cast<nvenc_encode_session_t *>(session.get())) {
              // §REVIEW-1118B：只有整數幀率的桌面 NVENC 才改 frameRateNum 與擷取節拍。
              // VR（事件驅動）與 framerateX100 維持原本的路徑：編碼器幀率不動，下面照舊只警告。
              // 重設失敗也不改擷取節拍，否則擷取變快、編碼器仍用舊幀率算每一張的預算，位元率會變得更大。
              if (disp->is_event_driven() || config.framerateX100 > 0) {
                BOOST_LOG(warning) << "[VIPLE-FPS] Non-avcodec encoder (e.g. NVENC): framerate change may require stream restart. "
                                   << "Capture timing updated: " << oldFps << " -> " << *newFps << " fps";
              } else if (nvenc_session->reconfigure_framerate(*newFps)) {
                disp->set_client_frame_rate(*newFps);
                BOOST_LOG(info) << "[VIPLE-FPS] NVENC frame rate updated: " << oldFps << " -> " << *newFps << " fps";
              } else {
                BOOST_LOG(warning) << "[VIPLE-FPS] NVENC frame rate reconfigure failed, capture pacing left unchanged: "
                                   << oldFps << " -> " << *newFps << " fps";
              }
            } else {
              BOOST_LOG(warning) << "[VIPLE-FPS] Non-avcodec encoder (e.g. NVENC): framerate change may require stream restart. "
                                 << "Capture timing updated: " << oldFps << " -> " << *newFps << " fps";
            }
          }
        }
      }

      std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
      bool vr_repeated = true;  // M1b S1-08（§C.4）：這一幀沒有 pop 到新影像（逾時重編上一張）
      bool enc_dup_this = false;  // §ENC-DUP：這一張是等到逾時才重編的（要了 IDR 而不等影像的那種不算）
      std::shared_ptr<platf::img_t> active_img;  // §VR-FRUC-SRV：持有至 encode() 返回，避免並行 MV 讀取期間 capture_texture 歸還被覆寫

      if (requested_idr_frame || idr_noted_frame == frame_nr) {  // 後者：作廢參考退回的、降碼時一起送的
        still_activity("key frame");
      }
      const auto pop_now = std::chrono::steady_clock::now();
      const bool was_slow = still.is_slow();
      const auto pop_period = still.period(std::chrono::duration_cast<std::chrono::steady_clock::duration>(max_frametime), pop_now);
      if (still.is_slow() && !was_slow && still_log.on(pop_now)) {
        BOOST_LOG(info) << "[VIPLE-ENC-STILL] on f=" << frame_nr << ": no new image for " << still_pace::k_quiet.count() << " ms, duplicates every "
                        << std::chrono::duration_cast<std::chrono::milliseconds>(pop_period).count() << " ms instead of " << std::format("{:.1f}", max_frametime.count())
                        << " ms (+" << still_log.skipped << " suppressed)";
      }
      // §REVIEW-1224 P10-8：重複幀的間隔很長時，作廢參考之後也馬上重編一張；等下一張重複幀的話，client 要多停最多 1 秒
      const bool resend_now = requested_idr_frame || (refs_invalidated && pop_desktop && still_pace::is_long(pop_period));

      // Encode at a minimum FPS to avoid image quality issues with static content
      if (!resend_now || images->peek()) {
        // §ENC-PACE：準時的逾時（見 pop_waker_t）；pop(max_frametime) 在 MinGW 一律被拉長到約 16 ms
        // 以「上一次取得影像（新的或逾時）的時刻」為基準排下一個 deadline：從「編完之後」才算會把編碼時間加進週期
        // （實測 144 fps 要求只出 99.6 fps＝6.94＋2.84 ms）。超過一個週期沒回來（編碼更久）就從現在算，不追趕。
        auto pop_deadline = pop_anchor + pop_period;
        if (pop_cap && pop_budget > pop_deadline) {
          pop_deadline = pop_budget;  // §ENC-PACE-CAP：前面多送過一張，這次的重複幀往後挪
        }
        if (pop_anchor == std::chrono::steady_clock::time_point {} || pop_deadline < pop_now || pop_deadline > pop_now + (pop_cap ? 2 * pop_period : pop_period)) {
          pop_deadline = pop_now + pop_period;
        }
        if (!pop_waker) {
          pop_waker = std::make_unique<pop_waker_t<std::remove_reference_t<decltype(*images)>>>(&*images);
        }
        // §REVIEW-1224 P10-8：間隔很長時（事件驅動的擷取是 1 秒）分段等，中途有關鍵幀、作廢參考、換碼率、換張數的要求或要結束時
        // 就回到迴圈開頭先處理；這些要求在開頭都會取走，不會一直繞圈
        bool interrupted = false;
        auto img = still_pace::pop(
          *images,
          pop_deadline,
          pop_desktop ? pop_period : std::chrono::steady_clock::duration::zero(),
          [&](std::chrono::steady_clock::time_point at) {
            pop_waker->arm(at);
          },
          [&]() {
            const auto now = std::chrono::steady_clock::now();
            return idr_events->peek() || invalidate_ref_frames_events->peek() || bitrate_events->peek() || fps_events->peek() || view_phase_events->peek() ||
                   shutdown_event->peek() || (reinit_event.peek() && frame_nr > 1) ||
                   (idr_deferred && now >= last_idr_emit + idr_gap(now));
          },
          interrupted
        );
        if (interrupted) {
          pop_anchor = pop_deadline - pop_period;  // 處理完接著等原本那個時刻，要求一直來也不會把重複幀往後推
          continue;
        }
        if (img) {
          const auto img_ready_tp = std::chrono::steady_clock::now();
          pop_anchor = img_ready_tp;
          frame_ready_ns = host_stall::to_ns(img_ready_tp);
        } else {
          pop_anchor = pop_deadline;
        }
        if (pop_cap) {
          // 欠的量最多記兩個週期：真畫面比串流幀率還快時不會一路累積，畫面一停重複幀很快就接上
          pop_budget = std::max(pop_budget, pop_anchor) + pop_period;
          if (pop_budget > pop_anchor + 2 * pop_period) {
            pop_budget = pop_anchor + 2 * pop_period;
          }
        }
        if (img) {
          // §VR-RATE-AUTO（2026-11-08）：串流中途降成半速時，driver 照原本的更新率出幀，這裡每 div 張只編一張。
          // 跳過的那張不編碼、不送、不佔幀號（client 收到的幀號照樣連續），下一輪等下一張
          if (vr_state && (config.captureSource == 1 || config.captureSource == 2)) {
            int vr_rate_applied = 0;
            const int64_t vr_img_ns = img->frame_timestamp ? std::chrono::duration_cast<std::chrono::nanoseconds>(img->frame_timestamp->time_since_epoch()).count() : 0;
            // §VR-RATE-HZ：場次中途換過更新率時，driver 出幀的週期是換過的那個值（分頻的跳幀門檻與碼率換算都要跟著）
            const int vr_live_hz = std::max(1, vr_state->live_hz());
            const int64_t vr_cap_period_ns = config.framerate > 0 ? 1'000'000'000ll / vr_live_hz : 0;
            if (const int hz_x10 = vr_state->refresh().changed() ? vr_state->refresh().live_hz_x10() : 0; hz_x10 != vr_enc_hz_x10) {
              vr_enc_hz_x10 = hz_x10;
              if (apply_encoder_bitrate(last_applied_bitrate_kbps, false)) {
                frame_bitrate_changed = true;  // §HOST-STALL
              }
              BOOST_LOG(info) << "[VIPLE-VR-HZ] encoder bitrate setting rescaled for " << vr_live_hz << " Hz (encoder created at "
                              << config.framerate << " fps; target " << last_applied_bitrate_kbps << " kbps, setting "
                              << ::vr::refresh::enc_setting_kbps(last_applied_bitrate_kbps, config.bitrate, config.framerate * 10, vr_enc_hz_x10, vr_enc_div)
                              << " kbps) from f=" << frame_nr;
            }
            const bool vr_rate_skip = vr_state->rate_skip_image((uint32_t) frame_nr, vr_rate_applied, vr_img_ns, vr_cap_period_ns);
            // §VR-HALF-STRIDE：這張新影像餵給半速節拍判斷（分頻取 rate_skip_image 套用後的值）。stride=2 之後遊戲只會每兩格
            // 產一張，送出間隔回到平均兩格——rate_skip_image 的門檻是「距上一張送出不到 (2·div−1)/2 個週期就丟」
            //（div=2 時 1.5 格），平均間隔兩格不會誤丟，所以跳幀規則不用改。指令由 bridge 寫 PaceCmd（值沒變不重寫共享區，
            // 遊戲重新開始時 pace_open 清掉的值也會在下一張補寫）；走 SteamVR driver 的場次 bridge 不動作。
            {
              const uint32_t stride_want = vr_half_stride.on_image(vr_state->rate_div(), vr_img_ns, vr_live_hz);
              (void) ::vr::bridge::set_pace_stride(stride_want);
              if (stride_want != vr_half_stride_prev) {
                BOOST_LOG(info) << "[VIPLE-VR-RT-PACE] half-rate stride -> " << stride_want << " (game "
                                << std::format("{:.1f}", vr_half_stride.measured_fps()) << " fps, panel " << vr_live_hz << " Hz, div "
                                << vr_state->rate_div() << ")"
                                << (stride_want == 2 ? " releasing xrWaitFrame every 2 panel periods" : " back to every panel period");
                vr_half_stride_prev = stride_want;
              }
            }
            // §PERF-1113：把這次的結果發布給擷取端（display_vr_t::capture 在複製之前先用同一條規則判斷）。
            // 先寫時間、再寫分頻：擷取端看到新的分頻時，時間一定已經是「套用當下那一張」或更新的值；
            // 讀到較舊的時間只會讓它少丟（照舊交到這裡判斷），不會多丟。
            if (!vr_rate_skip && vr_img_ns > 0) {
              vr_rate_pub_last_sent_ns.store(vr_img_ns, std::memory_order_relaxed);
            }
            vr_rate_pub_div.store(vr_state->rate_div(), std::memory_order_relaxed);
            if (vr_rate_applied != 0) {
              BOOST_LOG(info) << "[VIPLE-VR-RATE] applied div=" << vr_rate_applied << " from f=" << frame_nr
                              << " (stream " << vr_live_hz / vr_rate_applied << " fps, skipped so far " << vr_state->rate_skipped() << ")";
              if (vr_rate_applied != vr_enc_div) {
                // §VR-RATE-ENC：分頻變了，編碼器的設定值跟著換算（平滑過渡，不重設、不要 IDR）
                vr_enc_div = vr_rate_applied;
                if (apply_encoder_bitrate(last_applied_bitrate_kbps, false)) {
                  frame_bitrate_changed = true;  // §HOST-STALL
                }
                BOOST_LOG(info) << "[VIPLE-VR-RATE] encoder bitrate setting rescaled for 1/" << vr_enc_div << " rate (target "
                                << last_applied_bitrate_kbps << " kbps)";
                // 第三輪審查 C11／C13：目標高過半速送得出的量時，分頻變動的這一次印一行（不再每次調碼率都印）。
                // 有控制器（vr_abr_fast）時它下一輪會把上限夾到 config.bitrate ÷ div；沒有時半速期間實際最多只送得出這麼多
                if (vr_enc_div > 1 && last_applied_bitrate_kbps > config.bitrate / vr_enc_div) {
                  BOOST_LOG(info) << "[VIPLE-VR-RATE] target " << last_applied_bitrate_kbps << " kbps is above what 1/" << vr_enc_div
                                  << " rate can send (" << config.bitrate / vr_enc_div << " kbps): "
                                  << (config::vr.abr_fast ? "the controller caps it on its next tick (<= 500 ms)" :
                                                            "no controller caps it (vr_abr_fast off), output is limited for the whole half-rate period");
                }
              }
            }
            // §REVIEW-1215 R024：不修——這一輪已排定 IDR 時照樣跳過（IDR 由下一張編出，on_idr_encoded 的記帳會差一輪）；
            // 改成不跳會讓半速場次連續送出兩張、打亂 client 補幀靠的固定節拍，要真頭盔半速場次實測才能動。
            if (vr_rate_skip) {
              continue;
            }
            vr_state->set_next_frame((uint32_t) frame_nr + 1);  // §REVIEW-1111：這張確定要編了
          }
          still_activity("new image");
          frame_timestamp = img->frame_timestamp;
          frame_new_image = true;
          if (frame_timestamp) {
            frame_present_ns = host_stall::to_ns(*frame_timestamp);
          }
          vr_repeated = false;
          if (carry_img && config.captureSource == 0) {
            // §ENC-REBUILD-CARRY：編碼器重建時從這一張接著。桌面擷取都帶，含事件驅動的 portal／KWin 虛擬螢幕
            // （§ABR-REBUILD 之後 vaapi／vulkan 改碼率也會重建；靜止桌面上事件驅動的擷取不會再送新影像，
            // 不帶的話新編碼器只有全黑的佔位圖）。VR 來源（1／2）不帶
            *carry_img = img;
          }
          if (config.captureSource == 1 || config.captureSource == 2) {
            vr_last_img_meta = img->vr;  // §C.4：display_vr_t／display_palvr_t 帶來的 renderPose／epoch
          }
          if (cap_track) {
            ++cap_copied;
          }
          // §VR-MV-HALF：只要「半速時的向量」的場次，全速期間交 0：估計器這一張不估、不送，並把上一張參考作廢
          // （切到半速後的第一張沒有參考，只送歸零標記；第二張起才有向量）。其他場次照舊交編碼分頻
          if (const int mv_div = ::vr::mv_half::stage_div(vr_mv_half_only, vr_enc_div); mv_div != vr_mv_div) {
            if (vr_mv_half_only) {
              BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] half-rate-only vectors: "
                              << (::vr::mv_half::idle(mv_div) ? "off (stream at full rate, nothing estimated or sent)" :
                                                                "on (stream at half rate, starting without a reference)")
                              << " from f=" << frame_nr << " div=" << vr_enc_div;
            }
            vr_mv_div = mv_div;
          }
          session->set_vr_mv_enc_div(vr_mv_div);
          session->set_vr_mv_live_fps(vr_state ? vr_state->live_hz() : 0);  // §VR-MODES
          session->set_vr_mv_video_kbps(last_applied_bitrate_kbps);
          active_img = img;
          const auto convert_t0 = std::chrono::steady_clock::now();
          if (session->convert(*img)) {
            BOOST_LOG(error) << "Could not convert image"sv;
            return;
          }
          const auto convert_end_tp = std::chrono::steady_clock::now();
          frame_convert_end_ns = host_stall::to_ns(convert_end_tp);
          input_ready = true;
          if (cap_track) {
            cap_convert_ms.push_back(std::chrono::duration<double, std::milli>(convert_end_tp - convert_t0).count());
          }
        } else if (!images->running()) {
          break;
        } else {
          enc_dup_this = true;
          still.on_duplicate();
          if (cap_track) {
            ++cap_dup;
            ++cap_pop_timeout;
          }
        }
      }

      // §REVIEW-1224 P11-2：開場時在佇列裡的那張真影像沒有拿到，輸入還是空的
      if (!input_ready && !load_placeholder()) {
        return;
      }

      // VipleStream §K.14: 開機 IDR 重試。第一個 IDR frame 在 BBR
      // slow-start 階段發送時 cwnd 可能不足，導致 client 端部分
      // datagram 丟失而無法組裝完整 IDR。15 frame 後（30fps 下
      // ≈500ms）cwnd 已充分爬升，自動送出第二個 IDR 確保 client
      // 收到完整關鍵幀。配合 §K.14 的握手後 cwnd 重設使用。
      // 為什麼還要看 idr_emitted_once：client 的 IDR 若在第 16 幀前已由閘門送出，這裡再無條件補一張，
      // 開場約 120 ms 內會編成三張關鍵幀。開場那張（frame 1）不設這個旗標，沒有 client 請求時重試照舊。
      // idr_emitted_once 是這個 encode_run（一個 encoder 生命期）的區域變數，與上面的閘門是同一個 session。
      if (frame_nr == STARTUP_IDR_RETRY_FRAME && !idr_emitted_once) {
        session->request_idr_frame();
        // §IDR-OPEN：這一張也是 host 自己重送的，不更新 last_idr_emit——原本會把冷卻從第 16 幀重新起算，
        // client 這時才建好解碼器的話，第一個請求又被壓一整個冷卻。
        BOOST_LOG(info) << "[VIPLE-IDR] §K.14 startup IDR retry at frame " << frame_nr;
        if (vr_state) {
          // §REVIEW-1215 SV-R024：不修——這一張開機重送的 IDR 沒有呼叫 on_idr_encoded；補上會改變 §VR-RFI 場次丟包恢復的記帳（之後的 LOSS 被當成已由 IDR 吸收），要頭盔場次才驗得了。
          BOOST_LOG(info) << "[VIPLE-VR-ENC] idr reason=startup-retry f=" << frame_nr;
        }
      } else if (frame_nr == STARTUP_IDR_RETRY_FRAME) {
        BOOST_LOG(info) << "[VIPLE-IDR] §K.14 startup IDR retry skipped at frame " << frame_nr
                        << " (a client-requested IDR was already sent)";
      }

      // VipleStream 2.0 §VR：encode 之前取最新的 tracking 樣本，連同 wave 狀態一起帶進這一幀
      // 的 packet。frame_nr 就是線上的 NV_VIDEO_PACKET.frameIndex（NVENC 的 outputTimeStamp
      // 與 avcodec 的 pts 都是它），所以 wave 的起點直接用它。
      vr_frame_meta_t vr_meta {};
      if (vr_state) {
        if (config.captureSource == 1 || config.captureSource == 2) {
          // M1b S1-08（§C.4）：pcvr 用擷取端的 descriptor（img->vr）。=2 是 palvr，同一份 meta。wave 欄位在下面疊加。
          // 逾時重編上一張時加 REPEATED；還沒有任何幀的 metadata 時標 POSE_FALLBACK。
          if (vr_last_img_meta) {
            vr_meta = *vr_last_img_meta;
            // §VR-GAME-MV：每一張擷取影像附帶的 MV 只隨該幀送一次；逾時重編（vr_repeated）時絕不重送上一張用過的 MV
            vr_last_img_meta->game_mv.reset();
            vr_last_img_meta->game_mv_meta.repeat_marker = false;  // §VR-GAMEMV-HOLD：逾時重編不送重送標記
            vr_last_img_meta->mv_seq_pending = false;  // §PALVR-LATE-MV：晚到補送只登記第一次送出的那張
            if (::vr::mv_half::idle(vr_mv_div)) {
              // §VR-MV-HALF：全速期間遊戲自己給的向量也不送（頭盔這時不補幀），線上和沒協商向量的場次一樣
              vr_meta.game_mv.reset();
              vr_meta.game_mv_meta.repeat_marker = false;
              vr_meta.mv_seq_pending = false;
            }
            if (vr_repeated) {
              vr_meta.flags |= VIPLE_VR_FF_REPEATED;
              vr_meta.game_mv_meta.repeat_marker = false;
              vr_meta.mv_seq_pending = false;
            }
          } else {
            vr_meta.valid = false;
            vr_meta.flags = VIPLE_VR_FF_POSE_FALLBACK;
          }
          vr_state->count_frame((vr_meta.flags & VIPLE_VR_FF_ECHO_MATCHED) != 0);
        } else {
          vr_fill_pose(*vr_state, vr_meta);  // stub：維持 M1a 的回聲
        }
        if (requested_idr_frame) {
          vr_state->on_idr_encoded((uint32_t) frame_nr);  // §VR-RFI：IDR 涵蓋之前所有丟張（非 rfi 場次不做事）
        }
        if (vr_wave.remaining > 0) {
          vr_meta.in_wave = true;
          vr_meta.wave_start = vr_wave.first;
          vr_meta.wave_done = (vr_wave.remaining == 1);
          vr_meta.wave_len = vr_wave.len;
          vr_meta.wave_reason = vr_wave.reason;
          vr_meta.ref_invalidated = vr_wave.rfi;
          if (vr_wave.first) {
            vr_state->on_wave_begin((uint32_t) frame_nr, vr_wave.len, vr_wave.reason);

            // wave 是稀疏事件，但重度掉包時可能一秒好幾波：每秒最多一行
            const auto now = std::chrono::steady_clock::now();
            if (vr_wave_log_last == std::chrono::steady_clock::time_point {} || now - vr_wave_log_last >= 1s) {
              BOOST_LOG(info) << "[VIPLE-VR-ENC] refresh wave f=" << frame_nr
                              << " cnt=" << (int) vr_wave.len
                              << " reason=" << (vr_wave.reason == VIPLE_VR_REFRESH_IDR ? "idr"sv : "loss"sv)
                              << " (+" << vr_wave_log_suppressed << " suppressed)";
              vr_wave_log_last = now;
              vr_wave_log_suppressed = 0;
            } else {
              ++vr_wave_log_suppressed;
            }
          }
        }
      }

      // §HOST-STALL：這一張的編碼端時間點與事件（各編碼路徑會在封包進佇列前發布；
      // 沒有新影像（重複幀、重送、補關鍵幀）時 present／ready／convert 一律歸零，不沿用上一張）
      const int frame_fps_div = (vr_state && (config.captureSource == 1 || config.captureSource == 2)) ? std::max(1, vr_enc_div) : 1;
      const auto frame_period_ns = host_stall::frame_period_ns(config.framerate, config.framerateX100, frame_fps_div);
      t_encode_stall = host_stall::make_encode_pending(host_stall_log, frame_new_image, frame_present_ns, frame_ready_ns,
                                                       frame_convert_end_ns, frame_period_ns, last_applied_bitrate_kbps,
                                                       frame_bitrate_changed, vr_state && !vr_meta.valid);

      const auto encode_t0 = std::chrono::steady_clock::now();
      // §CONTENT-FPS：這一張進編碼器前先餵一次（新畫面或逾時重編的重複幀都算，frame_new_image
      // 是 pop 的結果），控制器說要換幀率就立刻用 reconfigure_framerate 改（VBV 一起重算、
      // 不 reset、不送 IDR）。client 用 fps_events 改了目標幀率時 config.framerate 已在這圈
      // 前面被改掉（就地改成功時編碼器也跟著改了），控制器在這裡重新開始量測。
      if (!content_fps_disabled) {
        if (auto *content_nvenc = dynamic_cast<nvenc_encode_session_t *>(session.get()); !content_nvenc) {
          content_fps_disabled = true;  // session 已不是 NVENC（例如 Linux 開場退回 FFmpeg）
        } else {
          if (content_fps_ctrl.target_fps() != config.framerate) {
            content_fps_ctrl.reset(config.framerate);
            content_fps_applied_fps = config.framerate;
          }
          const auto content_now_us = std::chrono::duration_cast<std::chrono::microseconds>(encode_t0.time_since_epoch()).count();
          const int content_want_fps = content_fps_ctrl.feed(content_now_us, frame_new_image);
          if (content_want_fps != content_fps_applied_fps) {
            if (content_nvenc->reconfigure_framerate(content_want_fps)) {
              ++content_fps_switch_total;
              if (content_fps_log_at == std::chrono::steady_clock::time_point {} || encode_t0 - content_fps_log_at >= 10s) {
                BOOST_LOG(info) << "[VIPLE-CONTENT-FPS] encoder fps " << content_fps_applied_fps << " -> " << content_want_fps
                                << " (target " << config.framerate << " fps, new content " << content_fps_ctrl.content_in_last_sec()
                                << "/s, switches=" << content_fps_switch_total
                                << (content_fps_switch_suppressed ? std::format(" (+{} suppressed)", content_fps_switch_suppressed) : std::string {}) << ')';
                content_fps_log_at = encode_t0;
                content_fps_switch_suppressed = 0;
              } else {
                ++content_fps_switch_suppressed;
              }
              content_fps_applied_fps = content_want_fps;
            } else {
              // 驅動拒絕就不要每張重試：這一場維持目前的編碼器幀率，行為回到原本的樣子
              BOOST_LOG(warning) << "[VIPLE-CONTENT-FPS] encoder fps " << content_fps_applied_fps << " -> " << content_want_fps
                                 << " rejected by NVENC; content fps follow disabled for this encoder";
              content_fps_disabled = true;
            }
          }
        }
      }
      session->last_encode = {};
      bool encoded_ok = encode(frame_nr, *session, packets, channel_data, frame_timestamp, vr_state ? &vr_meta : nullptr) == 0;
#if defined(__linux__) && !defined(__FreeBSD__)
      if (!encoded_ok && opening_frame) {
        auto *retry_img = active_img ? active_img.get() : opening_img.get();
        if (flat_nvenc_fallback_session(session, disp.get(), encoder, config, retry_img)) {
          encoded_ok = encode(frame_nr, *session, packets, channel_data, frame_timestamp, vr_state ? &vr_meta : nullptr) == 0;
        }
      }
#endif
      if (!encoded_ok) {
        BOOST_LOG(error) << "Could not encode video packet"sv;
        // §REVIEW-1224 P1-1：直接改過碼率或幀率的編碼器編不出來，就用改過的值重建一個。馬上離開：這個編碼器不能再送
        if (const int kbps = in_place ? in_place->on_failure() : 0; kbps > 0) {
          *qsv_rebuild_kbps = kbps;
          BOOST_LOG(warning) << "[VIPLE-ABR] " << rebuild_codec_name << ": the encoder failed after an in-place change to " << kbps << " kbps @" << config.framerate
                             << " fps (" << in_place->failures() << " of " << qsv_rebuild::kInPlaceFailLimit << ")"
                             << (in_place->failures() >= qsv_rebuild::kInPlaceFailLimit ? "; from now on every change rebuilds it" : "; rebuilding it at that rate");
        }
        return;
      }
      // §HOST-STALL：各編碼路徑（avcodec／NVENC／Linux VR／PyroWave）都在 encode() 返回前、封包進佇列前
      // 自己發布並把 published 設成 true；這裡只留給沒有自己發布的路徑當後備，不能蓋掉已發布的那張
      const auto encode_end_tp = std::chrono::steady_clock::now();
      // §VR-DUAL-AUTO：延遲樣本（終點＝編碼完成＝encode() 返回的這一刻；起點＝這一張回聲姿態
      // 被主機發布的時刻，定義見 vr_dualgpu_latency.h）。兩條擷取路徑都在這同一個點量，
      // 終點定義一致。對不到姿態（echo_published_ns＝0）、重編的舊張（REPEATED）不列入。
      // 時刻換成 vr_clock 的 ns：Windows 是 QPC tick 換算（ticks_to_ns）、Linux 是
      // CLOCK_MONOTONIC ns 本身（頻率 1e9），與起點的單位相同。
      // 一卡一眼的 encode() 可能只是交出工作，由工作執行緒自己記（age_noted_by_worker）。
      if (vr_state && !t_encode_stall.age_noted_by_worker) {
        ::vr::dualgpu_latency::note_encoded(vr_meta.echo_published_ns, (vr_meta.flags & VIPLE_VR_FF_ECHO_MATCHED) != 0,
                                            (vr_meta.flags & VIPLE_VR_FF_REPEATED) != 0,
                                            ::vr::clk::ticks_to_ns(platf::vr_clock_ticks(), platf::vr_clock_frequency()));
      }
      if (!t_encode_stall.published) {
        host_stall::publish_encode(t_encode_stall, frame_nr, host_stall::to_ns(encode_t0), host_stall::to_ns(encode_end_tp));
      }
      if (in_place) {
        const auto *const avcodec_session = dynamic_cast<avcodec_encode_session_t *>(session.get());
        if (in_place->on_encoded(avcodec_session && avcodec_session->own_key_frame)) {
          host_idr_sent("the driver added an IDR after an in-place rate change");
          still_activity("key frame");
        }
        if (fps_state && desktop_fps_path) {
          fps_state->good_fps = fps_state->fps;
          fps_state->good_x100 = fps_state->x100;
        }
      }
      ++frame_nr;
      opening_frame = false;
      opening_img.reset();
      active_img.reset();
      if (cap_track) {
        cap_encode_ms.push_back(std::chrono::duration<double, std::milli>(encode_end_tp - encode_t0).count());
        if (session->last_encode.key_frame) {
          cap_key_ms.push_back(cap_encode_ms.back());
        }
        cap_srv_mv += session->last_encode.flat_mv ? 1 : 0;
        ++cap_encoded;
      }

      if (enc_dup_track) {
        ++enc_dup_frames;
        if (enc_dup_this) {
          ++enc_dup_count;
          // 緊接在編碼之後看：這時已經有影像在等，就是重複幀編碼期間到的
          if (images->peek()) {
            ++enc_dup_late;
          }
        }
        // 有重複幀時每 30 秒一行；完全沒有時每 60 秒一行（win 是這一行涵蓋的實際時間，算每秒次數用它）
        // §LOGDROP-1127：有重複幀的期間原本 5 秒一行，靜態場次占比很高，改成 30 秒。
        const auto enc_dup_now = std::chrono::steady_clock::now();
        if (enc_dup_now - enc_dup_log_at >= (enc_dup_count ? 30s : 60s)) {
          BOOST_LOG(info) << "[VIPLE-ENC-DUP] win=" << std::chrono::duration_cast<std::chrono::milliseconds>(enc_dup_now - enc_dup_log_at).count()
                          << "ms frames=" << enc_dup_frames << " dups=" << enc_dup_count << " lateBehindDup=" << enc_dup_late
                          << " wait=" << max_frametime.count() << "ms";
          enc_dup_frames = enc_dup_count = enc_dup_late = 0;
          enc_dup_log_at = enc_dup_now;
        }
      }

      // §LOGDROP-1127 [VIPLE-CAP]：2D 擷取端 10 秒統計（copied／dup／popTimeout／convert／encode／fps）。
      // 和 VR 的 [VIPLE-VR-CAP] 同一種寫法，讓「主機跟不上」與「重複幀路徑慢」分得開。
      if (cap_track) {
        const auto cap_now = std::chrono::steady_clock::now();
        const auto cap_window = cap_now - cap_log_at;
        if (cap_window >= 10s) {
          const double secs = std::max(0.001, std::chrono::duration<double>(cap_window).count());
          // §SRV-LIMIT（2026-12-13）：把這個視窗判成「新畫面不足／編碼跟不上／編碼迴圈卡住／正常」，經 0x5511 告訴 client。
          // 匿名 log 的 SERVER_LIMITED 全來自事件驅動擷取的 Linux host（不補重複幀），client 自己分不出是內容慢還是主機慢。
          // 分位數要在下面的 log 之前算（cap_pct 會排序，結果相同）。
          const double cap_busy_p95 = cap_pct(cap_convert_ms, 0.95) + cap_pct(cap_encode_ms, 0.95);
          const bool cap_event_driven = disp->is_event_driven();
          cap_verdict::input_t cap_in;
          cap_in.window_s = secs;
          cap_in.target_fps = config.framerate;
          cap_in.copied = cap_copied;
          cap_in.dup = cap_dup;
          cap_in.encoded = cap_encoded;
          cap_in.busy_p95_ms = cap_busy_p95;
          cap_in.event_driven = cap_event_driven;
          const auto cap_v = cap_verdict::classify(cap_in);
          {
            cap_verdict::status_t st;
            st.verdict = static_cast<std::uint8_t>(cap_v);
            st.flags = cap_event_driven ? cap_verdict::flag_event_driven : 0;
            st.target_fps = static_cast<std::uint16_t>(std::clamp(config.framerate, 0, 65535));
            st.new_fps_x10 = cap_verdict::fps_x10(cap_copied, secs);
            st.sent_fps_x10 = cap_verdict::fps_x10(cap_encoded, secs);
            st.busy_p95_x10 = cap_verdict::ms_x10(cap_busy_p95);
            cap_status_events->raise(st);
          }
          // §LOG-TRIM（2026-12-23）：判定（與 0x5511）仍每 10 秒一次；log 在判定沒變而且不是主機的問題時三個視窗併成一行
          if (cap_log.verdict != cap_v) {
            cap_log_flush();  // 判定變了：先把前一種的累計印掉，兩種不混在同一行
          }
          cap_log.verdict = cap_v;
          cap_log.secs += secs;
          cap_log.copied += cap_copied;
          cap_log.dup += cap_dup;
          cap_log.pop_timeout += cap_pop_timeout;
          cap_log.encoded += cap_encoded;
          cap_log.srv_mv += cap_srv_mv;
          cap_log.target = config.framerate;
          cap_log.event_driven = cap_event_driven;
          cap_log.convert_ms.insert(cap_log.convert_ms.end(), cap_convert_ms.begin(), cap_convert_ms.end());
          cap_log.encode_ms.insert(cap_log.encode_ms.end(), cap_encode_ms.begin(), cap_encode_ms.end());
          cap_log.key_ms.insert(cap_log.key_ms.end(), cap_key_ms.begin(), cap_key_ms.end());
          if (cap_verdict::log_now(cap_log_last_printed, cap_v, cap_log.secs)) {
            cap_log_flush();
          }
          cap_copied = cap_dup = cap_pop_timeout = cap_encoded = cap_srv_mv = 0;
          cap_convert_ms.clear();
          cap_encode_ms.clear();
          cap_key_ms.clear();
          cap_log_at = cap_now;
        }
      }

      if (vr_state) {
        vr_state->set_next_frame((uint32_t) frame_nr);
      }

      if (vr_state && vr_wave.remaining > 0) {
        vr_wave.first = false;
        if (--vr_wave.remaining == 0) {
          vr_state->on_wave_end();
        }
      }

      session->request_normal_frame();

      // While streaming check to see if the mouse is present and enable Mouse Keys to force the cursor to appear.
      // This is useful for KVM switch scenarios where mouse may disappear during streaming.
      // [VIPLE-PERF] Throttle to once per ~5 seconds — mouse presence doesn't
      // change at frame rate and GetSystemMetrics is a syscall per invocation.
      {
        static thread_local std::chrono::steady_clock::time_point s_lastMouseKeyCheck{};
        auto now_mk = std::chrono::steady_clock::now();
        if (now_mk - s_lastMouseKeyCheck >= 5s) {
          platf::enable_mouse_keys();
          s_lastMouseKeyCheck = now_mk;
        }
      }
    }
  }

  input::touch_port_t make_port(platf::display_t *display, const config_t &config) {
    float wd = display->width;
    float hd = display->height;

    float wt = config.width;
    float ht = config.height;

    if (wd <= 0.0f || hd <= 0.0f) {
      return {};
    }

    auto scalar = std::fminf(wt / wd, ht / hd);
    if (scalar <= 0.0f) {
      scalar = 1.0f;
    }

    // we initialize scalar_tpcoords and logical dimensions to default values in case they are not set (non-KMS)
    float scalar_tpcoords = 1.0f;
    int display_env_logical_width = 0;
    int display_env_logical_height = 0;
    if (display->logical_width && display->logical_height && display->env_logical_width && display->env_logical_height) {
      float lwd = display->logical_width;
      float lhd = display->logical_height;
      scalar_tpcoords = std::fminf(wd / lwd, hd / lhd);
      display_env_logical_width = display->env_logical_width;
      display_env_logical_height = display->env_logical_height;
    }

    auto w2 = scalar * wd;
    auto h2 = scalar * hd;

    auto offsetX = (config.width - w2) * 0.5f;
    auto offsetY = (config.height - h2) * 0.5f;

    return input::touch_port_t {
      {
        display->offset_x,
        display->offset_y,
        config.width,
        config.height,
      },
      display->env_width,
      display->env_height,
      offsetX,
      offsetY,
      1.0f / scalar,
      scalar_tpcoords,
      display_env_logical_width,
      display_env_logical_height
    };
  }

  std::unique_ptr<platf::encode_device_t> make_encode_device(platf::display_t &disp, const encoder_t &encoder, const config_t &config) {
    std::unique_ptr<platf::encode_device_t> result;

    auto colorspace = colorspace_from_client_config(config, disp.is_hdr());

    if (config.videoFormat == 3) {
      BOOST_LOG(info) << "Creating encoder [pyrowave]";
      result = std::make_unique<pyrowave::pyrowave_encode_device_t>();
      result->colorspace = colorspace;
      return result;
    }

    platf::pix_fmt_e pix_fmt;
    if (config.chromaSamplingType == 1) {
      // YUV 4:4:4
      if (!(encoder.flags & YUV444_SUPPORT)) {
        // Encoder can't support YUV 4:4:4 regardless of hardware capabilities
        return {};
      }
      pix_fmt = (colorspace.bit_depth == 10) ?
                  encoder.platform_formats->pix_fmt_yuv444_10bit :
                  encoder.platform_formats->pix_fmt_yuv444_8bit;
    } else {
      // YUV 4:2:0
      pix_fmt = (colorspace.bit_depth == 10) ?
                  encoder.platform_formats->pix_fmt_10bit :
                  encoder.platform_formats->pix_fmt_8bit;
    }

    {
      auto encoder_name = encoder.codec_from_config(config).name;

      BOOST_LOG(info) << "Creating encoder " << logging::bracket(encoder_name);

      auto color_coding = colorspace.colorspace == colorspace_e::bt2020    ? "HDR (Rec. 2020 + SMPTE 2084 PQ)" :
                          colorspace.colorspace == colorspace_e::rec601    ? "SDR (Rec. 601)" :
                          colorspace.colorspace == colorspace_e::rec709    ? "SDR (Rec. 709)" :
                          colorspace.colorspace == colorspace_e::bt2020sdr ? "SDR (Rec. 2020)" :
                                                                             "unknown";

      BOOST_LOG(info) << "Color coding: " << color_coding;
      BOOST_LOG(info) << "Color depth: " << colorspace.bit_depth << "-bit";
      BOOST_LOG(info) << "Color range: " << (colorspace.full_range ? "JPEG" : "MPEG");
    }

#if defined(VIPLE_VR_CUDA_DISPLAY)
    // Linux VR 編碼裝置不是 avcodec／NVENC 工廠建的。不要在這裡 return：下面的 if (result) 還要寫 colorspace
    // 與已協商的 vr_mv_*（§VR-FRUC-SRV）。平面向量那段只看 captureSource == 0，VR 場次不會進去。
    if (platf::linux_vr::is_linux_vr_display(disp)) {
      result = platf::linux_vr::try_make_encode_device(disp, config);
    } else
#endif
    if (dynamic_cast<const encoder_platform_formats_avcodec *>(encoder.platform_formats.get())) {
      result = disp.make_avcodec_encode_device(pix_fmt);
    } else if (dynamic_cast<const encoder_platform_formats_nvenc *>(encoder.platform_formats.get())) {
      result = disp.make_nvenc_encode_device(pix_fmt);
    }

    if (result) {
      result->colorspace = colorspace;
      // §FLAT-FRUC-SRV：平面桌面擷取（不是 VR）且編碼為 H.264／HEVC／AV1 才算向量（AV1 包成 OBU_PADDING，H.264/HEVC 包成 SEI）
      if (config.flatFrucSrv && config.captureSource == 0 && (config.videoFormat == 0 || config.videoFormat == 1 || config.videoFormat == 2)) {
        result->flat_mv_codec = config.videoFormat;
        // §FLAT-MV-LAYOUT：記錄編碼輸出尺寸以便在等比置中黑邊補零向量格；
        // Linux 的 vulkan 編碼器直接吃 dmabuf（vk_vram_t、rgb2yuv.comp）時採直接拉伸無黑邊，維持 0（不補格），
        // 退回軟體 sws 上傳時會在 make_avcodec_encode_session 改設成輸出尺寸。
        if (encoder.name != "vulkan"sv) {
          result->flat_mv_enc_w = config.width;
          result->flat_mv_enc_h = config.height;
        }
        // §FLAT-FRUC-SRV-IGPU：內顯單獨跑時 1080p 每張約 4 ms（2.1.109 起），但遊戲把它吃滿時會排隊、也會拖慢遊戲，
        // 所以內顯與大桌面先縮一半再估（§FLAT-MV-HALF），格子用 32 px；真的還超支由 estimator 再加粗或停用。
        // 其餘走原本的 16／32 px 規則。要不要縮由 estimator 看實際拿到的畫面與顯示卡決定，這裡只先給格子大小。
        const bool igpu = disp.is_integrated_gpu();
        result->flat_mv_gpu_integrated = igpu;
        result->flat_mv_cell_log2 = flat_fruc_gpu::initial_cell_log2(flat_fruc_gpu::half_input(igpu, disp.width, disp.height), config.bitrate);
        result->flat_mv_fps = fruc_srv_auto::session_fps(config.framerate, config.framerateX100);
        result->flat_mv_open_fps = config.flatFrucOpenFps;
        // 診斷用（模擬慢主機）：只在 sunshine.conf 明確設定時生效，正式預設 0。
        result->flat_mv_test_delay_ms = config::video.flat_fruc_srv_test_delay_ms;
        result->flat_mv_test_delay_secs = config::video.flat_fruc_srv_test_delay_secs;
        const char *codec_name = config.videoFormat == 2 ? "AV1" : (config.videoFormat == 1 ? "HEVC" : "H.264");
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] this session computes motion vectors on the server (codec="sv
                        << codec_name << ", cell="sv << (1 << result->flat_mv_cell_log2) << " px, gpu="sv
                        << (igpu ? "integrated" : "discrete") << ", budget="sv << (1000.0 / std::max(1, result->flat_mv_fps)) << " ms)"sv;
      } else if (config.flatFrucSrv) {
        BOOST_LOG(info) << "[VIPLE-FRUC-SRV] requested but not available for this session (codec="sv << config.videoFormat
                        << " captureSource="sv << config.captureSource << "); the client switches to the full frame rate"sv;
      }
      // §VR-FRUC-SRV：VR 場次且 client 協商了 vrSrvFruc=1 時於 Windows GPU 計算扣旋轉殘差 MV
      if ((config.captureSource == 1 || config.captureSource == 2) &&
          config::vr.fruc_srv != config::vr_t::fruc_srv_e::disabled) {
        if (auto vr_state = ::vr::active(); vr_state && vr_state->negotiated().srv_fruc) {
          const auto &np = vr_state->negotiated().params;
          result->vr_mv_mode = (config::vr.fruc_srv == config::vr_t::fruc_srv_e::force_image) ? 2 : 1;
          result->vr_mv_fps = np.hz > 0 ? np.hz : config.framerate;
          result->vr_mv_tile_w = np.tile_w;
          result->vr_mv_tile_h = np.tile_h;
          result->vr_mv_fovea_pct = vr_state->negotiated().tiles() ? 100 : np.fovea;
          result->vr_mv_fovea_inset_u0 = np.fovea_inset_u0;
          result->vr_mv_tan_w = std::max(0.5f, (static_cast<float>(std::abs(np.fov[0]) + std::abs(np.fov[1]))) / 10000.0f);
          result->vr_mv_tan_h = std::max(0.5f, (static_cast<float>(std::abs(np.fov[2]) + std::abs(np.fov[3]))) / 10000.0f);
          result->vr_mv_ipd_m = std::clamp(static_cast<float>(np.ipd) / 100000.0f, 0.0f, 0.1f);
          const auto fov_ctr = [](float a, float b) {
            return (a + b) > 1e-6f ? std::clamp(a / (a + b), 0.05f, 0.95f) : 0.5f;
          };
          result->vr_mv_cx_l = fov_ctr(static_cast<float>(std::abs(np.fov[0])), static_cast<float>(std::abs(np.fov[1])));
          result->vr_mv_cy_l = fov_ctr(static_cast<float>(std::abs(np.fov[2])), static_cast<float>(std::abs(np.fov[3])));
          result->vr_mv_cx_r = fov_ctr(static_cast<float>(std::abs(np.fov[4])), static_cast<float>(std::abs(np.fov[5])));
          result->vr_mv_cy_r = fov_ctr(static_cast<float>(std::abs(np.fov[6])), static_cast<float>(std::abs(np.fov[7])));
          result->vr_mv_test_delay_ms = config::vr.fruc_srv_test_delay_ms;
          result->vr_mv_test_delay_secs = config::vr.fruc_srv_test_delay_secs;
          BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] session enabled (mode=" << result->vr_mv_mode
                          << " fps=" << result->vr_mv_fps
                          << " tiles=" << result->vr_mv_tile_w << "x" << result->vr_mv_tile_h
                          << " fovTan=" << result->vr_mv_tan_w << "x" << result->vr_mv_tan_h << ")"
                          // §VR-MV-HALF：只在半速時才算、才送的場次多這一段（其他場次這一行和以前一樣）
                          << (vr_state->negotiated().mv_half ? " half-rate only (idle until the stream rate is divided)" : "");
        }
      }
    }

#if defined(__linux__) && !defined(__FreeBSD__)
    // Linux＋NVIDIA 平面串流在能力齊全時走原生 CUDA NVENC；不符合時 maybe_wrap 原樣交回 FFmpeg 裝置。
    if (result && encoder.name == "nvenc"sv) {
      // §FLAT-NVENC：HDR 場次的原生路徑要跟 FFmpeg 路徑一樣把 display 的靜態中繼資料寫進 IDR 的 SEI／OBU。
      SS_HDR_METADATA hdr_metadata {};
      const SS_HDR_METADATA *hdr_metadata_ptr = nullptr;
      if (colorspace_is_hdr(colorspace) && config.videoFormat != 0 && disp.get_hdr_metadata(hdr_metadata)) {
        hdr_metadata_ptr = &hdr_metadata;
      }
      result = platf::flat_nvenc::maybe_wrap(std::move(result), config, disp.width, disp.height, disp.offset_x, disp.offset_y, hdr_metadata_ptr);
      // §FLAT-NVENC-444：4:4:4 一定要是真的原生包裝，絕不把 FFmpeg 裝置帶進場
      if (result && config.chromaSamplingType == 1 && !platf::flat_nvenc::is_native(result.get())) {
        platf::flat_nvenc::log_failed_reason("yuv444-native-required", config.streamCapture);
        result.reset();
      }
    }
#endif

    return result;
  }

  std::optional<sync_session_t> make_synced_session(platf::display_t *disp, const encoder_t &encoder, platf::img_t &img, sync_session_ctx_t &ctx) {
    sync_session_t encode_session;

    encode_session.ctx = &ctx;

    auto encode_device = make_encode_device(*disp, encoder, ctx.config);
    if (!encode_device) {
      return std::nullopt;
    }

    // absolute mouse coordinates require that the dimensions of the screen are known
    ctx.touch_port_events->raise(make_port(disp, ctx.config));

    // Update client with our current HDR display state
    hdr_info_t hdr_info = std::make_unique<hdr_info_raw_t>(false);
    if (colorspace_is_hdr(encode_device->colorspace)) {
      if (disp->get_hdr_metadata(hdr_info->metadata)) {
        hdr_info->enabled = true;
      } else {
        BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      }
    }
    ctx.hdr_events->raise(std::move(hdr_info));

    auto session = make_encode_session(disp, encoder, ctx.config, img.width, img.height, std::move(encode_device));
    if (!session) {
      return std::nullopt;
    }

    // Load the initial image to prepare for encoding
    if (session->convert(img)) {
      BOOST_LOG(error) << "Could not convert initial image"sv;
      return std::nullopt;
    }

    encode_session.session = std::move(session);

    return encode_session;
  }

  encode_e encode_run_sync(
    const encoder_t &encoder,
    std::vector<std::unique_ptr<sync_session_ctx_t>> &synced_session_ctxs,
    encode_session_ctx_queue_t &encode_session_ctx_queue,
    std::vector<std::string> &display_names,
    int &display_p
  ) {
    // §HOST-STALL：和 encode_run 一樣，離開這條編碼執行緒的工作時清掉這執行緒的 pending，不留下指向場次的記錄器
    auto &t_encode_stall = host_stall::current_encode;
    t_encode_stall = {};
    const auto host_stall_guard = util::fail_guard([&]() {
      t_encode_stall = {};
    });
    std::shared_ptr<platf::display_t> disp;

    auto switch_display_event = mail::man->event<int>(mail::switch_display);

    if (synced_session_ctxs.empty()) {
      auto ctx = encode_session_ctx_queue.pop();
      if (!ctx) {
        return encode_e::ok;
      }

      synced_session_ctxs.emplace_back(std::make_unique<sync_session_ctx_t>(std::move(*ctx)));
    }

    // M1b S1-08（§C.4）：同步擷取路徑不支援 VR（Windows 一律走非同步 captureThread，走不到這裡；防呆）
    if (synced_session_ctxs.front()->config.captureSource == 1) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] sync capture path does not support captureSource=1"sv;
      return encode_e::error;
    }
    if (synced_session_ctxs.front()->config.captureSource == 2) {
      BOOST_LOG(error) << "[VIPLE-PALVR] sync capture path does not support captureSource=2"sv;
      return encode_e::error;
    }

    while (encode_session_ctx_queue.running()) {
      // Refresh display names since a display removal might have caused the reinitialization
      refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);

      // Process any pending display switch with the new list of displays
      if (switch_display_event->peek()) {
        display_p = std::clamp(*switch_display_event->pop(), 0, (int) display_names.size() - 1);
      }

      // reset_display() will sleep between retries
      reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], synced_session_ctxs.front()->config);
      if (disp) {
        break;
      }
    }

    if (!disp) {
      return encode_e::error;
    }

    auto img = disp->alloc_img();
    if (!img || disp->dummy_img(img.get())) {
      return encode_e::error;
    }

    std::vector<sync_session_t> synced_sessions;
    for (auto &ctx : synced_session_ctxs) {
      auto synced_session = make_synced_session(disp.get(), encoder, *img, *ctx);
      if (!synced_session) {
        return encode_e::error;
      }

      synced_sessions.emplace_back(std::move(*synced_session));
    }

    auto ec = platf::capture_e::ok;
    while (encode_session_ctx_queue.running()) {
      auto push_captured_image_callback = [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) -> bool {
        // §HOST-STALL：擷取端交付這張影像的時刻（只有真的新影像才算；重複幀／逾時不算且清空時間點）
        const auto capture_ready_tp = frame_captured ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        const std::int64_t capture_ready_ns = frame_captured ? host_stall::to_ns(capture_ready_tp) : 0;
        while (encode_session_ctx_queue.peek()) {
          auto encode_session_ctx = encode_session_ctx_queue.pop();
          if (!encode_session_ctx) {
            return false;
          }

          synced_session_ctxs.emplace_back(std::make_unique<sync_session_ctx_t>(std::move(*encode_session_ctx)));

          auto encode_session = make_synced_session(disp.get(), encoder, *img, *synced_session_ctxs.back());
          if (!encode_session) {
            ec = platf::capture_e::error;
            return false;
          }

          synced_sessions.emplace_back(std::move(*encode_session));
        }

        KITTY_WHILE_LOOP(auto pos = std::begin(synced_sessions), pos != std::end(synced_sessions), {
          auto ctx = pos->ctx;
          if (ctx->shutdown_event->peek()) {
            // Let waiting thread know it can delete shutdown_event
            ctx->join_event->raise(true);

            pos = synced_sessions.erase(pos);
            synced_session_ctxs.erase(std::find_if(std::begin(synced_session_ctxs), std::end(synced_session_ctxs), [&ctx_p = ctx](auto &ctx) {
              return ctx.get() == ctx_p;
            }));

            if (synced_sessions.empty()) {
              return false;
            }

            continue;
          }

          if (ctx->idr_events->peek()) {
            pos->session->request_idr_frame();
            ctx->idr_events->pop();
          }

          // VipleStream §K.14: async 路徑的開機 IDR 重試（同 sync 路徑）。
          constexpr int STARTUP_IDR_RETRY_FRAME_ASYNC = 16;
          if (ctx->frame_nr == STARTUP_IDR_RETRY_FRAME_ASYNC) {
            pos->session->request_idr_frame();
            BOOST_LOG(info) << "[VIPLE-IDR] §K.14 startup IDR retry (async) at frame " << ctx->frame_nr;
          }

          std::int64_t convert_end_ns = 0;
          auto encode_t0 = capture_ready_tp;
          if (frame_captured && pos->session->convert(*img)) {
            BOOST_LOG(error) << "Could not convert image"sv;
            ctx->shutdown_event->raise(true);

            continue;
          }
          if (frame_captured) {
            const auto convert_end_tp = std::chrono::steady_clock::now();
            convert_end_ns = host_stall::to_ns(convert_end_tp);
            encode_t0 = convert_end_tp;
          } else {
            // 逾時重編上一張，沒有轉色；編碼起點從這裡算
            encode_t0 = std::chrono::steady_clock::now();
          }

          std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
          if (frame_captured && img) {
            frame_timestamp = img->frame_timestamp;
          }

          // §HOST-STALL：沒有新影像時 present／ready／convert 一律歸零，不沿用上一張
          auto &stall = host_stall::current_encode;
          const auto frame_period_ns = host_stall::frame_period_ns(ctx->config.framerate, ctx->config.framerateX100, 1);
          stall = host_stall::make_encode_pending(host_stall::for_channel(ctx->channel_data), frame_captured,
                                                  host_stall::optional_to_ns(frame_timestamp), capture_ready_ns,
                                                  convert_end_ns, frame_period_ns, ctx->config.bitrate, false, false);
          const auto encode_frame_nr = ctx->frame_nr++;
          if (encode(encode_frame_nr, *pos->session, ctx->packets, ctx->channel_data, frame_timestamp)) {
            BOOST_LOG(error) << "Could not encode video packet"sv;
            ctx->shutdown_event->raise(true);

            continue;
          }
          if (!stall.published) {
            const auto encode_end_tp = std::chrono::steady_clock::now();
            host_stall::publish_encode(stall, encode_frame_nr, host_stall::to_ns(encode_t0), host_stall::to_ns(encode_end_tp));
          }

          pos->session->request_normal_frame();

          ++pos;
        })

        if (switch_display_event->peek()) {
          ec = platf::capture_e::reinit;
          return false;
        }

        return true;
      };

      auto pull_free_image_callback = [&img](std::shared_ptr<platf::img_t> &img_out) -> bool {
        img_out = img;
        img_out->frame_timestamp.reset();
        img_out->vr.reset();  // §VR（M1b S1-03）：sync 路徑重複使用同一張影像，一樣要清掉上一幀的 VR metadata
        return true;
      };

      auto status = disp->capture(push_captured_image_callback, pull_free_image_callback, &display_cursor);
      switch (status) {
        case platf::capture_e::reinit:
        case platf::capture_e::error:
        case platf::capture_e::ok:
        case platf::capture_e::timeout:
        case platf::capture_e::interrupted:
          return ec != platf::capture_e::ok ? ec : status;
      }
    }

    return encode_e::ok;
  }

  void captureThreadSync(const encoder_t *encoder) {
    auto ref = capture_thread_sync.ref();

    std::vector<std::unique_ptr<sync_session_ctx_t>> synced_session_ctxs;

    auto &ctx = ref->encode_session_ctx_queue;
    auto lg = util::fail_guard([&]() {
      ctx.stop();

      for (auto &ctx : synced_session_ctxs) {
        ctx->shutdown_event->raise(true);
        ctx->join_event->raise(true);
      }

      for (auto &ctx : ctx.unsafe()) {
        ctx.shutdown_event->raise(true);
        ctx.join_event->raise(true);
      }
    });

    // Encoding and capture takes place on this thread
    platf::set_thread_name("video::capture_sync");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    std::vector<std::string> display_names;
    int display_p = -1;
    while (encode_run_sync(*encoder, synced_session_ctxs, ctx, display_names, display_p) == encode_e::reinit) {}
  }

  void capture_async(
    safe::mail_t mail,
    config_t &config,
    void *channel_data
  ) {
    auto shutdown_event = mail->event<bool>(mail::shutdown);

    auto images = std::make_shared<img_event_t::element_type>();
    auto lg = util::fail_guard([&]() {
      images->stop();
      shutdown_event->raise(true);
    });

    auto ref = capture_thread_async.ref();
    if (!ref) {
      return;
    }

    ref->capture_ctx_queue->raise(capture_ctx_t {images, config});

    if (!ref->capture_ctx_queue->running()) {
      return;
    }

    int frame_nr = 1;

    auto touch_port_event = mail->event<input::touch_port_t>(mail::touch_port);
    auto hdr_event = mail->event<hdr_info_t>(mail::hdr);

    // Encoding takes place on this thread
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    // §REVIEW-1111：encode_run 一失敗就返回（轉換或編碼錯誤：裝置移除、TDR、格式不合），原本這個迴圈不看原因、
    // 馬上再建一個編碼器重試，沒有間隔也沒有上限——持續失敗時就是全速空轉（Windows 的 NVENC 每次還多一條拆除執行緒）。
    // 很快就返回、又不是顯示器重新初始化造成的，算一次快速失敗：之後每次多等一點，連續 30 次就結束這條串流。
    int fast_failures = 0;
    int qsv_rebuild_kbps = 0;  // §QSV-ABR／§ABR-REBUILD：不能就地改碼率的編碼器重建時，下一個編碼器用的碼率
    int applied_kbps = 0;  // §REVIEW-1204：最後一次真的套用的碼率（0＝還沒改過），編碼器重建時沿用
    fps_change_state_t fps_state;  // §FPS-CHANGE：0x5504 改過的幀率，編碼器重建／顯示器 reinit 時沿用
    std::shared_ptr<platf::img_t> carry_img;  // §ENC-REBUILD-CARRY：上一個編碼器最後編的影像（同一個顯示器上重建時沿用）
    qsv_rebuild::in_place_t in_place;  // §QSV-INPLACE：Quick Sync 直接改碼率的狀態（失敗次數整場共用）

    while (!shutdown_event->peek() && images->running()) {
      // Wait for the main capture event when the display is being reinitialized
      if (ref->reinit_event.peek()) {
        carry_img.reset();  // §ENC-REBUILD-CARRY：顯示器要重建，舊影像不能留（擷取端在等所有影像放手）
        std::this_thread::sleep_for(20ms);
        continue;
      }
      // Wait for the display to be ready
      std::shared_ptr<platf::display_t> display;
      {
        auto lg = ref->display_wp.lock();
        display = ref->display_wp->lock();
      }
      if (!display) {
        // §REVIEW-1223 R5-6：顯示器還在建。放掉鎖再等一下，否則這條高優先權執行緒會一直空轉，還跟擷取執行緒搶這把鎖
        platf::short_sleep(1ms);
        continue;
      }

      // §REVIEW-1223 R5-5：跟擷取執行緒、下面的 encode_run 用同一個，不再重讀 chosen_encoder（中途重新探測會變空或換成別的）
      const auto &encoder = *ref->encoder_p;

      auto encode_device = make_encode_device(*display, encoder, config);
      if (!encode_device) {
        // §REVIEW-1215 R024：captureSource=2（palvr）也是 VR 擷取來源，失敗時清 VR 快取而非桌面快取。
        if (config.captureSource == 1 || config.captureSource == 2) {
          vr_probe_cache_invalidate("the stream could not create its encode device"sv);  // §VR-PROBE-CACHE（同 encode_run）
        } else {
          desktop_probe_cache_invalidate("the stream could not create its encode device"sv);  // §PROBE-CACHE-2D
        }
        return;
      }

      // absolute mouse coordinates require that the dimensions of the screen are known
      touch_port_event->raise(make_port(display.get(), config));

      // Update client with our current HDR display state
      hdr_info_t hdr_info = std::make_unique<hdr_info_raw_t>(false);
      if (colorspace_is_hdr(encode_device->colorspace)) {
        if (display->get_hdr_metadata(hdr_info->metadata)) {
          hdr_info->enabled = true;
        } else {
          BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
        }
      }
      hdr_event->raise(std::move(hdr_info));

      const auto run_started = std::chrono::steady_clock::now();
      encode_run(
        frame_nr,
        mail,
        images,
        config,
        display,
        std::move(encode_device),
        ref->reinit_event,
        encoder,
        channel_data,
        &qsv_rebuild_kbps,
        &applied_kbps,
        &fps_state,
        &carry_img,
        &in_place
      );
      if (ref->reinit_event.peek()) {
        carry_img.reset();
      }
      if (shutdown_event->peek() || !images->running()) {
        break;
      }
      if (const bool in_place_failed = in_place.take_rebuild(); fps_state.rebuild || in_place_failed) {
        fast_failures = 0;  // §FPS-CHANGE：為了改幀率主動重建，不是編碼器壞掉，馬上用新幀率再建；§QSV-INPLACE 直接改失敗也是（一場最多兩次）
      } else if (std::chrono::steady_clock::now() - run_started < 1s && !ref->reinit_event.peek()) {
        if (++fast_failures >= 30) {
          BOOST_LOG(error) << "Encoder failed "sv << fast_failures << " times in a row right after being created; ending the stream"sv;
          return;
        }
        std::this_thread::sleep_for(std::min(100ms * fast_failures, 1000ms));
      } else {
        fast_failures = 0;
      }
    }
  }

  /**
   * @brief 這一場要用的編碼器。§REVIEW-1223 R5-5：別的 client 剛好讓 host 重新探測時 chosen_encoder 是空的，等它做完（有上限）。
   * @return nullptr＝等不到，或這一場已經要停止
   */
  static const encoder_t *encoder_for_stream(safe::mail_t &mail) {
    constexpr auto k_wait = 10s;  // 完整探測要幾秒
    auto shutdown_event = mail->event<bool>(mail::shutdown);
    const auto deadline = std::chrono::steady_clock::now() + k_wait;
    bool waited = false;
    for (;;) {
      if (const auto *encoder = chosen_encoder.load()) {
        if (waited) {
          BOOST_LOG(info) << "[VIPLE-ENC-PICK] encoder detection finished; starting the video"sv;
        }
        return encoder;
      }
      if (shutdown_event->peek()) {
        return nullptr;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        BOOST_LOG(error) << "[VIPLE-ENC-PICK] no encoder is available; ending the stream"sv;
        return nullptr;
      }
      if (!waited) {
        waited = true;
        BOOST_LOG(info) << "[VIPLE-ENC-PICK] encoder detection is running; the video starts when it is done"sv;
      }
      std::this_thread::sleep_for(20ms);
    }
  }

  void capture(
    safe::mail_t mail,
    config_t config,
    void *channel_data
  ) {
    const auto *const encoder = encoder_for_stream(mail);
    if (!encoder) {
      return;  // 呼叫端（影像執行緒）返回時會停掉這一場
    }

    auto idr_events = mail->event<bool>(mail::idr);

    idr_events->raise(true);
    // §RELAY-WS-RATE、VR 的自動碼率：照上限還是照起跑值建立，看編碼器能不能就地改碼率（理由見 config_t::startKbps）
    if (config.startKbps > 0 && config.startKbps < config.bitrate) {
      const auto pick = config.vrProfile ? qsv_rebuild::vr_open_kbps : qsv_rebuild::open_kbps;
      config.bitrate = pick(encoder->name, config.videoFormat, config.startKbps, config.bitrate);
    }
    if (encoder->flags & PARALLEL_ENCODING) {
      capture_async(std::move(mail), config, channel_data);
    } else {
      safe::signal_t join_event;
      auto ref = capture_thread_sync.ref();
      if (!ref) {
        return;
      }
      ref->encode_session_ctx_queue.raise(sync_session_ctx_t {
        &join_event,
        mail->event<bool>(mail::shutdown),
        mail::man->queue<packet_t>(mail::video_packets),
        std::move(idr_events),
        mail->event<hdr_info_t>(mail::hdr),
        mail->event<input::touch_port_t>(mail::touch_port),
        config,
        1,
        channel_data,
      });

      // Wait for join signal
      join_event.view();
    }
  }

  enum validate_flag_e {
    VUI_PARAMS = 0x01,  ///< VUI parameters
  };

  int validate_config(std::shared_ptr<platf::display_t> disp, const encoder_t &encoder, const config_t &config) {
    auto encode_device = make_encode_device(*disp, encoder, config);
    if (!encode_device) {
      return -1;
    }

    auto session = make_encode_session(disp.get(), encoder, config, disp->width, disp->height, std::move(encode_device));
    if (!session) {
      return -1;
    }

    auto img = disp->alloc_img();
    if (!img || disp->dummy_img(img.get())) {
      return -1;
    }
    if (session->convert(*img) != 0) {
#if defined(__linux__) && !defined(__FreeBSD__)
      if (!flat_nvenc_fallback_session(session, disp.get(), encoder, config, img.get())) {
        return -1;
      }
#else
      return -1;
#endif
    }

    session->request_idr_frame();

    // §REVIEW-1215 R024：探測原本借用全域 mail::video_packets，會和其他 session／已 stop 的佇列互相干擾（甚至
    // 取到別人的封包或卡在空指標）；改用本機 mail 的私有佇列，和串流封包完全隔離。
    auto probe_mail = std::make_shared<safe::mail_raw_t>();
    auto packets = probe_mail->queue<packet_t>(mail::video_packets);
    while (!packets->peek()) {
      if (encode(1, *session, packets, nullptr, {})) {
#if defined(__linux__) && !defined(__FreeBSD__)
        if (flat_nvenc_fallback_session(session, disp.get(), encoder, config, img.get())) {
          continue;
        }
#endif
        return -1;
      }
    }
#if defined(__linux__) && !defined(__FreeBSD__)
    if (auto *nvenc_session = dynamic_cast<nvenc_encode_session_t *>(session.get());
        nvenc_session && platf::flat_nvenc::is_native(nvenc_session->get_nvenc_device()) &&
        platf::flat_nvenc::native_rfi(nvenc_session->get_nvenc_device())) {
      flat_nvenc_probe_rfi = true;
    }
#endif

    auto packet = packets->pop();
    if (!packet) {
      BOOST_LOG(error) << "Could not pop probe packet"sv;
      return -1;
    }
    if (!packet->is_idr()) {
      BOOST_LOG(error) << "First packet type is not an IDR frame"sv;

      return -1;
    }

    int flag = 0;

    // This check only applies for H.264 and HEVC
    if (config.videoFormat <= 1) {
      if (auto packet_avcodec = dynamic_cast<packet_raw_avcodec *>(packet.get())) {
        if (cbs::validate_sps(packet_avcodec->av_packet, config.videoFormat ? AV_CODEC_ID_H265 : AV_CODEC_ID_H264)) {
          flag |= VUI_PARAMS;
        }
      } else {
        // Don't check it for non-avcodec encoders.
        flag |= VUI_PARAMS;
      }
    }

#if defined(__linux__) && !defined(__FreeBSD__)
    // §FLAT-NVENC-444：只有真的用原生路徑編出 4:4:4 才算數；GPU 能力另外取自 NVENC
    if (config.chromaSamplingType == 1 && encoder.name == "nvenc"sv && config.videoFormat >= 0 && config.videoFormat <= 2) {
      if (auto *nvenc_session = dynamic_cast<nvenc_encode_session_t *>(session.get());
          nvenc_session && platf::flat_nvenc::is_native(nvenc_session->get_nvenc_device())) {
        const auto idx = static_cast<std::size_t>(config.videoFormat);
        flat_nvenc_probe_yuv444_native[idx] = true;
        flat_nvenc_probe_yuv444_gpu[idx] = platf::flat_nvenc::gpu_supports_yuv444(nvenc_session->get_nvenc_device());
      }
    }
#endif

    return flag;
  }

  namespace {
    /// VR 形狀驗證用的編碼設定（1:1、slices=4、intra refresh 開）。完整探測與 §VR-PROBE-CACHE 命中後的複驗共用同一份，
    /// 兩邊驗的才是同一件事。video_format：0=H.264、1=HEVC、2=AV1（§VR-AV1）。
    config_t vr_probe_shape_config(const vr_probe_shape_t &shape, int video_format) {
      config_t vr_cfg {shape.packed_w, shape.packed_h, shape.hz, 0, 50000, 4, 0, 1, video_format, 0, 0};
      vr_cfg.enableIntraRefresh = 1;
      vr_cfg.vrProfile = 1;
      vr_cfg.vrIntraRefreshFrames = shape.ir_frames;
      vr_cfg.captureSource = 1;
      return vr_cfg;
    }

    /// §VR-AV1：client 送來的 codec mask 與這台編碼器實際可用的格式，決定 VR 探測／驗證要用哪一種。
    /// AV1 優先（client 只在頭盔硬解可用時才送 0x4），其次 HEVC，最後 H.264。
    int vr_probe_video_format(const vr_probe_shape_t &shape, const encoder_t &encoder) {
      if ((shape.codec_mask & 0x4) && encoder.av1[encoder_t::PASSED]) {
        return 2;
      }
      if ((shape.codec_mask & 0x2) && encoder.hevc[encoder_t::PASSED]) {
        return 1;
      }
      // §VR-AV1-DEFAULT：client 只帶了 AV1（一般的 VR 場次就是這樣），而這台編碼器這次沒有 AV1 → 協商會退回 client 以 vrDualCodecs
      // 提的 HEVC（vr_codec_offer.h 的 fallback_choice），所以照 HEVC 驗。原本落到 H.264：每眼 2160 超過 H.264 的 level 5.2、
      // 形狀驗不過，那一場的 HEVC 會連 intra refresh 恢復一起失去。client 沒提 HEVC 時協商回 400，驗哪一種都不影響
      if ((shape.codec_mask & 0x5) == 0x4 && encoder.hevc[encoder_t::PASSED]) {
        return 1;
      }
      return 0;
    }

    const char *vr_probe_codec_name(int video_format) {
      return video_format == 2 ? "av1" : video_format == 1 ? "hevc" : "h264";
    }
  }  // namespace

  bool validate_encoder(encoder_t &encoder, bool expect_failure, int capture_source, const vr_probe_shape_t *shape) {
    // M1b S1-09：VR 探測不碰 output——display_vr_t 只在 adapter 上建 device，
    // 所以不做 output 對映，也不印顯示器映射失敗的警告（那是桌面顯示器的診斷）。
    const bool vr_probe = capture_source == 1;
    const auto output_name {vr_probe ? std::string {} : display_device::map_output_name(config::video.output_name)};
    std::shared_ptr<platf::display_t> disp;

    // VipleStream：映射失敗時 output_name 會是空字串，而 reset_display 把
    // 空字串當成「用預設顯示器」→ 編碼器探測會對著錯的螢幕跑，且上游完全不出聲。
    // 編碼器能力大多是 GPU 層級（與哪台螢幕無關），所以這裡刻意只加診斷、不改行為：
    // 要不要因此讓探測失敗是行為決策（可能讓本來能串流的主機變成「找不到編碼器」）。
    // 實測修正：dd_configuration_option 非 disabled 時，Sunshine 會在 /launch 才把目標
    // 顯示器啟用（例如虛擬顯示器平常是 inactive），所以啟動期的探測本來就會
    // 落在預設顯示器 —— 那是設計如此，不是設定錯。若這時也警告，正確設定的
    // 主機每次重啟都會吐一行，只會訓練人忽略警告。
    // 只有 dd 關掉時，目標顯示器永遠不會被啟用，這個落差才是永久且需要處理的。
    if (!vr_probe && !config::video.output_name.empty() && output_name.empty() &&
        config::video.dd.configuration_option == config::video_t::dd_t::config_option_e::disabled) {
      BOOST_LOG(warning) << "[VIPLE-DD] §K.dd.select: configured output_name '"sv
                         << config::video.output_name
                         << "' could not be resolved -- probing encoder ["sv << encoder.name
                         << "] against the default display instead. HDR and multi-GPU "
                            "capability results may not reflect the intended monitor."sv;
    }

    BOOST_LOG(info) << "Trying encoder ["sv << encoder.name << ']';
    auto fg = util::fail_guard([&]() {
      BOOST_LOG(info) << "Encoder ["sv << encoder.name << "] failed"sv;
    });
    const auto shutdown_event = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
    auto shutdown_requested = [&]() {
      return shutdown_event && shutdown_event->peek();
    };

    auto test_hevc = active_hevc_mode >= 2 || (active_hevc_mode == 0 && !(encoder.flags & H264_ONLY));
    auto test_av1 = active_av1_mode >= 2 || (active_av1_mode == 0 && !(encoder.flags & H264_ONLY));

    encoder.h264.capabilities.set();
    encoder.hevc.capabilities.set();
    encoder.av1.capabilities.set();
#if defined(__linux__) && !defined(__FreeBSD__)
    flat_nvenc_probe_rfi = false;
    flat_nvenc_probe_yuv444_native.fill(false);
    flat_nvenc_probe_yuv444_gpu.fill(false);
#endif

    // First, test encoder viability
    config_t config_max_ref_frames {1920, 1080, 60, 6000, 1000, 1, 1, 1, 0, 0, 0};
    config_t config_autoselect {1920, 1080, 60, 6000, 1000, 1, 0, 1, 0, 0, 0};
    // M1b S1-09：aggregate 初始化之後才設來源（captureSource 在 config_t 尾端，不動上面兩行）
    config_max_ref_frames.captureSource = capture_source;
    config_autoselect.captureSource = capture_source;

    if (shutdown_requested()) {
      fg.disable();
      return false;
    }

    // If the encoder isn't supported at all (not even H.264), bail early
    reset_display(disp, encoder.platform_formats->dev_type, output_name, config_autoselect);
    if (!disp) {
      return false;
    }
    // §PROBE-CACHE-2D：記下這個編碼器是在哪張卡的哪種輸出上驗的（完整探測成功後當快取鍵）
    if (!vr_probe) {
      encoder_probe_for = &encoder;
      encoder_probe_adapter = disp->probe_adapter_identity();
      encoder_probe_hdr = disp->is_hdr();
    }
    if (!disp->is_codec_supported(encoder.h264.name, config_autoselect)) {
      fg.disable();
      BOOST_LOG(info) << "Encoder ["sv << encoder.name << "] is not supported on this GPU"sv;
      return false;
    }

    if (shutdown_requested()) {
      fg.disable();
      return false;
    }

    // If we're expecting failure, use the autoselect ref config first since that will always succeed
    // if the encoder is available.
    auto max_ref_frames_h264 = expect_failure ? -1 : validate_config(disp, encoder, config_max_ref_frames);
    auto autoselect_h264 = max_ref_frames_h264;
    if (max_ref_frames_h264 < 0) {
      if (shutdown_requested()) {
        fg.disable();
        return false;
      }
      autoselect_h264 = validate_config(disp, encoder, config_autoselect);
    }
    if (autoselect_h264 < 0) {
      return false;
    } else if (expect_failure) {
      if (shutdown_requested()) {
        fg.disable();
        return false;
      }
      // We expected failure, but actually succeeded. Do the max_ref_frames probe we skipped.
      max_ref_frames_h264 = validate_config(disp, encoder, config_max_ref_frames);
    }

    std::vector<std::pair<validate_flag_e, encoder_t::flag_e>> packet_deficiencies {
      {VUI_PARAMS, encoder_t::VUI_PARAMETERS},
    };

    for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
      encoder.h264[encoder_flag] = (max_ref_frames_h264 & validate_flag && autoselect_h264 & validate_flag);
    }

    encoder.h264[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_h264 >= 0;
    encoder.h264[encoder_t::PASSED] = true;

    if (shutdown_requested()) {
      fg.disable();
      return false;
    }

    if (test_hevc) {
      config_max_ref_frames.videoFormat = 1;
      config_autoselect.videoFormat = 1;

      if (disp->is_codec_supported(encoder.hevc.name, config_autoselect)) {
        auto max_ref_frames_hevc = validate_config(disp, encoder, config_max_ref_frames);

        // If H.264 succeeded with max ref frames specified, assume that we can count on
        // HEVC to also succeed with max ref frames specified if HEVC is supported.
        auto autoselect_hevc = max_ref_frames_hevc;
        if (max_ref_frames_hevc < 0 && max_ref_frames_h264 < 0) {
          if (shutdown_requested()) {
            fg.disable();
            return false;
          }
          autoselect_hevc = validate_config(disp, encoder, config_autoselect);
        }

        for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
          encoder.hevc[encoder_flag] = (max_ref_frames_hevc & validate_flag && autoselect_hevc & validate_flag);
        }

        encoder.hevc[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_hevc >= 0;
        encoder.hevc[encoder_t::PASSED] = max_ref_frames_hevc >= 0 || autoselect_hevc >= 0;
      } else {
        BOOST_LOG(info) << "Encoder ["sv << encoder.hevc.name << "] is not supported on this GPU"sv;
        encoder.hevc.capabilities.reset();
      }
    } else {
      // Clear all cap bits for HEVC if we didn't probe it
      encoder.hevc.capabilities.reset();
    }

    if (shutdown_requested()) {
      fg.disable();
      return false;
    }

    if (test_av1) {
      config_max_ref_frames.videoFormat = 2;
      config_autoselect.videoFormat = 2;

      if (disp->is_codec_supported(encoder.av1.name, config_autoselect)) {
        auto max_ref_frames_av1 = validate_config(disp, encoder, config_max_ref_frames);

        // If H.264 succeeded with max ref frames specified, assume that we can count on
        // AV1 to also succeed with max ref frames specified if AV1 is supported.
        auto autoselect_av1 = max_ref_frames_av1;
        if (max_ref_frames_av1 < 0 && max_ref_frames_h264 < 0) {
          if (shutdown_requested()) {
            fg.disable();
            return false;
          }
          autoselect_av1 = validate_config(disp, encoder, config_autoselect);
        }

        for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
          encoder.av1[encoder_flag] = (max_ref_frames_av1 & validate_flag && autoselect_av1 & validate_flag);
        }

        encoder.av1[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_av1 >= 0;
        encoder.av1[encoder_t::PASSED] = max_ref_frames_av1 >= 0 || autoselect_av1 >= 0;
      } else {
        BOOST_LOG(info) << "Encoder ["sv << encoder.av1.name << "] is not supported on this GPU"sv;
        encoder.av1.capabilities.reset();
      }
    } else {
      // Clear all cap bits for AV1 if we didn't probe it
      encoder.av1.capabilities.reset();
    }

    if (shutdown_requested()) {
      fg.disable();
      return false;
    }

    // Test HDR and YUV444 support
    // M1b S1-09（§C.6 第 3 點）：VR 一律 8-bit SDR 4:2:0，不測 HDR／YUV444，旗標明確清掉
    // （上面的 capabilities.set() 會讓沒測的旗標殘留 true）。
    if (vr_probe) {
      for (auto *c : {&encoder.h264, &encoder.hevc, &encoder.av1}) {
        (*c)[encoder_t::DYNAMIC_RANGE] = false;
        (*c)[encoder_t::YUV444] = false;
      }
      // §VR-10BIT（2026-10-08）：VR 來源不是 HDR，但可以用 10-bit 編碼（HEVC Main10、SDR）。只測 HEVC 4:2:0。
      if (encoder.hevc[encoder_t::PASSED]) {
        if (shutdown_requested()) {
          fg.disable();
          return false;
        }
        auto config_vr_10bit = config_autoselect;
        config_vr_10bit.videoFormat = 1;
        config_vr_10bit.dynamicRange = 1;
        encoder.hevc[encoder_t::DYNAMIC_RANGE] = disp->is_codec_supported(encoder.hevc.name, config_vr_10bit) &&
                                                 validate_config(disp, encoder, config_vr_10bit) >= 0;
        BOOST_LOG(info) << "[VIPLE-VR-ENC] probe: HEVC 10-bit "sv << (encoder.hevc[encoder_t::DYNAMIC_RANGE] ? "supported"sv : "not supported"sv);
      }
    } else {
      if (shutdown_requested()) {
        fg.disable();
        return false;
      }
      // H.264 is special because encoders may support YUV 4:4:4 without supporting 10-bit color depth
      if (encoder.flags & YUV444_SUPPORT) {
        config_t config_h264_yuv444 {1920, 1080, 60, 6000, 1000, 1, 0, 1, 0, 0, 1};
        encoder.h264[encoder_t::YUV444] = disp->is_codec_supported(encoder.h264.name, config_h264_yuv444) &&
                                          validate_config(disp, encoder, config_h264_yuv444) >= 0;
      } else {
        encoder.h264[encoder_t::YUV444] = false;
      }

      if (shutdown_requested()) {
        fg.disable();
        return false;
      }

      const config_t generic_hdr_config = {1920, 1080, 60, 6000, 1000, 1, 0, 3, 1, 1, 0};

      // Reset the display since we're switching from SDR to HDR
      reset_display(disp, encoder.platform_formats->dev_type, output_name, generic_hdr_config);
      if (!disp) {
        return false;
      }

      auto test_hdr_and_yuv444 = [&](auto &flag_map, auto video_format) {
        auto config = generic_hdr_config;
        config.videoFormat = video_format;

        if (!flag_map[encoder_t::PASSED]) {
          return;
        }

        auto encoder_codec_name = encoder.codec_from_config(config).name;

        if (shutdown_requested()) {
          return;
        }
        // Test 4:4:4 HDR first. If 4:4:4 is supported, 4:2:0 should also be supported.
        config.chromaSamplingType = 1;
        if ((encoder.flags & YUV444_SUPPORT) && disp->is_codec_supported(encoder_codec_name, config) && validate_config(disp, encoder, config) >= 0) {
          flag_map[encoder_t::DYNAMIC_RANGE] = true;
          flag_map[encoder_t::YUV444] = true;
          return;
        } else {
          flag_map[encoder_t::YUV444] = false;
        }

        if (shutdown_requested()) {
          return;
        }
        // Test 4:2:0 HDR
        config.chromaSamplingType = 0;
        if (disp->is_codec_supported(encoder_codec_name, config) && validate_config(disp, encoder, config) >= 0) {
          flag_map[encoder_t::DYNAMIC_RANGE] = true;
        } else {
          flag_map[encoder_t::DYNAMIC_RANGE] = false;
        }
      };

      // HDR is not supported with H.264. Don't bother even trying it.
      encoder.h264[encoder_t::DYNAMIC_RANGE] = false;

      test_hdr_and_yuv444(encoder.hevc, 1);
      if (shutdown_requested()) {
        fg.disable();
        return false;
      }
      test_hdr_and_yuv444(encoder.av1, 2);
      if (shutdown_requested()) {
        fg.disable();
        return false;
      }
    }

    if (shutdown_requested()) {
      fg.disable();
      return false;
    }

    // M1b S1-09（§C.6 第 4 點）：VR 形狀驗證。上面的可用性測試用 1920×1080 建 display；沿用它會測到
    // 1920×1080→packed 的縮放路徑，不是實際的 1:1（ops-m7）。所以先以 VR config reset_display，
    // 再以 VR encode profile（slices=4、intra refresh 開）跑一次 validate_config。
    // 成功與否記在 vr_shape_ok，由 probe_encoders 決定 last_encoder_probe_supported_vr_intra_refresh。
    encoder_vr_shape_ok = false;
    if (vr_probe && shape && shape->packed_w > 0 && shape->packed_h > 0) {
      const int vr_format = vr_probe_video_format(*shape, encoder);
      config_t vr_cfg = vr_probe_shape_config(*shape, vr_format);
      // C27：H.264 3456×1728@90 超過 level 5.2（MaxMBPS 2073600）；只接受 72 Hz 或每眼 1440²
      const int64_t mbps = (int64_t) ((shape->packed_w + 15) / 16) * ((shape->packed_h + 15) / 16) * shape->hz;
      if (vr_format == 0 && mbps > 2073600) {
        BOOST_LOG(warning) << "[VIPLE-VR-ENC] probe shape " << shape->packed_w << 'x' << shape->packed_h << '@' << shape->hz
                           << " exceeds H.264 level 5.2 (MB/s=" << mbps << "); VR shape not supported on ["sv << encoder.name << ']';
      } else {
        reset_display(disp, encoder.platform_formats->dev_type, output_name, vr_cfg);
        if (disp) {
          encoder_vr_shape_ok = disp->is_codec_supported(encoder.codec_from_config(vr_cfg).name, vr_cfg) &&
                                validate_config(disp, encoder, vr_cfg) >= 0;
        }
        BOOST_LOG(info) << "[VIPLE-VR-ENC] probe shape codec=" << vr_probe_codec_name(vr_format) << ' '
                        << shape->packed_w << 'x' << shape->packed_h << '@' << shape->hz << " slices=4 irFrames=" << shape->ir_frames
                        << " -> " << (encoder_vr_shape_ok ? "ok"sv : "failed"sv) << " ["sv << encoder.name << ']';
      }
    }

    encoder.h264[encoder_t::VUI_PARAMETERS] = encoder.h264[encoder_t::VUI_PARAMETERS] && !config::sunshine.flags[config::flag::FORCE_VIDEO_HEADER_REPLACE];
    encoder.hevc[encoder_t::VUI_PARAMETERS] = encoder.hevc[encoder_t::VUI_PARAMETERS] && !config::sunshine.flags[config::flag::FORCE_VIDEO_HEADER_REPLACE];

    if (!encoder.h264[encoder_t::VUI_PARAMETERS]) {
      BOOST_LOG(warning) << encoder.name << ": h264 missing sps->vui parameters"sv;
    }
    if (encoder.hevc[encoder_t::PASSED] && !encoder.hevc[encoder_t::VUI_PARAMETERS]) {
      BOOST_LOG(warning) << encoder.name << ": hevc missing sps->vui parameters"sv;
    }

    fg.disable();
    return true;
  }

  namespace {
    /**
     * @brief §VR-PROBE-CACHE：查快取。命中就把存下來的探測結果套回全域，再用 VR 形狀真的開一次編碼器確認。
     * @return true＝這次探測可以直接結束（全域已經是完整探測會留下的狀態）；false＝照舊完整探測。
     */
    bool vr_probe_cache_try(const vr_probe_cache_key_t &key, const vr_probe_shape_t &shape) {
      const auto t0 = std::chrono::steady_clock::now();
      const auto shape_str = std::format("shape={}x{}@{} irFrames={} codecs=0x{:x}", shape.packed_w, shape.packed_h, shape.hz, shape.ir_frames, shape.codec_mask);

      // 顯示卡／驅動的列舉變過就全部作廢。在鎖外問：它有自己的鎖
      const bool gpu_changed = platf::vr_probe_gpu_changed();
      // §VR-PROBE-STORE：落地檔的鍵（卡的身分、設定檔時間戳）在鎖外算：要列舉 DXGI、讀檔案屬性
      const auto store_key = vr_probe_store_key(key);
      std::optional<desktop_probe_snapshot_t> hit;
      auto why = "not cached"sv;
      auto source = "memory"sv;
      int full_ms = 0;
      {
        std::lock_guard lk {vr_probe_cache_mtx};
        if (gpu_changed) {
          if (!vr_probe_cache.empty()) {
            why = "adapters changed"sv;
          }
          vr_probe_cache.clear();
        } else {
          for (const auto &e : vr_probe_cache) {
            if (e.key == key) {
              hit = e.state;
              full_ms = e.full_ms;
              break;
            }
          }
        }
        // 行程內沒有（服務剛重啟、或卡的列舉剛變過）：看落地檔。它的鍵含每張卡的驅動版本與輸出，卡真的變了就對不上
        if (!hit && store_key) {
          vr_probe_store_load_locked();
          ps::miss_e miss {};
          if (const auto *e = ps::find(vr_probe_store, *store_key, (int64_t) std::time(nullptr), k_vr_probe_store_max_age_s, &miss)) {
            hit = vr_probe_state_from_store(e->state);
            if (hit) {
              source = "disk"sv;
              full_ms = e->full_ms;
            } else {
              why = "stored entry does not match this build's encoders"sv;
            }
          } else if (miss == ps::miss_e::expired) {
            why = "stored entry too old"sv;
          }
        }
      }
      if (!hit || !hit->chosen) {
        BOOST_LOG(info) << "[VIPLE-VR-ENC] probe cache miss ("sv << why << ") "sv << shape_str;
        return false;
      }

      // 先套回、再驗：驗的時候各編碼器的能力旗標和串流真正建編碼器時一樣
      auto *const chosen_before = chosen_encoder.load();
      apply_probe_globals(*hit);
      auto &encoder = *chosen_encoder;
      const int vr_format = vr_probe_video_format(shape, encoder);
      config_t vr_cfg = vr_probe_shape_config(shape, vr_format);
      std::shared_ptr<platf::display_t> disp;
      reset_display(disp, encoder.platform_formats->dev_type, std::string {}, vr_cfg);
      const bool ok = disp && disp->is_codec_supported(encoder.codec_from_config(vr_cfg).name, vr_cfg) &&
                      validate_config(disp, encoder, vr_cfg) >= 0;
      const auto ms = (int) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      if (!ok) {
        // 存的結果現在行不通（編碼器被佔滿、驅動狀態變了）：丟掉這一筆（行程內與落地檔都丟），交給完整探測下結論。
        // 其餘套回去的全域完整探測一開始就會重設；chosen_encoder 還原成原本的，它拿來決定探測順序
        chosen_encoder = chosen_before;
        {
          std::lock_guard lk {vr_probe_cache_mtx};
          std::erase_if(vr_probe_cache, [&](const auto &e) {
            return e.key == key;
          });
          if (store_key) {
            // §REVIEW-1215 R024：命中可能來自行程內快取，落地檔還沒載入；先載入再刪，才能真正把這筆從磁碟清掉，
            // 免得下次服務啟動又命中同一筆再白白複驗失敗一次。
            vr_probe_store_load_locked();
            if (ps::erase(vr_probe_store, *store_key)) {
              vr_probe_store_save_locked();
            }
          }
        }
        BOOST_LOG(warning) << "[VIPLE-VR-ENC] probe cache hit ("sv << source << ") but the VR shape no longer validates; running the full probe ms="sv << ms << ' ' << shape_str;
        return false;
      }

      encoder_vr_shape_ok = true;
      BOOST_LOG(info) << "[VIPLE-VR-ENC] probe cache hit encoder="sv << encoder.name
                      << " codec="sv << vr_probe_codec_name(vr_format)
                      << " intraRefresh="sv << (last_encoder_probe_supported_vr_intra_refresh ? 1 : 0)
                      << " hevc10bit="sv << (encoder.hevc[encoder_t::PASSED] && encoder.hevc[encoder_t::DYNAMIC_RANGE] ? 1 : 0)
                      << " ms="sv << ms << ' ' << shape_str;
      BOOST_LOG(info) << "[VIPLE-LAUNCH-FAST] vr encoder probe source="sv << source << " ms="sv << ms
                      << " fullProbeMs="sv << full_ms << " savedMs="sv << ps::saved_ms(full_ms, ms);
      if (source == "disk"sv) {
        // 落地檔命中且驗過：放回行程內快取，下一場不必再讀檔、再算卡的身分
        std::lock_guard lk {vr_probe_cache_mtx};
        std::erase_if(vr_probe_cache, [&](const auto &e) {
          return e.key == key;
        });
        if (vr_probe_cache.size() >= k_vr_probe_cache_max) {
          vr_probe_cache.erase(vr_probe_cache.begin());
        }
        vr_probe_cache.push_back({key, *hit, full_ms});
      }
      return true;
    }

    /// §VR-PROBE-CACHE：把剛完成的 VR 探測結果存起來（同一個鍵只留一筆；滿了丟最舊的）；§VR-PROBE-STORE：也寫進落地檔
    void vr_probe_cache_store(const vr_probe_cache_key_t &key, int full_ms) {
      auto state = capture_probe_globals();
      const auto store_key = vr_probe_store_key(key);  // 鎖外：要列舉 DXGI
      size_t entries = 0;
      bool stored_on_disk = false;
      {
        std::lock_guard lk {vr_probe_cache_mtx};
        std::erase_if(vr_probe_cache, [&](const auto &e) {
          return e.key == key;
        });
        if (vr_probe_cache.size() >= k_vr_probe_cache_max) {
          vr_probe_cache.erase(vr_probe_cache.begin());
        }
        if (store_key) {
          vr_probe_store_load_locked();
          ps::entry_t e;
          e.key = *store_key;
          e.state = vr_probe_state_to_store(state);
          e.stored_unix = (int64_t) std::time(nullptr);
          e.full_ms = full_ms;
          ps::upsert(vr_probe_store, std::move(e), k_vr_probe_store_max);
          vr_probe_store_save_locked();
          stored_on_disk = true;
        }
        vr_probe_cache.push_back({key, std::move(state), full_ms});
        entries = vr_probe_cache.size();
      }
      BOOST_LOG(info) << "[VIPLE-VR-ENC] probe cache stored shape="sv << key.packed_w << 'x' << key.packed_h << '@' << key.hz
                      << " irFrames="sv << key.ir_frames << " entries="sv << entries << " disk="sv << (stored_on_disk ? 1 : 0);
    }
  }  // namespace

  namespace {
    // ── §PROBE-SLEEP：探測撞上系統睡眠（規則與理由見 probe_resume_gate.h）。目前只有 Windows 量得到，其他平台恆為「沒睡過」──
    namespace rg = ::video::probe_resume;

    int64_t slept_total_ms() {
#ifdef _WIN32
      return platf::sleep_clock::slept_total_ms();
#else
      return 0;
#endif
    }

    int64_t since_wake_ms() {
#ifdef _WIN32
      return platf::sleep_clock::since_wake_ms();
#else
      return -1;
#endif
    }

    /**
     * @brief 剛睡醒的話，等到要擷取的顯示器回來（只算醒著的時間）。不是剛睡醒就直接返回。
     * @param slept_base 這次探測開始時的 slept_total_ms()
     * @param budget_ms 這次探測剩下的等待額度；等掉的會扣掉
     * @return false＝不是剛睡醒，什麼都沒做
     */
    bool wait_for_display_after_wake([[maybe_unused]] int64_t slept_base, [[maybe_unused]] int64_t &budget_ms) {
#ifdef _WIN32
      const auto slept_ms = slept_total_ms() - slept_base;
      const auto wake_ms = since_wake_ms();
      if (!rg::interrupted(slept_ms, wake_ms)) {
        return false;
      }
      const auto shutdown_event = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
      const auto t0 = platf::sleep_clock::awake_ms();
      while (true) {
        if (shutdown_event && shutdown_event->peek()) {
          return false;
        }
        // 網路喚醒的機器螢幕不一定會自己亮：和 display_base_t::init() 一樣請系統開螢幕，只列舉的話可能等不到
        SetThreadExecutionState(ES_DISPLAY_REQUIRED);
        // 和探測同一套條件：DXGI 列得到、附在桌面上、真的能擷取；指定了顯示器就要是那一台
        const auto names = platf::display_names(platf::mem_type_e::dxgi);
        bool ready = !names.empty();
        if (ready && !config::video.output_name.empty()) {
          const auto want = display_device::map_output_name(config::video.output_name);  // 還沒啟用時是空字串
          ready = !want.empty() && std::find(names.begin(), names.end(), want) != names.end();
        }
        const auto waited = platf::sleep_clock::awake_ms() - t0;
        const auto next = rg::next(ready, waited, budget_ms);
        if (next == rg::wait_e::again) {
          if (shutdown_event) {
            if (shutdown_event->view(std::chrono::milliseconds(rg::k_poll_ms))) {
              return false;
            }
          } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(rg::k_poll_ms));
          }
          continue;
        }
        budget_ms = std::max<int64_t>(0, budget_ms - waited);
        if (next == rg::wait_e::ready) {
          BOOST_LOG(info) << "[VIPLE-PROBE-SLEEP] the capture display is ready waitedMs="sv << waited << " sleptMs="sv << slept_ms << " sinceWakeMs="sv << wake_ms;
        } else {
          BOOST_LOG(warning) << "[VIPLE-PROBE-SLEEP] the capture display did not come back after the system woke up; probing anyway waitedMs="sv
                             << waited << " sleptMs="sv << slept_ms << " sinceWakeMs="sv << wake_ms;
        }
        return true;
      }
#else
      return false;
#endif
    }

    enum class cache_try_e {
      hit,  ///< 這次探測可以直接結束（全域已經是完整探測會留下的狀態）
      miss,  ///< 照舊完整探測
      interrupted,  ///< §PROBE-SLEEP：複驗時系統在睡覺或剛醒，失敗不算數；快取留著，等顯示器回來再複驗一次
    };

    /**
     * @brief §PROBE-CACHE-2D：桌面探測查快取。命中就把存下來的結果套回全域，在目前的輸出上建 display，
     *        確認卡的身分與 HDR 狀態沒變，再用宣稱的最高規格真的編一張。
     * @param last §PROBE-SLEEP：已經是等過顯示器之後的那一次，不再回 interrupted
     */
    cache_try_e desktop_probe_cache_try(bool last) {
      const auto t0 = std::chrono::steady_clock::now();
      const auto slept_base = slept_total_ms();
      const auto now = desktop_probe_config_key();
      std::optional<pc2d::key_t> stored;
      std::optional<desktop_probe_snapshot_t> state;
      int full_ms = 0;
      {
        std::lock_guard lk {desktop_probe_cache_mtx};
        if (const auto *entry = desktop_probe_cache.front()) {
          stored = entry->key;
          state = entry->state;
          full_ms = entry->full_ms;
        }
      }
      auto verdict = pc2d::check_config(stored, now);
      if (verdict != pc2d::verdict_e::hit || !state || !state->chosen) {
        BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] miss ("sv << pc2d::verdict_name(verdict) << ')';
        if (verdict != pc2d::verdict_e::no_entry) {
          desktop_probe_cache_invalidate(pc2d::verdict_name(verdict));
        }
        return cache_try_e::miss;
      }

      // 先套回、再驗：驗的時候各編碼器的能力旗標和串流真正建編碼器時一樣
      auto *const chosen_before = chosen_encoder.load();
      apply_probe_globals(*state);
      const auto pick_now = []() {
        auto &e = *chosen_encoder;
        return pc2d::revalidate_pick(e.hevc[encoder_t::PASSED], e.hevc[encoder_t::DYNAMIC_RANGE], e.av1[encoder_t::PASSED], e.av1[encoder_t::DYNAMIC_RANGE]);
      };
      // 和完整探測同一組設定：SDR 用 config_autoselect、10-bit 用 generic_hdr_config（validate_encoder）
      const auto config_of = [](const pc2d::revalidate_pick_t &p) {
        config_t c = p.dynamic_range ? config_t {1920, 1080, 60, 6000, 1000, 1, 0, 3, p.video_format, 1, 0} :
                                       config_t {1920, 1080, 60, 6000, 1000, 1, 0, 1, p.video_format, 0, 0};
        c.captureSource = 0;
        return c;
      };
      auto pick = pick_now();
      auto cfg = config_of(pick);
      config_t cfg_h264 {1920, 1080, 60, 6000, 1000, 1, 0, 1, 0, 0, 0};
      cfg_h264.captureSource = 0;
      const auto output_name {display_device::map_output_name(config::video.output_name)};
      std::shared_ptr<platf::display_t> disp;
      const auto dev_type = chosen_encoder.load()->platform_formats->dev_type;
      reset_display(disp, dev_type, output_name, cfg);
      std::string adapter_now;
      bool ok = false;
      std::string_view reval_fail_reason = "revalidation encode failed";
      if (disp) {
        adapter_now = disp->probe_adapter_identity();
        const bool hdr_now = disp->is_hdr();
        verdict = pc2d::check_display(*stored, adapter_now, hdr_now);
        if (pc2d::k_max_entries > 1 && (verdict == pc2d::verdict_e::adapter_changed || verdict == pc2d::verdict_e::hdr_changed)) {
          // 這次的擷取來源和最近一次用的不同（例如 KWin 虛擬螢幕還沒收掉）：找這個來源自己的那一筆。
          // 編碼裝置型別不同的不用：這個 display 是照前一筆的型別建的（Linux 的身分字串裡已經有型別，這裡只是防呆）
          auto want = now;
          want.adapter = adapter_now;
          want.hdr = hdr_now;
          verdict = pc2d::verdict_e::no_match;
          std::lock_guard lk {desktop_probe_cache_mtx};
          if (const auto *entry = desktop_probe_cache.find(want); entry && entry->state.chosen && entry->state.chosen->platform_formats->dev_type == dev_type) {
            stored = entry->key;
            state = entry->state;
            full_ms = entry->full_ms;
            verdict = pc2d::verdict_e::hit;
          }
        }
        if (verdict == pc2d::verdict_e::hit) {
          apply_probe_globals(*state);
          pick = pick_now();
          cfg = config_of(pick);
        }
        auto &encoder = *chosen_encoder;
        ok = verdict == pc2d::verdict_e::hit && disp->is_codec_supported(encoder.h264.name, cfg_h264) &&
             disp->is_codec_supported(encoder.codec_from_config(cfg).name, cfg) && validate_config(disp, encoder, cfg) >= 0;
#if defined(__linux__) && !defined(__FreeBSD__)
        // §FLAT-NVENC-444：快取宣稱 4:4:4 時要真的再編一張 4:4:4；沒做過或失敗的舊快取不算支援
        // §REVIEW-1222 F444-PROBE：每次複驗多編兩張是刻意的（約 0.1 秒，只在探測時）；只信快取會在換擷取來源後宣告做不到的 4:4:4
        if (ok && &encoder == &nvenc && (state->yuv444[0] || state->yuv444[1])) {
          bool ok444 = true;
          if (state->yuv444[0]) {
            config_t h264_444 {1920, 1080, 60, 6000, 1000, 1, 0, 1, 0, 0, 1};
            h264_444.captureSource = 0;
            ok444 = disp->is_codec_supported(encoder.h264.name, h264_444) && validate_config(disp, encoder, h264_444) >= 0;
          }
          if (ok444 && state->yuv444[1]) {
            config_t hevc_444 {1920, 1080, 60, 6000, 1000, 1, 0, 3, 1, 1, 1};
            hevc_444.captureSource = 0;
            ok444 = disp->is_codec_supported(encoder.hevc.name, hevc_444) && validate_config(disp, encoder, hevc_444) >= 0;
          }
          if (!ok444) {
            ok = false;
            reval_fail_reason = "revalidation 4:4:4 encode failed";
          }
        }
#endif
      }
      // §REVIEW-1215 R024：disp.reset() 之後 !disp 恆為真，原本會把「顯示器開得起來、adapter 身分回空字串、
      // 複驗編碼失敗」誤報成 could not open the display；在 reset 前保存實際是否開啟成功。
      const bool disp_opened = static_cast<bool>(disp);
      disp.reset();
      const auto ms = (int) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      const auto codec_str = std::format("{}{}", pick.video_format == 2 ? "av1" : pick.video_format == 1 ? "hevc" : "h264", pick.dynamic_range ? "-10bit" : "");
      if (!ok) {
        // 卡換了、HDR 狀態變了、或存的結果現在編不出來：丟掉，交給完整探測下結論。
        // 套回去的全域完整探測一開始就會重設；chosen_encoder 還原成原本的，它拿來決定探測順序
        chosen_encoder = chosen_before;
        const auto why = !disp_opened && adapter_now.empty() && verdict == pc2d::verdict_e::hit ? std::string_view {"could not open the display"} :
                         verdict != pc2d::verdict_e::hit                                      ? pc2d::verdict_name(verdict) :
                                                                                                reval_fail_reason;
        const auto slept_ms = slept_total_ms() - slept_base;
        // §PROBE-SLEEP：卡與 HDR 沒有不符，只是開不了顯示器或編不出來，而且系統睡過或剛醒：不是快取過期，留著再驗一次。
        // 沿用前一定會在回來的顯示器上重新比對卡的身分並真的編一張，不會拿過期的結果去開編碼器
        if (!last && verdict == pc2d::verdict_e::hit && rg::interrupted(slept_ms, since_wake_ms())) {
          BOOST_LOG(warning) << "[VIPLE-PROBE-SLEEP] revalidation interrupted by system sleep ("sv << why << ") ms="sv << ms
                             << " sleptMs="sv << slept_ms << "; waiting for the display and trying once more"sv;
          return cache_try_e::interrupted;
        }
        if (verdict == pc2d::verdict_e::hit || pc2d::miss_drops_cache(verdict, pc2d::k_max_entries)) {
          desktop_probe_cache_invalidate(why);  // verdict 是 hit＝來源相同但開不了或編不出來：存的結果都不可信了
        }
        BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] miss ("sv << why << ") revalidate="sv << codec_str << " ms="sv << ms << " sleptMs="sv << slept_ms;
        return cache_try_e::miss;
      }

      {
        std::lock_guard lk {desktop_probe_cache_mtx};
        desktop_probe_cache.touch(*stored);
      }
      auto &encoder = *chosen_encoder;
      BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] hit encoder="sv << encoder.name << " revalidate="sv << codec_str
                      << " hevc="sv << (encoder.hevc[encoder_t::PASSED] ? 1 : 0) << " hevc10bit="sv << (encoder.hevc[encoder_t::DYNAMIC_RANGE] ? 1 : 0)
                      << " av1="sv << (encoder.av1[encoder_t::PASSED] ? 1 : 0) << " av110bit="sv << (encoder.av1[encoder_t::DYNAMIC_RANGE] ? 1 : 0)
                      << " activeHevcMode="sv << active_hevc_mode << " activeAv1Mode="sv << active_av1_mode
                      << " hdr="sv << (stored->hdr ? 1 : 0) << " ms="sv << ms << " fullProbeMs="sv << full_ms
                      << " savedMs="sv << std::max(0, full_ms - ms);
      return cache_try_e::hit;
    }

    /// §PROBE-CACHE-2D：把剛完成的桌面完整探測結果存起來（每個擷取來源一筆）。存不了的原因寫進 log。
    void desktop_probe_cache_store(const encoder_t &encoder, bool startup, int full_ms) {
      const std::string adapter = encoder_probe_for == &encoder ? encoder_probe_adapter : std::string {};
      const auto uptime = system_uptime_s();
      if (!pc2d::may_store(adapter, (encoder.flags & ALWAYS_REPROBE) != 0, startup, uptime)) {
        // 只是這個 display 說不出身分：別的擷取來源存的那幾筆仍然有效，可以留好幾筆時不清
        if (!adapter.empty() || pc2d::miss_drops_cache(pc2d::verdict_e::adapter_unknown, pc2d::k_max_entries)) {
          desktop_probe_cache_invalidate("this probe result is not cacheable"sv);
        }
        BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] full probe ms="sv << full_ms << " stored=0 ("sv
                        << (adapter.empty()                 ? "display did not report its adapter"sv :
                            (encoder.flags & ALWAYS_REPROBE) ? "encoder always reprobes"sv :
                                                               "startup probe too soon after boot"sv)
                        << " uptime="sv << uptime << "s)"sv;
        return;
      }
      auto k = desktop_probe_config_key();
      k.adapter = adapter;
      k.hdr = encoder_probe_hdr;
      // §REVIEW-1214 PROBE-DOWNGRADE：這次的能力摘要（選中的編碼器在探測順序的位置＋各項能力）
      pc2d::caps_t caps;
      for (std::size_t i = 0; i < encoders.size(); ++i) {
        if (encoders[i] == &encoder) {
          caps.encoder_rank = (int) i;
          break;
        }
      }
      caps.bits = (encoder.h264[encoder_t::PASSED] ? pc2d::cap_h264 : 0u) | (encoder.hevc[encoder_t::PASSED] ? pc2d::cap_hevc : 0u) |
                  (encoder.hevc[encoder_t::DYNAMIC_RANGE] ? pc2d::cap_hevc_10bit : 0u) | (encoder.av1[encoder_t::PASSED] ? pc2d::cap_av1 : 0u) |
                  (encoder.av1[encoder_t::DYNAMIC_RANGE] ? pc2d::cap_av1_10bit : 0u) |
                  (last_encoder_probe_supported_yuv444_for_codec[0] ? pc2d::cap_yuv444_h264 : 0u) |
                  (last_encoder_probe_supported_yuv444_for_codec[1] ? pc2d::cap_yuv444_hevc : 0u) |
                  (last_encoder_probe_supported_yuv444_for_codec[2] ? pc2d::cap_yuv444_av1 : 0u) |
                  (last_encoder_probe_supported_ref_frames_invalidation ? pc2d::cap_rfi : 0u);
      std::optional<pc2d::caps_t> best_caps;
      {
        std::lock_guard lk {desktop_probe_cache_mtx};
        const auto *seen = desktop_probe_best.find(k);
        const auto best = seen ? std::optional<pc2d::best_t> {*seen} : std::nullopt;
        if (pc2d::decide_store(best, k, caps) == pc2d::store_e::skip_downgrade) {
          best_caps = best->caps;
          desktop_probe_best.touch(k);
        } else {
          desktop_probe_cache.put(desktop_probe_cache_entry_t {k, capture_probe_globals(), full_ms}, pc2d::k_max_entries);
          desktop_probe_best.put(pc2d::best_t {k, caps}, pc2d::k_max_entries);
        }
      }
      if (best_caps) {
        desktop_probe_cache_invalidate("this probe found less than an earlier probe on the same adapter"sv);
        BOOST_LOG(warning) << "[VIPLE-PROBE-CACHE-2D] full probe ms="sv << full_ms << " stored=0 (fewer capabilities than the best probe on this adapter:"sv
                           << " rank="sv << caps.encoder_rank << " caps="sv << std::format("{:#x}", caps.bits) << " best rank="sv << best_caps->encoder_rank
                           << " caps="sv << std::format("{:#x}", best_caps->bits) << "); kept out of the cache, so the next launch that needs re-enumeration probes in full again"sv;
        return;
      }
      BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] full probe ms="sv << full_ms << " stored=1 startup="sv << (startup ? 1 : 0)
                      << " adapter="sv << adapter << " hdr="sv << (k.hdr ? 1 : 0) << " rank="sv << caps.encoder_rank << " caps="sv
                      << std::format("{:#x}", caps.bits);
    }
  }  // namespace

  /**
   * @brief probe_encoders() 的本體（呼叫端持有探測的鎖）。
   * @param full_slept_base §PROBE-SLEEP：完整探測開始時的 slept_total_ms()；沿用既有結果或快取時清成 nullopt
   * @param wait_budget_ms §PROBE-SLEEP：這次探測剩下的「等顯示器回來」額度
   * @param redo §PROBE-SLEEP：上一次完整探測被系統睡眠打斷，這次不可以沿用那個 chosen_encoder
   */
  static int probe_encoders_locked(int capture_source, const vr_probe_shape_t *shape, bool vr_cache, std::optional<int64_t> &full_slept_base, int64_t &wait_budget_ms, bool redo);

  int probe_encoders(int capture_source, const vr_probe_shape_t *shape, bool vr_cache) {
    // §REVIEW-1214 PROBE-SERIAL：nvhttp 的 HTTPS 與 HTTP 各有一條執行緒（Simple-Web-Server 的 thread_pool_size 預設 1），
    // 配對裝置走 HTTPS 的 /launch／/resume 與 relay 代理的本機 HTTP /launch／/resume 會同時進來（VR 自我測試也會呼叫，不論在哪條執行緒，序列化都安全）。
    // 探測改的全是行程全域（chosen_encoder、各編碼器能力旗標、encoder_probe_*、probe_encoders_called、快取），兩條同時跑會
    // 互相蓋掉、甚至存進另一張卡的鍵。整個探測序列化；鎖序固定是這把在外、快取的鎖在內（探測裡不會再呼叫 probe_encoders）。
    static std::mutex probe_encoders_mtx;
    std::lock_guard probe_lock {probe_encoders_mtx};

    // §REVIEW-1224 P11-1：一次探測會開擷取好幾次（SDR、HDR、VR 形狀各一次），同一張卡只建一次裝置；探測完就放掉
    platf::capture_device_scope_t devices;
    const bool keep_for_capture = probe_encoders_called && vr_cache;  // 啟動時的探測與自我測試後面沒有接著開擷取
    const auto log_devices = util::fail_guard([&]() {
      if (devices.created() > 0) {
        if (keep_for_capture && chosen_encoder) {
          launch_devices().hold(devices.keep_devices());
        }
        BOOST_LOG(info) << "[VIPLE-CAP-OPEN] encoder probe source="sv << capture_source << " devices created="sv << devices.created() << " reused="sv << devices.reused();
      }
    });

    std::optional<int64_t> full_slept_base = slept_total_ms();
    int64_t wait_budget_ms = rg::k_max_wait_ms;
    if (capture_source != 0) {
      return probe_encoders_locked(capture_source, shape, vr_cache, full_slept_base, wait_budget_ms, false);
    }

    const int rc = probe_encoders_locked(capture_source, shape, vr_cache, full_slept_base, wait_budget_ms, false);
    if (mail::man && mail::man->event<bool>(mail::shutdown)->peek()) {
      return rc;
    }
    const auto slept_ms = full_slept_base ? slept_total_ms() - *full_slept_base : 0;
    if (!rg::redo_full(full_slept_base.has_value(), slept_ms, false)) {
      return rc;
    }
    // 完整探測跑到一半系統睡著：醒來時顯示器還沒回來，前面的編碼器可能已經被誤判成不能用。整個重來一次
    BOOST_LOG(warning) << "[VIPLE-PROBE-SLEEP] the system slept for "sv << slept_ms << " ms during the encoder probe (rc="sv << rc << "); probing again"sv;
    wait_for_display_after_wake(*full_slept_base, wait_budget_ms);
    if (mail::man && mail::man->event<bool>(mail::shutdown)->peek()) {
      return rc;
    }
    return probe_encoders_locked(capture_source, shape, vr_cache, full_slept_base, wait_budget_ms, true);
  }

  static int probe_encoders_locked(int capture_source, const vr_probe_shape_t *shape, bool vr_cache, std::optional<int64_t> &full_slept_base, int64_t &wait_budget_ms, bool redo) {
    const bool vr_probe = capture_source == 1;
    const auto probe_t0 = std::chrono::steady_clock::now();  // §LAUNCH-FAST：完整探測花多久（存進快取，命中時估算省了多少）
    g_probe_failure.store(probe_failure_e::none, std::memory_order_relaxed);
    const auto shutdown_event = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
    auto shutdown_requested = [&]() {
      return shutdown_event && shutdown_event->peek();
    };
    if (shutdown_requested()) {
      full_slept_base.reset();
      return -1;
    }
    // M1b S1-09（§C.6 第 2 點）：VR 探測不碰 output（只在 adapter 上建 device），不受「沒有 active
    // 顯示器時探測會弄壞 DXGI」的閘門限制。UNVERIFIED：headless 且完全沒有 active 顯示器時
    // D3D11CreateDevice＋NVENC 是否安全（host 有 HDMI 誘騙器，無法自然重現）。
    if (!vr_probe && !allow_encoder_probing()) {
      // Error already logged
      // §PROBE-SLEEP：剛睡醒、顯示器還沒啟用的話等它回來再問一次。服務啟動時的探測不等：它擋著後面的 HTTP 服務
      if (!probe_encoders_called || !wait_for_display_after_wake(*full_slept_base, wait_budget_ms) || !allow_encoder_probing()) {
        return -1;
      }
      g_probe_failure.store(probe_failure_e::none, std::memory_order_relaxed);
    }
    if (vr_probe && !shape) {
      BOOST_LOG(error) << "[VIPLE-VR-ENC] probe_encoders(capture_source=1) needs a VR probe shape"sv;
      return -1;
    }

    auto encoder_list = encoders;

    // If we already have a good encoder, check to see if another probe is required
    // M1b S1-09（§C.6 第 5 點）：來源不同時不沿用。桌面連續探測時第二個條件恆真，
    // 短路順序與舊版相同（needs_encoder_reenumeration() 的副作用時機不變）。
    // VR 探測不走這條省略（形狀每個 session 可能不同，也不可以問 needs_encoder_reenumeration()：會吃掉桌面的變動訊號）；
    // 同形狀的沿用由下面的 §VR-PROBE-CACHE 負責。
    // §PROBE-CACHE-2D：這次是不是 main.cpp 的啟動探測（行程裡第一次呼叫）
    const bool startup_probe = !std::exchange(probe_encoders_called, true);
    if (!redo && !vr_probe && chosen_encoder && last_probe_capture_source == capture_source && !(chosen_encoder.load()->flags & ALWAYS_REPROBE) && !platf::needs_encoder_reenumeration()) {
#ifdef _WIN32
      launch_devices().warm_in_background();
#endif
      full_slept_base.reset();
      return 0;
    }

    // §PROBE-CACHE-2D：DXGI 說要重新列舉（改了解析度／更新率、服務啟動後第一場、VR 之後），先看同一張卡、
    // 同一版驅動、同樣設定的完整探測結果能不能沿用（只複驗一次）。卡或驅動變了、複驗失敗才完整探測。
    if (!vr_probe) {
      const auto try_slept_base = slept_total_ms();
      auto cached = desktop_probe_cache_try(false);
      if (cached == cache_try_e::interrupted) {
        wait_for_display_after_wake(try_slept_base, wait_budget_ms);
        cached = desktop_probe_cache_try(true);
      }
      if (cached == cache_try_e::hit) {
        full_slept_base.reset();
        return 0;
      }
    }

    // §VR-PROBE-CACHE：同一張卡、同一個形狀探測過就沿用，只複驗 VR 形狀那一次
    std::optional<vr_probe_cache_key_t> vr_cache_key;
    if (vr_probe && vr_cache) {
      vr_cache_key = vr_probe_cache_key(*shape);
      if (!vr_cache_key) {
        BOOST_LOG(info) << "[VIPLE-VR-ENC] probe cache not used (no adapter picked)"sv;
      } else if (vr_probe_cache_try(*vr_cache_key, *shape)) {
        return 0;
      }
    }

    // §PROBE-SLEEP：要完整探測了，剛睡醒的話先等顯示器回來，免得前面的編碼器因為開不了顯示器被淘汰。
    // 有快取可用時走不到這裡（複驗自己會開顯示器），喚醒後的一般連線不會多等
    if (!vr_probe && !startup_probe) {
      wait_for_display_after_wake(*full_slept_base, wait_budget_ms);
    }

    // Restart encoder selection
    full_slept_base = slept_total_ms();  // §PROBE-SLEEP：前面複驗時睡掉的不算，只看完整探測這一段
    if (shutdown_requested()) {
      full_slept_base.reset();
      return -1;
    }
    bool stopped = false;
    auto previous_encoder = chosen_encoder.load();
    chosen_encoder = nullptr;
    active_hevc_mode = config::video.hevc_mode;
    // VR 也用 AV1（§VR-AV1-DEFAULT：一張卡的 VR 預設就是 AV1，vr/vr_av1_policy.h）：頭盔 0.5.11（kernel 7.2）的 iris 已列
    // AV01 stateful，client 只在硬解可用時才送 AV1；編碼器不支援時 active_av1_mode 會在下面被降成 1，/serverinfo 不宣告、
    // 協商退回 HEVC。av1_mode（主機網頁的 AV1 Support）選停用時這裡就是 1，VR 也跟著不用 AV1。
    active_av1_mode = config::video.av1_mode;
    last_encoder_probe_supported_ref_frames_invalidation = false;
    last_encoder_probe_supported_vr_intra_refresh = false;

    auto adjust_encoder_constraints = [&](encoder_t *encoder) {
      // If we can't satisfy both the encoder and codec requirement, prefer the encoder over codec support
      if (active_hevc_mode == 3 && !encoder->hevc[encoder_t::DYNAMIC_RANGE]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support HEVC Main10 on this system"sv;
        active_hevc_mode = 0;
      } else if (active_hevc_mode == 2 && !encoder->hevc[encoder_t::PASSED]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support HEVC on this system"sv;
        active_hevc_mode = 0;
      }

      if (active_av1_mode == 3 && !encoder->av1[encoder_t::DYNAMIC_RANGE]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support AV1 Main10 on this system"sv;
        active_av1_mode = 0;
      } else if (active_av1_mode == 2 && !encoder->av1[encoder_t::PASSED]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support AV1 on this system"sv;
        active_av1_mode = 0;
      }
    };

    if (!config::video.encoder.empty()) {
      // If there is a specific encoder specified, use it if it passes validation
      KITTY_WHILE_LOOP(auto pos = std::begin(encoder_list), pos != std::end(encoder_list), {
        if (shutdown_requested()) {
          stopped = true;
          break;
        }
        auto encoder = *pos;

        if (encoder->name == config::video.encoder) {
          // Remove the encoder from the list entirely if it fails validation
          if (!validate_encoder(*encoder, previous_encoder && previous_encoder != encoder, capture_source, shape)) {
            pos = encoder_list.erase(pos);
            break;
          }

          // We will return an encoder here even if it fails one of the codec requirements specified by the user
          adjust_encoder_constraints(encoder);

          chosen_encoder = encoder;
          break;
        }

        pos++;
      });

      if (stopped || (chosen_encoder == nullptr && shutdown_requested())) {
        full_slept_base.reset();
        return -1;
      }

      if (chosen_encoder == nullptr) {
        BOOST_LOG(error) << "Couldn't find any working encoder matching ["sv << config::video.encoder << ']';
      }
    }

    BOOST_LOG(info) << "// Testing for available encoders, this may generate errors. You can safely ignore those errors. //"sv;

    // If we haven't found an encoder yet, but we want one with specific codec support, search for that now.
    if (chosen_encoder == nullptr && (active_hevc_mode >= 2 || active_av1_mode >= 2)) {
      KITTY_WHILE_LOOP(auto pos = std::begin(encoder_list), pos != std::end(encoder_list), {
        if (shutdown_requested()) {
          stopped = true;
          break;
        }
        auto encoder = *pos;

        // Remove the encoder from the list entirely if it fails validation
        if (!validate_encoder(*encoder, previous_encoder && previous_encoder != encoder, capture_source, shape)) {
          pos = encoder_list.erase(pos);
          continue;
        }

        // Skip it if it doesn't support the specified codec at all
        if ((active_hevc_mode >= 2 && !encoder->hevc[encoder_t::PASSED]) || (active_av1_mode >= 2 && !encoder->av1[encoder_t::PASSED])) {
          pos++;
          continue;
        }

        // Skip it if it doesn't support HDR on the specified codec
        if ((active_hevc_mode == 3 && !encoder->hevc[encoder_t::DYNAMIC_RANGE]) || (active_av1_mode == 3 && !encoder->av1[encoder_t::DYNAMIC_RANGE])) {
          pos++;
          continue;
        }

        chosen_encoder = encoder;
        break;
      });

      if (stopped || (chosen_encoder == nullptr && shutdown_requested())) {
        full_slept_base.reset();
        return -1;
      }

      if (chosen_encoder == nullptr) {
        BOOST_LOG(error) << "Couldn't find any working encoder that meets HEVC/AV1 requirements"sv;
      }
    }

    // If no encoder was specified or the specified encoder was unusable, keep trying
    // the remaining encoders until we find one that passes validation.
    if (chosen_encoder == nullptr) {
      KITTY_WHILE_LOOP(auto pos = std::begin(encoder_list), pos != std::end(encoder_list), {
        if (shutdown_requested()) {
          stopped = true;
          break;
        }
        auto encoder = *pos;

        // If we've used a previous encoder and it's not this one, we expect this encoder to
        // fail to validate. It will use a slightly different order of checks to more quickly
        // eliminate failing encoders.
        if (!validate_encoder(*encoder, previous_encoder && previous_encoder != encoder, capture_source, shape)) {
          pos = encoder_list.erase(pos);
          continue;
        }

        // We will return an encoder here even if it fails one of the codec requirements specified by the user
        adjust_encoder_constraints(encoder);

        chosen_encoder = encoder;
        break;
      });
    }

    if (stopped || shutdown_requested()) {
      // §STARTUP-STOP（LD-005）：探測途中已要求停止，不報致命錯誤也不寫快取，下次啟動重新探測
      chosen_encoder = nullptr;
      full_slept_base.reset();
      return -1;
    }

    if (chosen_encoder == nullptr) {
      BOOST_LOG(fatal) << "Unable to find display or encoder during startup."sv;
      g_probe_failure.store(probe_failure_e::encoder, std::memory_order_relaxed);
      // VipleStream §K.dd.select: 判斷「使用者有沒有手動指定顯示器」要看 raw config，
      // 不是 map_output_name 的結果。Windows 上 GUID 對不到實體顯示器時映射結果會是
      // 空字串，於是「明明指定了顯示器、而且正是那台不見了」的使用者反而被導向泛用訊息，
      // 錯失唯一有用的線索。
      if (!config::video.adapter_name.empty() || !config::video.output_name.empty()) {
        BOOST_LOG(fatal) << "Please ensure your manually chosen GPU and monitor are connected and powered on."sv;
      } else {
        BOOST_LOG(fatal) << "Please check that a display is connected and powered on."sv;
      }
      return -1;
    }

    BOOST_LOG(info);
    BOOST_LOG(info) << "// Ignore any errors mentioned above, they are not relevant. //"sv;
    BOOST_LOG(info);

    auto &encoder = *chosen_encoder;

#if defined(__linux__) && !defined(__FreeBSD__)
    last_encoder_probe_supported_ref_frames_invalidation = (encoder.flags & REF_FRAMES_INVALIDATION) || ((&encoder == &nvenc) && flat_nvenc_probe_rfi);
#else
    last_encoder_probe_supported_ref_frames_invalidation = (encoder.flags & REF_FRAMES_INVALIDATION);
#endif
    last_probe_capture_source = capture_source;  // M1b S1-09：這次結果屬於哪個來源
#ifdef _WIN32
    // VipleStream 2.0 §VR：隨選 intra refresh（forceIntraRefreshWithFrameCnt）只有 Windows 的
    // 原生 NVENC（nvenc_base）實作；AMF、QSV、軟體編碼、Linux 走 avcodec 的 NVENC 都沒有。
    // M1b S1-09（§C.6 第 4 點）：VR 探測改由實測決定——VR 形狀（1:1、slices=4、intra refresh 開）
    // 的 validate_config 真的過了才算，不再只看「是不是 NVENC」。桌面探測維持舊的判斷。
    if (vr_probe) {
      last_encoder_probe_supported_vr_intra_refresh = (&encoder == &nvenc) && encoder_vr_shape_ok;
      BOOST_LOG(info) << "[VIPLE-VR-ENC] intra refresh: codec="sv << vr_probe_codec_name(vr_probe_video_format(*shape, encoder))
                      << " cnt="sv << shape->ir_frames << " encoder="sv << encoder.name
                      << " shape="sv << shape->packed_w << 'x' << shape->packed_h << '@' << shape->hz
                      << " supported="sv << (last_encoder_probe_supported_vr_intra_refresh ? 1 : 0);
    } else {
      last_encoder_probe_supported_vr_intra_refresh = (&encoder == &nvenc);
    }
#elif defined(__linux__)
    if (vr_probe) {
      last_encoder_probe_supported_vr_intra_refresh = platf::linux_vr::encoder_supports_intra_refresh() && (&encoder == &nvenc) && encoder_vr_shape_ok;
      BOOST_LOG(info) << "[VIPLE-VR-ENC] intra refresh: codec="sv << vr_probe_codec_name(vr_probe_video_format(*shape, encoder))
                      << " cnt="sv << shape->ir_frames << " encoder="sv << encoder.name
                      << " shape="sv << shape->packed_w << 'x' << shape->packed_h << '@' << shape->hz
                      << " supported="sv << (last_encoder_probe_supported_vr_intra_refresh ? 1 : 0);
    }
#else
    if (vr_probe) {
      last_encoder_probe_supported_vr_intra_refresh = false;
    }
#endif
    auto yuv444_supported = [&](int video_format, encoder_t::codec_t &codec_flags) {
      const bool probed = codec_flags[encoder_t::PASSED] && codec_flags[encoder_t::YUV444];
#if defined(__linux__) && !defined(__FreeBSD__)
      // §FLAT-NVENC-444：Linux nvenc 要原生擷取＋GPU 能力＋真的編出 4:4:4；AV1 不宣告
      if (probed && encoder.name == "nvenc"sv) {
        const auto idx = static_cast<std::size_t>(video_format);
        const ::nvenc::cuda_flat::yuv444_declaration_t decl {
          video_format,
          flat_nvenc_probe_yuv444_native[idx],
          flat_nvenc_probe_yuv444_gpu[idx],
          probed,
        };
        return ::nvenc::cuda_flat::may_declare_yuv444(decl);
      }
#else
      (void) video_format;
#endif
      return probed;
    };
    last_encoder_probe_supported_yuv444_for_codec[0] = yuv444_supported(0, encoder.h264);
    last_encoder_probe_supported_yuv444_for_codec[1] = yuv444_supported(1, encoder.hevc);
    last_encoder_probe_supported_yuv444_for_codec[2] = yuv444_supported(2, encoder.av1);

    BOOST_LOG(debug) << "------  h264 ------"sv;
    for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
      auto flag = (encoder_t::flag_e) x;
      BOOST_LOG(debug) << encoder_t::from_flag(flag) << (encoder.h264[flag] ? ": supported"sv : ": unsupported"sv);
    }
    BOOST_LOG(debug) << "-------------------"sv;
    BOOST_LOG(info) << "Found H.264 encoder: "sv << encoder.h264.name << " ["sv << encoder.name << ']';

    if (encoder.hevc[encoder_t::PASSED]) {
      BOOST_LOG(debug) << "------  hevc ------"sv;
      for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
        auto flag = (encoder_t::flag_e) x;
        BOOST_LOG(debug) << encoder_t::from_flag(flag) << (encoder.hevc[flag] ? ": supported"sv : ": unsupported"sv);
      }
      BOOST_LOG(debug) << "-------------------"sv;

      BOOST_LOG(info) << "Found HEVC encoder: "sv << encoder.hevc.name << " ["sv << encoder.name << ']';
    }

    if (encoder.av1[encoder_t::PASSED]) {
      BOOST_LOG(debug) << "------  av1 ------"sv;
      for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
        auto flag = (encoder_t::flag_e) x;
        BOOST_LOG(debug) << encoder_t::from_flag(flag) << (encoder.av1[flag] ? ": supported"sv : ": unsupported"sv);
      }
      BOOST_LOG(debug) << "-------------------"sv;

      BOOST_LOG(info) << "Found AV1 encoder: "sv << encoder.av1.name << " ["sv << encoder.name << ']';
    }

    if (active_hevc_mode == 0) {
      active_hevc_mode = encoder.hevc[encoder_t::PASSED] ? (encoder.hevc[encoder_t::DYNAMIC_RANGE] ? 3 : 2) : 1;
    }

    if (active_av1_mode == 0) {
      active_av1_mode = encoder.av1[encoder_t::PASSED] ? (encoder.av1[encoder_t::DYNAMIC_RANGE] ? 3 : 2) : 1;
    }

    // §VR-PROBE-CACHE：只存「VR 形狀真的驗過」的成功結果；每次都要重探的編碼器（ALWAYS_REPROBE）不存
    if (vr_probe) {
      const auto full_ms = (int) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - probe_t0).count();
      BOOST_LOG(info) << "[VIPLE-LAUNCH-FAST] vr encoder probe source=full ms="sv << full_ms;
      if (vr_cache_key && encoder_vr_shape_ok && !(encoder.flags & ALWAYS_REPROBE)) {
        vr_probe_cache_store(*vr_cache_key, full_ms);
      }
    } else if (const auto slept_ms = slept_total_ms() - *full_slept_base; rg::slept(slept_ms)) {
      // §PROBE-SLEEP：探測期間睡過，結果可能少了能力：不存（probe_encoders 會再探測一次；那次也睡著的話下一場再探）
      BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] full probe stored=0 (the system slept during the probe) sleptMs="sv << slept_ms;
    } else {
      // §PROBE-CACHE-2D：桌面完整探測成功，存起來給下一次 DXGI 要求重新列舉時複驗沿用
      desktop_probe_cache_store(encoder, startup_probe, (int) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - probe_t0).count());
    }

    return 0;
  }

  // Linux only declaration
  typedef int (*vaapi_init_avcodec_hardware_input_buffer_fn)(platf::avcodec_encode_device_t *encode_device, AVBufferRef **hw_device_buf);

  util::Either<avcodec_buffer_t, int> vaapi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    // If an egl hwdevice
    if (encode_device->data) {
      if (((vaapi_init_avcodec_hardware_input_buffer_fn) encode_device->data)(encode_device, &hw_device_buf)) {
        return -1;
      }

      return hw_device_buf;
    }

    auto render_device = config::video.adapter_name.empty() ? nullptr : config::video.adapter_name.c_str();

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VAAPI, render_device, nullptr, 0);
    if (status < 0) {
      char string[AV_ERROR_MAX_STRING_SIZE];
      BOOST_LOG(error) << "Failed to create a VAAPI device: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

#ifdef SUNSHINE_BUILD_VULKAN
  using vulkan_init_avcodec_hardware_input_buffer_fn = int (*)(platf::avcodec_encode_device_t *encode_device, AVBufferRef **hw_device_buf);

  util::Either<avcodec_buffer_t, int> vulkan_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    if (encode_device && encode_device->data) {
      if (((vulkan_init_avcodec_hardware_input_buffer_fn) encode_device->data)(encode_device, &hw_device_buf)) {
        return -1;
      }
      return hw_device_buf;
    }

    // Try render device path first (like VAAPI does), then fallback to device indices
    auto render_device = config::video.adapter_name.empty() ? "/dev/dri/renderD128" : config::video.adapter_name.c_str();

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VULKAN, render_device, nullptr, 0);
    if (status >= 0) {
      BOOST_LOG(info) << "Using Vulkan device: "sv << render_device;
      return hw_device_buf;
    }

    // Fallback: try device indices for multi-GPU systems
    const std::array<const char *, 4> devices = {"1", "0", "2", "3"};
    for (auto device : devices) {
      status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VULKAN, device, nullptr, 0);
      if (status >= 0) {
        BOOST_LOG(info) << "Using Vulkan device index: "sv << device;
        return hw_device_buf;
      }
    }

    BOOST_LOG(error) << "Failed to create a Vulkan device"sv;
    return -1;
  }
#endif

  util::Either<avcodec_buffer_t, int> cuda_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    // §CUDA-CAPTURE-GPU（2026-12-20）：編碼裝置指定了別張卡（Linux 的 KMS 擷取在接螢幕的那張卡）就開那一張；
    // 0＝照舊傳 nullptr（FFmpeg 的預設就是第 0 個），所以沒有指定的平台與路徑完全不變
    const int cuda_index = encode_device ? encode_device->cuda_device_index : 0;
    const std::string cuda_index_text = std::to_string(cuda_index);
    const char *cuda_device_name = cuda_index > 0 ? cuda_index_text.c_str() : nullptr;
    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_CUDA, cuda_device_name, nullptr, 1 /* AV_CUDA_USE_PRIMARY_CONTEXT */);
    if (status < 0) {
      // §CUDA-CAPTURE-GPU（2026-12-20）：同一個行程先後用過兩張卡之後，另一張卡的 primary context 可能已經被別的
      // 元件以不同旗標啟用，FFmpeg 會拒絕（"Primary context already active with incompatible flags"）——12-20 實測：
      // 啟動探測走 KMS 擷取（第 1 張卡），接著的虛擬螢幕場次要第 0 張卡就整場沒有影像。primary context 的旗標啟用後
      // 改不了，所以改用這個裝置自己的 context 再試一次；編碼與 GL 互通都只認 FFmpeg 給的那個 context，不需要是 primary。
      char string[AV_ERROR_MAX_STRING_SIZE];
      BOOST_LOG(warning) << "[VIPLE-CUDA-GPU] primary context of CUDA device "sv << cuda_index << " could not be used ("sv
                         << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status) << "); retrying with a private context"sv;
      hw_device_buf.reset();
      status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_CUDA, cuda_device_name, nullptr, 0);
    }
    if (status < 0) {
      char string[AV_ERROR_MAX_STRING_SIZE];
      BOOST_LOG(error) << "Failed to create a CUDA device: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

  util::Either<avcodec_buffer_t, int> vt_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0);
    if (status < 0) {
      char string[AV_ERROR_MAX_STRING_SIZE];
      BOOST_LOG(error) << "Failed to create a VideoToolbox device: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

#ifdef _WIN32
}

void do_nothing(void *) {
}

namespace video {
  util::Either<avcodec_buffer_t, int> dxgi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    if (!encode_device || !encode_device->data) {
      return -1;
    }
    avcodec_buffer_t ctx_buf {av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)};
    if (!ctx_buf || !ctx_buf->data) {
      return -1;
    }
    auto ctx = (AVD3D11VADeviceContext *) ((AVHWDeviceContext *) ctx_buf->data)->hwctx;

    std::fill_n((std::uint8_t *) ctx, sizeof(AVD3D11VADeviceContext), 0);

    auto device = (ID3D11Device *) encode_device->data;

    device->AddRef();
    ctx->device = device;

    ctx->lock_ctx = (void *) 1;
    ctx->lock = do_nothing;
    ctx->unlock = do_nothing;

    auto err = av_hwdevice_ctx_init(ctx_buf.get());
    if (err) {
      char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
      BOOST_LOG(error) << "Failed to create FFMpeg hardware device context: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, err);

      return err;
    }

    return ctx_buf;
  }
#endif

  int start_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {
    capture_thread_ctx.encoder_p = chosen_encoder.load();
    if (!capture_thread_ctx.encoder_p) {
      return -1;  // §REVIEW-1223 R5-5：這一瞬間又開始重新探測；capture_async 拿不到 ref 就結束這一場
    }
    capture_thread_ctx.reinit_event.reset();

    capture_thread_ctx.capture_ctx_queue = std::make_shared<safe::queue_t<capture_ctx_t>>(30);

    capture_thread_ctx.capture_thread = std::thread {
      captureThread,
      capture_thread_ctx.capture_ctx_queue,
      std::ref(capture_thread_ctx.display_wp),
      std::ref(capture_thread_ctx.reinit_event),
      std::ref(*capture_thread_ctx.encoder_p)
    };

    return 0;
  }

  void end_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {
    capture_thread_ctx.capture_ctx_queue->stop();

    capture_thread_ctx.capture_thread.join();
  }

  int start_capture_sync(capture_thread_sync_ctx_t &ctx) {
    const encoder_t *encoder = chosen_encoder.load();
    if (!encoder) {
      return -1;  // §REVIEW-1223 R5-5
    }
    std::thread {captureThreadSync, encoder}.detach();
    return 0;
  }

  void end_capture_sync(capture_thread_sync_ctx_t &ctx) {
  }

  platf::mem_type_e map_base_dev_type(AVHWDeviceType type) {
    switch (type) {
      case AV_HWDEVICE_TYPE_D3D11VA:
        return platf::mem_type_e::dxgi;
      case AV_HWDEVICE_TYPE_VAAPI:
        return platf::mem_type_e::vaapi;
#ifdef SUNSHINE_BUILD_VULKAN
      case AV_HWDEVICE_TYPE_VULKAN:
        return platf::mem_type_e::vulkan;
#endif
      case AV_HWDEVICE_TYPE_CUDA:
        return platf::mem_type_e::cuda;
      case AV_HWDEVICE_TYPE_NONE:
        return platf::mem_type_e::system;
      case AV_HWDEVICE_TYPE_VIDEOTOOLBOX:
        return platf::mem_type_e::videotoolbox;
      default:
        return platf::mem_type_e::unknown;
    }

    return platf::mem_type_e::unknown;
  }

  platf::pix_fmt_e map_pix_fmt(AVPixelFormat fmt) {
    switch (fmt) {
      case AV_PIX_FMT_VUYX:
        return platf::pix_fmt_e::ayuv;
      case AV_PIX_FMT_XV30:
        return platf::pix_fmt_e::y410;
      case AV_PIX_FMT_YUV420P10:
        return platf::pix_fmt_e::yuv420p10;
      case AV_PIX_FMT_YUV420P:
        return platf::pix_fmt_e::yuv420p;
      case AV_PIX_FMT_NV12:
        return platf::pix_fmt_e::nv12;
      case AV_PIX_FMT_P010:
        return platf::pix_fmt_e::p010;
      default:
        return platf::pix_fmt_e::unknown;
    }

    return platf::pix_fmt_e::unknown;
  }

}  // namespace video
