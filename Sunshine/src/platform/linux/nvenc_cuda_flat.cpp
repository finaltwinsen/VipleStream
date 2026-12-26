/**
 * @file src/platform/linux/nvenc_cuda_flat.cpp
 * @brief Linux 平面串流的原生 CUDA NVENC。動態載入 libcuda／libnvidia-encode（跟 VR 的 nvenc_cuda 同一套），
 *        影像轉換用 graphics.cpp 的 EGL/GL 路徑再到 CUDA，編碼重用 nvenc_base（與 Windows 平面相同）。
 *
 * 4:2:0 的任何一步不符（開不起來）交回 video.cpp 的 FFmpeg 路徑；4:4:4 只走原生、失敗就結束該場
 * （§FLAT-NVENC-444）。HDR 的色彩描述與 IDR 中繼資料（HEVC SEI 137／144、AV1 metadata OBU）由原生路徑提供。
 * 這裡不碰 VR 的 NvencCuda。
 */
#include "src/platform/linux/nvenc_cuda_flat.h"

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/nvenc/nvenc_base.h"
#include "src/nvenc/nvenc_colorspace.h"
#include "src/nvenc/nvenc_config.h"
#include "src/nvenc/nvenc_cuda_flat_policy.h"
#include "src/nvenc/nvenc_hdr_metadata.h"
#include "src/nvenc/nvenc_open_lock.h"
#include "src/nvenc/nvenc_utils.h"
#include "src/platform/linux/capture_import_diag.h"
#include "src/platform/linux/cuda_device_pick.h"
#include "src/platform/linux/cuda.h"
#include "src/platform/linux/drm_broker.h"
#include "src/platform/linux/flat_mv_gpu_hint.h"
#include "src/platform/linux/graphics.h"
#include "src/platform/linux/misc.h"
#include "src/platform/common.h"
#include "src/retry_load.h"
#include "src/utility.h"
#include "src/video.h"
#include "src/video_colorspace.h"

// platform includes
#if defined(__linux__) && !defined(__FreeBSD__)
  #include <dlfcn.h>
  #include <fcntl.h>
  #include <unistd.h>

  #include <algorithm>
  #include <cctype>
  #include <cstring>
  #include <filesystem>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <vector>

  #include <ffnvcodec/dynlink_cuda.h>
  // 動態載入的函式庫留在行程裡（跟 VR 的 nvenc_cuda 相同），失敗由我們自己印。
  #define FFNV_LOG_FUNC(logctx, msg, ...) \
    do { \
    } while (0)
  #define FFNV_DEBUG_LOG_FUNC(logctx, msg, ...) \
    do { \
    } while (0)
  #include <ffnvcodec/dynlink_loader.h>

extern "C" {
  #include <libavutil/pixdesc.h>
  #include <libavutil/pixfmt.h>
}

namespace fs = std::filesystem;

namespace platf::flat_nvenc {
  namespace {

    // §REVIEW-1223 R5-3：第一次載入失敗不當成最後結果（retry_load.h）。*_load_functions 失敗時自己釋放、關掉函式庫
    template<class Functions, int (*Load)(Functions **, void *)>
    struct library_t {
      Functions *fn = nullptr;
      bool ready = false;
      std::string error;

      bool load() {
        ready = Load(&fn, nullptr) == 0;
        if (!ready) {
          fn = nullptr;
        }
        return ready;
      }
    };

    CudaFunctions *cuda_functions() {
      static auto *holder = new retry_load::holder_t<library_t<CudaFunctions, cuda_load_functions>>;
      return holder->get().fn;
    }

    NvencFunctions *nvenc_functions() {
      static auto *holder = new retry_load::holder_t<library_t<NvencFunctions, nvenc_load_functions>>;
      return holder->get().fn;
    }

    std::string cuda_error_text(CudaFunctions *cu, CUresult result) {
      const char *name = nullptr;
      if (cu != nullptr && cu->cuGetErrorName != nullptr && cu->cuGetErrorName(result, &name) == CUDA_SUCCESS && name != nullptr) {
        return name;
      }
      return "cuda error " + std::to_string(static_cast<int>(result));
    }

    bool push_context(CudaFunctions *cu, CUcontext ctx) {
      return cu != nullptr && cu->cuCtxPushCurrent != nullptr && cu->cuCtxPushCurrent(ctx) == CUDA_SUCCESS;
    }

    void pop_context(CudaFunctions *cu) {
      if (cu != nullptr && cu->cuCtxPopCurrent != nullptr) {
        CUcontext old = nullptr;
        cu->cuCtxPopCurrent(&old);
      }
    }

    struct ctx_scope_t {
      CudaFunctions *cu = nullptr;
      bool pushed = false;
      ctx_scope_t(CudaFunctions *cu, CUcontext ctx):
          cu(cu) {
        pushed = push_context(cu, ctx);
      }
      ~ctx_scope_t() {
        if (pushed) {
          pop_context(cu);
        }
      }
      explicit operator bool() const {
        return pushed;
      }
    };

    /// 跟 cuda.cpp 的 cuda_pick 同一條規則：擷取在哪張卡，CUDA 就用那張；查不到沿用 fallback。
    int pick_cuda_device(CudaFunctions *cu, uint64_t capture_rdev, int fallback) {
      int count = 0;
      if (cu == nullptr || cu->cuDeviceGetCount == nullptr || cu->cuDeviceGetCount(&count) != CUDA_SUCCESS || count <= 0) {
        return -1;
      }
      if (capture_rdev == platf::flat_mv_hint::k_none) {
        return (fallback >= 0 && fallback < count) ? fallback : 0;
      }
      std::vector<cuda_pick::cuda_dev_t> devs;
      for (int i = 0; i < count && i < 16; ++i) {
        CUdevice device = 0;
        char bdf[32] {};
        std::uint64_t card_rdev = cuda_pick::k_none;
        std::uint64_t render_rdev = cuda_pick::k_none;
        if (cu->cuDeviceGet != nullptr && cu->cuDeviceGet(&device, i) == CUDA_SUCCESS &&
            cu->cuDeviceGetPCIBusId != nullptr && cu->cuDeviceGetPCIBusId(bdf, sizeof(bdf), device) == CUDA_SUCCESS) {
          for (char *p = bdf; *p != '\0'; ++p) {
            *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
          }
          std::error_code ec;
          const fs::path drm_dir = fs::path("/sys/bus/pci/devices") / bdf / "drm";
          for (fs::directory_iterator it {drm_dir, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto name = it->path().filename().generic_string();
            if (name.rfind("card", 0) == 0) {
              card_rdev = platf::flat_mv_hint::rdev_of_path(("/dev/dri/" + name).c_str());
            } else if (name.rfind("renderD", 0) == 0) {
              render_rdev = platf::flat_mv_hint::rdev_of_path(("/dev/dri/" + name).c_str());
            }
          }
        }
        devs.push_back({i, card_rdev, render_rdev});
      }
      return cuda_pick::pick_index(capture_rdev, devs);
    }

    /// 找出這個 CUDA 裝置的 DRM primary node（跟 cuda.cpp 的 open_drm_fd_for_cuda_device 相同）。
    file_t open_drm_card_for_cuda_device(CudaFunctions *cu, int index) {
      file_t result;
      if (cu == nullptr || cu->cuDeviceGet == nullptr || cu->cuDeviceGetPCIBusId == nullptr) {
        return result;
      }
      CUdevice device = 0;
      char bdf[32] {};
      if (cu->cuDeviceGet(&device, index) != CUDA_SUCCESS || cu->cuDeviceGetPCIBusId(bdf, sizeof(bdf), device) != CUDA_SUCCESS) {
        return result;
      }
      for (char *p = bdf; *p != '\0'; ++p) {
        *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
      }
      std::error_code ec;
      const fs::path drm_dir = fs::path("/sys/bus/pci/devices") / bdf / "drm";
      for (fs::directory_iterator it {drm_dir, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().generic_string();
        if (name.rfind("card", 0) != 0) {
          continue;
        }
        const std::string path = "/dev/dri/" + name;
  #ifdef SUNSHINE_BUILD_DRM
        const int fd = platf::drm_broker::open_card(path.c_str());
  #else
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  #endif
        if (fd >= 0) {
          result.el = fd;
          return result;
        }
      }
      return result;
    }

    /// §FLAT-NVENC：把 SS_HDR_METADATA 換成純資料，數值單位不變（primaries 為 R、G、B 順序）。
    ::nvenc::hdr_metadata::metadata_t to_hdr_metadata(const SS_HDR_METADATA &src) {
      ::nvenc::hdr_metadata::metadata_t out;
      for (int i = 0; i < 3; ++i) {
        out.display_primaries[i][0] = src.displayPrimaries[i].x;
        out.display_primaries[i][1] = src.displayPrimaries[i].y;
      }
      out.white_point[0] = src.whitePoint.x;
      out.white_point[1] = src.whitePoint.y;
      out.max_display_luminance = src.maxDisplayLuminance;
      out.min_display_luminance = src.minDisplayLuminance;
      out.max_cll = src.maxContentLightLevel;
      out.max_fall = src.maxFrameAverageLightLevel;
      return out;
    }

    /// nvenc_base 的 CUDA 版本：輸入是我們轉好的 NV12／P010 device pointer，所有 NVENC 呼叫都在我們的 context 上。
    class flat_nvenc_base_t: public ::nvenc::nvenc_base {
    public:
      /// stream 指向影像轉換與複製用的那條 CUDA stream，要活得比編碼器久
      flat_nvenc_base_t(CudaFunctions *cu, CUcontext ctx, CUstream *stream, CUdeviceptr input, size_t pitch, NV_ENC_BUFFER_FORMAT format, int video_format, const ::nvenc::hdr_metadata::metadata_t *hdr_metadata):
          nvenc_base(NV_ENC_DEVICE_TYPE_CUDA),
          cu_(cu),
          ctx_(ctx),
          stream_(stream),
          input_(input),
          pitch_(pitch),
          format_(format),
          video_format_(video_format),
          hdr_metadata_(hdr_metadata) {
        device = ctx_;
      }

      ~flat_nvenc_base_t() override {
        shutdown();
      }

      void shutdown() {
        if (encoder == nullptr) {
          return;
        }
        if (ctx_scope_t scope {cu_, ctx_}) {
          destroy_encoder();
        }
      }

      const std::string &error_text() const {
        return last_nvenc_error_string;
      }

      bool rfi_enabled() const {
        return encoder_params.rfi;
      }

      bool create_encoder(const ::nvenc::nvenc_config &config, const video::config_t &client_config, const ::nvenc::nvenc_colorspace_t &colorspace, NV_ENC_BUFFER_FORMAT buffer_format) override {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          return false;
        }
        gpu_ordered_ = false;
        if (!nvenc_base::create_encoder(config, client_config, colorspace, buffer_format)) {
          return false;
        }
        // §REVIEW-1224 P2-3：讓 NVENC 接在我們的 stream 後面，輸入的複製由 GPU 端排隊，編碼執行緒不必等它做完。
        // SDK 9.1（API 9.1）就有這個函式，我們最低要求 11.0；標頭註解寫只給 NVCUVID 用，但 FFmpeg 的 CUDA 輸入一直這樣用。
        // 每張都等到 nvEncLockBitstream 才返回，下一張不會覆寫還在讀的輸入。驅動不收就照舊由 CPU 等。
        gpu_ordered_ = stream_ != nullptr && nvenc->nvEncSetIOCudaStreams != nullptr &&
                       !nvenc_failed(nvenc->nvEncSetIOCudaStreams(encoder, stream_, stream_));
        if (!gpu_ordered_) {
          BOOST_LOG(warning) << "[VIPLE-FLAT-NVENC] nvEncSetIOCudaStreams not available (" << (nvenc->nvEncSetIOCudaStreams != nullptr ? last_nvenc_error_string : std::string {"missing"})
                             << "); waiting for every input copy on the CPU";
        }
        return true;
      }

      /// NVENC 自己排在輸入的複製之後；false＝送編碼前要由 CPU 等複製做完
      bool gpu_ordered() const {
        return gpu_ordered_;
      }

      ::nvenc::nvenc_encoded_frame encode_frame(uint64_t frame_index, bool force_idr, uint32_t force_intra_refresh_frames, const std::function<void()> &on_submitted) override {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          return {};
        }
        auto frame = nvenc_base::encode_frame(frame_index, force_idr, force_intra_refresh_frames, on_submitted);
        // §FLAT-NVENC：HDR 只在 IDR 寫入靜態中繼資料；SDR 時 hdr_metadata_ 為空，不增加每張的工作。
        if (hdr_metadata_ != nullptr && frame.idr && !frame.data.empty()) {
          if (!::nvenc::hdr_metadata::inject_idr_metadata(video_format_, frame.data, *hdr_metadata_) && !hdr_warned_) {
            hdr_warned_ = true;
            BOOST_LOG(warning) << "[VIPLE-FLAT-NVENC] HDR metadata not written: could not find the IDR insertion point";
          }
        }
        return frame;
      }

      bool reconfigure_bitrate(int bitrate_kbps, int framerate, bool force_idr) override {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          return false;
        }
        return nvenc_base::reconfigure_bitrate(bitrate_kbps, framerate, force_idr);
      }

      bool reconfigure_framerate(int framerate) override {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          return false;
        }
        return nvenc_base::reconfigure_framerate(framerate);
      }

      bool invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) override {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          return false;
        }
        return nvenc_base::invalidate_ref_frames(first_frame, last_frame);
      }

      bool vr_invalidate_from(uint64_t first_frame) override {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          return false;
        }
        return nvenc_base::vr_invalidate_from(first_frame);
      }

    protected:
      bool init_library() override {
        std::lock_guard lock {::nvenc::version_mutex()};  // §REVIEW-1223 R5-2
        return recreate_function_list();
      }

      bool create_and_register_input_buffer() override {
        NV_ENC_REGISTER_RESOURCE resource {min_struct_version(NV_ENC_REGISTER_RESOURCE_VER, ::nvenc::sdk12_ver::register_resource, 3, 4)};
        resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
        resource.width = encoder_params.width;
        resource.height = encoder_params.height;
        resource.pitch = static_cast<uint32_t>(pitch_);
        resource.resourceToRegister = reinterpret_cast<void *>(input_);
        resource.bufferFormat = format_;
        resource.bufferUsage = NV_ENC_INPUT_IMAGE;
        if (nvenc_failed(nvenc->nvEncRegisterResource(encoder, &resource))) {
          BOOST_LOG(error) << "[VIPLE-FLAT-NVENC] nvEncRegisterResource failed: " << last_nvenc_error_string;
          return false;
        }
        registered_input_buffer = resource.registeredResource;
        return true;
      }

      bool synchronize_input_buffer() override {
        return true;
      }

      uint32_t driver_max_api_version() override {
        NvencFunctions *lib = nvenc_functions();
        if (lib == nullptr || lib->NvEncodeAPIGetMaxSupportedVersion == nullptr) {
          return 0;
        }
        uint32_t version = 0;
        if (lib->NvEncodeAPIGetMaxSupportedVersion(&version) != NV_ENC_SUCCESS) {
          return 0;
        }
        return version;
      }

      bool recreate_function_list() override {
        NvencFunctions *lib = nvenc_functions();
        if (lib == nullptr || lib->NvEncodeAPICreateInstance == nullptr) {
          return false;
        }
        auto list = std::make_shared<NV_ENCODE_API_FUNCTION_LIST>();
        list->version = min_struct_version(NV_ENCODE_API_FUNCTION_LIST_VER, ::nvenc::sdk12_ver::function_list);
        if (lib->NvEncodeAPICreateInstance(list.get()) != NV_ENC_SUCCESS) {
          return false;
        }
        nvenc = std::move(list);
        return true;
      }

    private:
      CudaFunctions *cu_ = nullptr;
      CUcontext ctx_ = nullptr;
      CUstream *stream_ = nullptr;
      bool gpu_ordered_ = false;
      CUdeviceptr input_ = 0;
      size_t pitch_ = 0;
      NV_ENC_BUFFER_FORMAT format_ = NV_ENC_BUFFER_FORMAT_NV12;
      int video_format_ = 0;
      const ::nvenc::hdr_metadata::metadata_t *hdr_metadata_ = nullptr;
      bool hdr_warned_ = false;
    };

    void copy_device_fields(const platf::encode_device_t &from, platf::encode_device_t &to) {
      to.colorspace = from.colorspace;
      to.flat_mv_codec = from.flat_mv_codec;
      to.flat_mv_cell_log2 = from.flat_mv_cell_log2;
      to.flat_mv_fps = from.flat_mv_fps;
      to.flat_mv_open_fps = from.flat_mv_open_fps;
      to.flat_mv_test_delay_ms = from.flat_mv_test_delay_ms;
      to.flat_mv_test_delay_secs = from.flat_mv_test_delay_secs;
      to.flat_mv_content_paced = from.flat_mv_content_paced;
      to.flat_mv_gpu_integrated = from.flat_mv_gpu_integrated;
      to.flat_mv_origin_x = from.flat_mv_origin_x;
      to.flat_mv_origin_y = from.flat_mv_origin_y;
      to.flat_mv_region_w = from.flat_mv_region_w;
      to.flat_mv_region_h = from.flat_mv_region_h;
      to.flat_mv_enc_w = from.flat_mv_enc_w;
      to.flat_mv_enc_h = from.flat_mv_enc_h;
      to.capture_drm_rdev = from.capture_drm_rdev;
      to.encoder_drm_rdev = from.encoder_drm_rdev;
      to.vr_mv_mode = from.vr_mv_mode;
      to.vr_mv_fps = from.vr_mv_fps;
      to.vr_mv_tile_w = from.vr_mv_tile_w;
      to.vr_mv_tile_h = from.vr_mv_tile_h;
      to.vr_mv_fovea_pct = from.vr_mv_fovea_pct;
      to.vr_mv_fovea_inset_u0 = from.vr_mv_fovea_inset_u0;
      to.vr_mv_tan_w = from.vr_mv_tan_w;
      to.vr_mv_tan_h = from.vr_mv_tan_h;
      to.vr_mv_ipd_m = from.vr_mv_ipd_m;
      to.vr_mv_cx_l = from.vr_mv_cx_l;
      to.vr_mv_cx_r = from.vr_mv_cx_r;
      to.vr_mv_cy_l = from.vr_mv_cy_l;
      to.vr_mv_cy_r = from.vr_mv_cy_r;
      to.vr_mv_enc_div = from.vr_mv_enc_div;
      to.vr_mv_live_fps = from.vr_mv_live_fps;
      to.vr_mv_video_kbps = from.vr_mv_video_kbps;
      to.vr_mv_test_delay_ms = from.vr_mv_test_delay_ms;
      to.vr_mv_test_delay_secs = from.vr_mv_test_delay_secs;
    }

    void log_path(const char *path, const std::string &reason, bool enabled) {
      if (enabled) {
        BOOST_LOG(info) << "[VIPLE-FLAT-NVENC] path=" << path << " reason=" << reason;
      }
    }

    class flat_nvenc_device_t: public platf::nvenc_encode_device_t {
    public:
      flat_nvenc_device_t(std::unique_ptr<platf::avcodec_encode_device_t> legacy, const video::config_t &config, int display_width, int display_height, int offset_x, int offset_y, bool log_path_line, const SS_HDR_METADATA *hdr_metadata):
          legacy_(std::move(legacy)),
          log_enabled_(log_path_line),
          out_w_(config.width > 0 ? config.width : display_width),
          out_h_(config.height > 0 ? config.height : display_height),
          in_w_(display_width > 0 ? display_width : out_w_),
          in_h_(display_height > 0 ? display_height : out_h_),
          offset_x_(offset_x),
          offset_y_(offset_y) {
        if (hdr_metadata != nullptr) {
          hdr_display_ = *hdr_metadata;
        }
        copy_device_fields(*legacy_, *this);
      }

      ~flat_nvenc_device_t() override {
        cleanup();
      }

      bool init_encoder(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) override {
        yuv444_ = client_config.chromaSamplingType == 1;

        if (out_w_ <= 0 || out_h_ <= 0 || (out_w_ % 2) != 0 || (out_h_ % 2) != 0) {
          return fail("size-unsupported");
        }
        const bool ten_bit = colorspace.bit_depth == 10;
        planar444_ = yuv444_;
        if (planar444_) {
          // §FLAT-NVENC-444：三平面 8／10-bit 4:4:4，10-bit 的 10 位元值放 16-bit 容器高位
          sw_format_ = ten_bit ? AV_PIX_FMT_YUV444P10 : AV_PIX_FMT_YUV444P;
        } else {
          sw_format_ = ten_bit ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
        }
        const NV_ENC_BUFFER_FORMAT buffer_format = planar444_ ?
                                                    (ten_bit ? NV_ENC_BUFFER_FORMAT_YUV444_10BIT : NV_ENC_BUFFER_FORMAT_YUV444) :
                                                    (ten_bit ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12);

        cu_ = cuda_functions();
        if (cu_ == nullptr) {
          return fail("cuda-unavailable");
        }
        if (cu_->cuInit(0) != CUDA_SUCCESS) {
          return fail("cuda-init-failed");
        }
        const int fallback_index = legacy_ ? legacy_->cuda_device_index : 0;
        const uint64_t capture_rdev = legacy_ ? legacy_->capture_drm_rdev : 0;
        const int device_index = pick_cuda_device(cu_, capture_rdev, fallback_index);
        if (device_index < 0) {
          return fail("cuda-device-unavailable");
        }
        chosen_device_ = device_index;
        CUdevice device = 0;
        if (cu_->cuDeviceGet == nullptr || cu_->cuDeviceGet(&device, device_index) != CUDA_SUCCESS) {
          return fail("cuda-device-unavailable");
        }
        // §REVIEW-1224 P2-3：等 GPU 時讓出 CPU。旗標 0 在一般機器上是忙等，而這條執行緒優先權高，會跟遊戲搶核心。
        // FFmpeg 自己建的 CUDA context 也是這個旗標
        if (cu_->cuCtxCreate == nullptr || cu_->cuCtxCreate(&ctx_, CU_CTX_SCHED_BLOCKING_SYNC, device) != CUDA_SUCCESS) {
          ctx_ = nullptr;
          return fail("cuda-context-failed");
        }
        pop_context(cu_);  // cuCtxCreate 會推上目前執行緒；之後都用 ctx_scope_t

        if (!setup_conversion(colorspace)) {
          return fail(reason_.c_str());
        }

        if (hdr_display_ && video::colorspace_is_hdr(colorspace) && client_config.videoFormat != 0) {
          hdr_metadata_ = to_hdr_metadata(*hdr_display_);
        } else {
          hdr_metadata_.reset();
        }
        enc_ = std::make_unique<flat_nvenc_base_t>(
          cu_, ctx_, &stream_, nv12_, pitch_, buffer_format, client_config.videoFormat, hdr_metadata_ ? &*hdr_metadata_ : nullptr
        );
        video::config_t cfg = client_config;
        if (config::video.max_bitrate > 0) {
          cfg.bitrate = std::min(cfg.bitrate, config::video.max_bitrate);
        }
        const auto nvenc_colorspace = ::nvenc::nvenc_colorspace_from_sunshine_colorspace(colorspace);
        if (!enc_->create_encoder(config::video.nv, cfg, nvenc_colorspace, buffer_format)) {
          last_detail_ = enc_->error_text();
          return fail("nvenc-open-failed");
        }
        nvenc = enc_.get();
        rfi_ = enc_->rfi_enabled();
        return true;
      }

      int convert(platf::img_t &img) override {
        if (enc_ == nullptr) {
          return -1;
        }
        bool drew = false;
        auto *desc = dynamic_cast<egl::img_descriptor_t *>(&img);
        if (desc != nullptr && desc->sequence != 0 && desc->sd.fds[0] >= 0) {
          // 同一張擷取影像（畫面沒變、只移游標）不重新匯入，跟 cuda.cpp 的 gl_cuda_vram_t 同一條規則
          if (desc->sequence > sequence_ || !rgb_) {
            sequence_ = desc->sequence;
            rgb_.reset();
            auto rgb = egl::import_source(egl_display_.get(), desc->sd);
            if (!rgb) {
              if (const auto nth = platf::import_diag::note_fail(); platf::import_diag::should_log_failure(nth)) {
                BOOST_LOG(warning) << "[VIPLE-CAP-IMPORT] dmabuf import into the native CUDA encoder's EGL failed (failure #" << nth << ", imported ok so far " << platf::import_diag::ok_count()
                                   << "): " << desc->sd.width << 'x' << desc->sd.height << " fourcc=" << platf::import_diag::fourcc_text(desc->sd.fourcc)
                                   << " modifier=" << util::log_hex(desc->sd.modifier) << " capture-drm=" << platf::import_diag::dev_text(capture_drm_rdev)
                                   << " encoder-drm=" << platf::import_diag::dev_text(encoder_drm_rdev);
              }
              set_last_error("could not import capture dmabuf");
              return -1;
            }
            platf::import_diag::note_ok();
            rgb_.emplace(std::move(*rgb));
          }
          sws_.load_vram(*desc, offset_x_, offset_y_, (*rgb_)->tex[0]);
          drew = true;
        }
        if (!drew && img.data && reinterpret_cast<std::uintptr_t>(img.data) != static_cast<std::uintptr_t>(-1) && img.width > 0 && img.height > 0) {
          sws_.load_ram(img);
          drew = true;
        }
        if (!drew) {
          // 佔位／空白幀（例如 dummy_img 沒有像素）：用黑色 0 跑同一條色彩轉換
          std::vector<std::uint8_t> black(static_cast<size_t>(in_w_) * static_cast<size_t>(in_h_) * 4u, 0);
          platf::img_t blank;
          blank.width = in_w_;
          blank.height = in_h_;
          blank.pixel_pitch = 4;
          blank.row_pitch = in_w_ * 4;
          blank.data = black.data();
          sws_.load_ram(blank);
        }
        if (sws_.convert(target_->buf) != 0) {
          set_last_error("GL conversion failed");
          return -1;
        }
        if (!copy_planes_to_cuda()) {
          return -1;
        }
        return 0;
      }

      bool flat_mv_take(std::vector<std::uint8_t> &) override {
        return false;  // Linux 的平面向量由 flat_mv_vk 提供
      }

      bool native_rfi() const {
        return rfi_;
      }

      // §FLAT-NVENC-444：探測宣告用，只有建立成功後 nvenc_base 才有值
      bool gpu_supports_yuv444() const {
        return enc_ != nullptr && enc_->gpu_yuv444_encode_supported();
      }

      void log_native_once() {
        if (log_enabled_ && !native_logged_ && enc_ != nullptr) {
          native_logged_ = true;
          BOOST_LOG(info) << "[VIPLE-FLAT-NVENC] path=native reason=ok sync=" << (enc_->gpu_ordered() ? "gpu" : "cpu");
        }
      }

      std::unique_ptr<platf::avcodec_encode_device_t> take_fallback() {
        if (!legacy_) {
          return nullptr;
        }
        legacy_->cuda_device_index = chosen_device_ >= 0 ? chosen_device_ : legacy_->cuda_device_index;
        copy_device_fields(*this, *legacy_);
        legacy_->encoder_drm_rdev = encoder_drm_rdev != 0 ? encoder_drm_rdev : legacy_->encoder_drm_rdev;
        cleanup();
        return std::move(legacy_);
      }

      std::string last_error() const {
        return error_;
      }

    private:
      bool fail(const char *reason) {
        reason_ = reason != nullptr ? reason : "unsupported";
        error_ = reason_ + (last_detail_.empty() ? std::string {} : ": " + last_detail_);
        if (!logged_) {
          logged_ = true;
          // §FLAT-NVENC-444：4:4:4 沒有 FFmpeg 退路，不是 path=ffmpeg
          log_path(yuv444_ ? "failed" : "ffmpeg", reason_, log_enabled_);
        }
        cleanup();
        return false;
      }

      void set_last_error(const std::string &text) {
        last_detail_ = text;
        error_ = text;
      }

      bool setup_conversion(const video::sunshine_colorspace_t &colorspace) {
        file_ = open_drm_card_for_cuda_device(cu_, chosen_device_);
        if (file_.el < 0) {
          last_detail_ = "could not open the DRM card node";
          reason_ = "drm-open-failed";
          return false;
        }
        encoder_drm_rdev = platf::flat_mv_hint::note_encoder_fd(file_.el);
        gbm_.reset(gbm::create_device(file_.el));
        if (!gbm_) {
          last_detail_ = "gbm create_device failed";
          reason_ = "gbm-failed";
          return false;
        }
        egl_display_ = egl::make_display(gbm_.get());
        if (!egl_display_) {
          last_detail_ = "EGL display failed";
          reason_ = "egl-failed";
          return false;
        }
        auto ctx = egl::make_ctx(egl_display_.get());
        if (!ctx) {
          last_detail_ = "EGL context failed";
          reason_ = "egl-failed";
          return false;
        }
        egl_ctx_ = std::move(*ctx);

        auto sws = egl::sws_t::make(in_w_, in_h_, out_w_, out_h_, sw_format_);
        if (!sws) {
          last_detail_ = "GL converter failed";
          reason_ = "gl-converter-failed";
          return false;
        }
        sws_ = std::move(*sws);
        sws_.apply_colorspace(colorspace);

        auto target = egl::create_target(out_w_, out_h_, sw_format_);
        if (!target) {
          last_detail_ = "GL target failed";
          reason_ = "gl-target-failed";
          return false;
        }
        target_ = std::move(*target);

        const bool ten_bit = sw_format_ == AV_PIX_FMT_P010 || sw_format_ == AV_PIX_FMT_YUV444P10;
        const width_t width_bytes = static_cast<width_t>(out_w_) * (ten_bit ? 2u : 1u);
        const auto height_rows = planar444_ ? static_cast<width_t>(out_h_) * 3u : static_cast<width_t>(out_h_) * 3u / 2u;
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          last_detail_ = "cuCtxPushCurrent failed";
          reason_ = "cuda-context-failed";
          return false;
        }
        if (cu_->cuMemAllocPitch(&nv12_, &pitch_, width_bytes, height_rows, 16) != CUDA_SUCCESS) {
          nv12_ = 0;
          last_detail_ = "cuMemAllocPitch failed";
          reason_ = "cuda-alloc-failed";
          return false;
        }
        if (cu_->cuStreamCreate(&stream_, 0) != CUDA_SUCCESS) {
          stream_ = nullptr;
          last_detail_ = "cuStreamCreate failed";
          reason_ = "cuda-stream-failed";
          return false;
        }
        const int planes = planar444_ ? 3 : 2;
        CUgraphicsResource *plane_resources[3] = {&y_res_, &uv_res_, &v_res_};
        for (int i = 0; i < planes; ++i) {
          if (cu_->cuGraphicsGLRegisterImage(plane_resources[i], target_->tex[i], GL_TEXTURE_2D, CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY) != CUDA_SUCCESS) {
            *plane_resources[i] = nullptr;
            last_detail_ = i == 0 ? "cuGraphicsGLRegisterImage(Y) failed" :
                            i == 1 ? "cuGraphicsGLRegisterImage(UV) failed" :
                                     "cuGraphicsGLRegisterImage(V) failed";
            reason_ = "cuda-gl-failed";
            return false;
          }
        }
        return true;
      }

      bool copy_planes_to_cuda() {
        ctx_scope_t scope {cu_, ctx_};
        if (!scope) {
          set_last_error("cuCtxPushCurrent failed");
          return false;
        }
        const int planes = planar444_ ? 3 : 2;
        CUgraphicsResource resources[3] = {y_res_, uv_res_, v_res_};
        CUresult result = cu_->cuGraphicsMapResources(planes, resources, stream_);
        if (result != CUDA_SUCCESS) {
          set_last_error("cuGraphicsMapResources failed: " + cuda_error_text(cu_, result));
          return false;
        }
        CUarray arrays[3] = {nullptr, nullptr, nullptr};
        for (int i = 0; i < planes && result == CUDA_SUCCESS; ++i) {
          result = cu_->cuGraphicsSubResourceGetMappedArray(&arrays[i], resources[i], 0, 0);
        }
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(sw_format_);
        if (result == CUDA_SUCCESS && desc != nullptr) {
          for (int i = 0; i < planes && result == CUDA_SUCCESS; ++i) {
            CUDA_MEMCPY2D copy {};
            copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
            copy.srcArray = arrays[i];
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.dstDevice = nv12_ + pitch_ * static_cast<size_t>(out_h_) * static_cast<size_t>(i);
            copy.dstPitch = pitch_;
            if (planar444_) {
              copy.WidthInBytes = static_cast<size_t>(out_w_) * desc->comp[i].step;
              copy.Height = static_cast<size_t>(out_h_);
            } else {
              copy.WidthInBytes = (static_cast<size_t>(out_w_) * desc->comp[i].step) >> (i == 1 ? desc->log2_chroma_w : 0);
              copy.Height = static_cast<size_t>(out_h_) >> (i == 1 ? desc->log2_chroma_h : 0);
            }
            result = cu_->cuMemcpy2DAsync(&copy, stream_);
          }
        }
        const CUresult unmapped = cu_->cuGraphicsUnmapResources(planes, resources, stream_);
        if (result == CUDA_SUCCESS) {
          result = unmapped;
        }
        if (result == CUDA_SUCCESS && !enc_->gpu_ordered()) {
          result = cu_->cuStreamSynchronize(stream_);
        }
        if (result != CUDA_SUCCESS) {
          set_last_error("CUDA plane copy failed: " + cuda_error_text(cu_, result));
          return false;
        }
        return true;
      }

      void cleanup() {
        if (cleanup_done_) {
          return;
        }
        cleanup_done_ = true;
        if (enc_) {
          enc_->shutdown();
          enc_.reset();
          nvenc = nullptr;
        }
        if (cu_ != nullptr && ctx_ != nullptr) {
          if (push_context(cu_, ctx_)) {
            if (stream_ != nullptr && cu_->cuStreamSynchronize != nullptr) {
              cu_->cuStreamSynchronize(stream_);  // 複製可能還在排隊（轉換完沒送編碼就結束），等它做完才能放掉兩端
            }
            if (y_res_ != nullptr && cu_->cuGraphicsUnregisterResource != nullptr) {
              cu_->cuGraphicsUnregisterResource(y_res_);
            }
            if (uv_res_ != nullptr && cu_->cuGraphicsUnregisterResource != nullptr) {
              cu_->cuGraphicsUnregisterResource(uv_res_);
            }
            if (v_res_ != nullptr && cu_->cuGraphicsUnregisterResource != nullptr) {
              cu_->cuGraphicsUnregisterResource(v_res_);
            }
            if (nv12_ != 0 && cu_->cuMemFree != nullptr) {
              cu_->cuMemFree(nv12_);
            }
            if (stream_ != nullptr && cu_->cuStreamDestroy != nullptr) {
              cu_->cuStreamDestroy(stream_);
            }
            pop_context(cu_);
          }
        }
        y_res_ = nullptr;
        uv_res_ = nullptr;
        v_res_ = nullptr;
        nv12_ = 0;
        pitch_ = 0;
        stream_ = nullptr;
        rgb_.reset();
        sws_ = egl::sws_t {};
        target_ = egl::nv12_t {};
        egl_ctx_ = egl::ctx_t {};
        egl_display_ = egl::display_t {};
        gbm_ = gbm::gbm_t {};
        file_ = file_t {};
        if (ctx_ != nullptr && cu_ != nullptr && cu_->cuCtxDestroy != nullptr) {
          cu_->cuCtxDestroy(ctx_);
        }
        ctx_ = nullptr;
#if defined(SUNSHINE_BUILD_CUDA)
        // 退回 FFmpeg 之前把原本編碼裝置的 EGL context 放回目前執行緒（它的 EGL 呼叫不會自己切回去）
        if (legacy_) {
          cuda::make_gl_encode_device_current(legacy_.get());
        }
#endif
      }

      using width_t = size_t;

      std::unique_ptr<platf::avcodec_encode_device_t> legacy_;
      std::optional<SS_HDR_METADATA> hdr_display_;
      std::optional<::nvenc::hdr_metadata::metadata_t> hdr_metadata_;
      bool log_enabled_ = false;
      bool native_logged_ = false;
      bool logged_ = false;
      bool cleanup_done_ = false;
      int out_w_ = 0;
      int out_h_ = 0;
      int in_w_ = 0;
      int in_h_ = 0;
      int offset_x_ = 0;
      int offset_y_ = 0;
      int chosen_device_ = -1;
      bool rfi_ = false;
      bool yuv444_ = false;  // §FLAT-NVENC-444：這場要求 4:4:4（沒有 FFmpeg 退路）
      bool planar444_ = false;  // §FLAT-NVENC-444：實際轉換成三平面
      std::string error_;
      std::string reason_;
      std::string last_detail_;

      CudaFunctions *cu_ = nullptr;
      CUcontext ctx_ = nullptr;
      CUstream stream_ = nullptr;
      CUdeviceptr nv12_ = 0;
      size_t pitch_ = 0;
      AVPixelFormat sw_format_ = AV_PIX_FMT_NV12;
      CUgraphicsResource y_res_ = nullptr;
      CUgraphicsResource uv_res_ = nullptr;
      CUgraphicsResource v_res_ = nullptr;
      std::unique_ptr<flat_nvenc_base_t> enc_;

      file_t file_;
      gbm::gbm_t gbm_;
      egl::display_t egl_display_;
      egl::ctx_t egl_ctx_;
      egl::sws_t sws_;
      egl::nv12_t target_;
      std::uint64_t sequence_ = 0;
      std::optional<egl::rgb_t> rgb_;  // 目前這張擷取影像的 GL 匯入
    };

  }  // namespace

  std::unique_ptr<platf::encode_device_t> maybe_wrap(
    std::unique_ptr<platf::encode_device_t> legacy,
    const video::config_t &config,
    int display_width,
    int display_height,
    int offset_x,
    int offset_y,
    const SS_HDR_METADATA *hdr_metadata
  ) {
    const bool want444 = config.chromaSamplingType == 1;
    const auto fail_444 = [&](const char *reason) -> std::unique_ptr<platf::encode_device_t> {
      // §FLAT-NVENC-444：4:4:4 只走原生，不能交回 FFmpeg（client 已照 4:4:4 建解碼器）
      log_path("failed", reason != nullptr ? reason : "unsupported", config.streamCapture);
      return nullptr;
    };
    if (!legacy || config.captureSource != 0 || config.videoFormat < 0 || config.videoFormat > 2) {
      if (want444) {
        return fail_444(!legacy ? "no-encode-device" : "capture-source");
      }
      return legacy;
    }
    auto *av = dynamic_cast<platf::avcodec_encode_device_t *>(legacy.get());
    if (av == nullptr) {
      if (want444) {
        return fail_444("capture-not-dmabuf");
      }
      return legacy;
    }
    // §FLAT-NVENC：H.264 沒有 HDR（FFmpeg 路徑的探測也不開 DYNAMIC_RANGE）；照舊交回 FFmpeg 拒絕。
    if (config.videoFormat == 0 && av->colorspace.colorspace == video::colorspace_e::bt2020) {
      if (want444) {
        return fail_444("h264-hdr");
      }
      return legacy;
    }
#if defined(SUNSHINE_BUILD_CUDA)
    // NVFBC 給的是 CUDA 陣列、純記憶體擷取走 cuda_ram_t：兩種都不是 dmabuf，這裡讀不到影像，照舊走 FFmpeg
    if (!cuda::is_gl_encode_device(av)) {
      if (want444) {
        return fail_444("capture-not-dmabuf");
      }
      log_path("ffmpeg", "capture-not-dmabuf", config.streamCapture);
      return legacy;
    }
#else
    if (want444) {
      return fail_444("cuda-unavailable");
    }
#endif
    ::nvenc::cuda_flat::request_t request;
    request.video_format = config.videoFormat;
    request.bit_depth = static_cast<int>(av->colorspace.bit_depth);
    request.hdr = av->colorspace.colorspace == video::colorspace_e::bt2020;
    request.yuv444 = want444;
    request.slices = config.slicesPerFrame > 0;
    request.vbv = true;
    request.force_idr = true;
    request.abr = true;
    request.fps_change = true;
    request.user_tune = true;
    request.sei_obu = true;
    request.probe = true;
    request.resolution_change = true;
    request.require_rfi = false;

    const auto decision = ::nvenc::cuda_flat::choose(request, ::nvenc::cuda_flat::implementation_caps());
    if (!decision.native) {
      if (want444) {
        return fail_444(decision.reason.c_str());
      }
      log_path("ffmpeg", decision.reason, config.streamCapture);
      return legacy;
    }
    legacy.release();
    std::unique_ptr<platf::avcodec_encode_device_t> owned(av);
    return std::make_unique<flat_nvenc_device_t>(
      std::move(owned), config, display_width, display_height, offset_x, offset_y, config.streamCapture, hdr_metadata
    );
  }

  bool is_native(const platf::encode_device_t *device) {
    return dynamic_cast<const flat_nvenc_device_t *>(device) != nullptr;
  }

  std::unique_ptr<platf::avcodec_encode_device_t> take_fallback(platf::encode_device_t *device) {
    auto *native = dynamic_cast<flat_nvenc_device_t *>(device);
    if (native == nullptr) {
      return nullptr;
    }
    return native->take_fallback();
  }

  bool native_rfi(const platf::encode_device_t *device) {
    auto *native = dynamic_cast<const flat_nvenc_device_t *>(device);
    return native != nullptr && native->native_rfi();
  }

  // §FLAT-NVENC-444：GPU 能力（NV_ENC_CAPS_SUPPORT_YUV444_ENCODE）給探測宣告用
  bool gpu_supports_yuv444(const platf::encode_device_t *device) {
    auto *native = dynamic_cast<const flat_nvenc_device_t *>(device);
    return native != nullptr && native->gpu_supports_yuv444();
  }

  void log_native_path(platf::encode_device_t *device) {
    if (auto *native = dynamic_cast<flat_nvenc_device_t *>(device)) {
      native->log_native_once();
    }
  }

  void log_ffmpeg_reason(const char *reason, bool enabled) {
    log_path("ffmpeg", reason != nullptr ? reason : "unsupported", enabled);
  }

  // §FLAT-NVENC-444：4:4:4 不退回 FFmpeg 時的原因
  void log_failed_reason(const char *reason, bool enabled) {
    log_path("failed", reason != nullptr ? reason : "unsupported", enabled);
  }

}  // namespace platf::flat_nvenc

#endif
