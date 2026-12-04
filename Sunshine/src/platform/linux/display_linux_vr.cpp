/**
 * @file src/platform/linux/display_linux_vr.cpp
 * @brief VXR1 擷取環 → NvencCuda HEVC → encode_run 的 packet_raw_generic。
 *
 * Socket 只在 capture() 裡聽。探測用 dummy_img，不佔 capture.sock。
 * 環的寬高跟 client 協商的尺寸不一樣時仍匯入，轉 NV12 時縮放到協商尺寸。
 * 寬高為 0、超過單邊 16384、配置比影像小，或編碼尺寸不是正偶數時不匯入，改送測試亮條。
 */
#include "src/platform/linux/display_linux_vr.h"

#include "src/config.h"
#include "src/logging.h"
#include "src/platform/linux/linux_vr_pose.h"
#include "src/platform/linux/nvenc_cuda.h"
#include "src/platform/linux/vr_linux_capture.h"
#include "src/vr/vr_game_mv_job.h"
#if defined(SUNSHINE_BUILD_VULKAN)
  #include "src/platform/linux/vr_fruc_mv_vk.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace std::literals;

namespace platf::linux_vr {
  namespace {
    std::atomic<int> g_open_device {-1};
    std::atomic<bool> g_intra {false};
    // 編碼端發現 ring 的 GPU 跟自己開的 CUDA 裝置不同時設起來，capture 迴圈看到就 reinit。
    // ring 若剛好在「舊 encoder 已拆、新 encoder 還沒開」的空檔到，on_ring 的檢查看不到
    // 已開的裝置（g_open_device=-1），新 encoder 又可能已用預設裝置開好，匯入就會失敗。
    std::atomic<bool> g_gpu_mismatch {false};

    struct WantedGpu {
      std::mutex mu;
      bool have_uuid = false;
      uint8_t uuid[16] {};
    };

    WantedGpu &wanted_gpu() {
      static WantedGpu gpu;
      return gpu;
    }

    struct SharedRing {
      std::mutex mu;
      int fds[3] = {-1, -1, -1};
      uint64_t sizes[3] {};
      uint32_t width = 0;
      uint32_t height = 0;
      uint32_t vk_format = 0;
      int layout = 0;
      bool pending = false;
      bool size_ok = false;
      bool slots_live = false;
      uint64_t generation = 0;
    };

    SharedRing &shared_ring() {
      static SharedRing ring;
      return ring;
    }

    void close_fds(int (&fds)[3]) {
      for (int &fd : fds) {
        if (fd >= 0) {
          ::close(fd);
          fd = -1;
        }
      }
    }

    std::string ptx_beside_executable() {
      char buf[4096];
      const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
      if (n > 0) {
        buf[n] = '\0';
        auto path = std::filesystem::path(buf).parent_path() / "vr_bgra_to_nv12.ptx";
        if (std::filesystem::exists(path)) {
          return path.string();
        }
      }
      return "vr_bgra_to_nv12.ptx";
    }

    int choose_cuda_device() {
      uint8_t uuid[16];
      bool have = false;
      {
        std::lock_guard lock(wanted_gpu().mu);
        have = wanted_gpu().have_uuid;
        if (have) {
          std::memcpy(uuid, wanted_gpu().uuid, 16);
        }
      }
      if (have) {
        std::string error;
        const int found = NvencCuda::find_device_by_uuid(uuid, nullptr, 0, &error);
        if (found >= 0) {
          return found;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] capture UUID has no CUDA device (" << error << "); falling back";
      }
      const int count = NvencCuda::device_count();
      if (count >= 2) {
        return 1;
      }
      return 0;
    }

    class linux_vr_img_t: public img_t {
    public:
      std::shared_ptr<CaptureServer> server;
      uint32_t epoch = 0;
      uint32_t slot = 0;
      bool hold = false;

      void release_slot() {
        if (!hold) {
          return;
        }
        hold = false;
        if (server) {
          server->release(epoch, slot);
        }
      }

      ~linux_vr_img_t() override {
        release_slot();
      }
    };

    class linux_vr_encode_device_t: public encode_device_t {
    public:
      NvencCuda enc;
      bool pattern = true;
      double last_convert_ms = 0;
      uint64_t imported_generation = 0;
      bool imported = false;
      int device_index = -1;

      ~linux_vr_encode_device_t() override {
#if defined(SUNSHINE_BUILD_VULKAN)
        mv_.shutdown();
#endif
        enc.close();
        if (g_open_device.load() == device_index) {
          g_open_device.store(-1);
        }
      }

#if defined(SUNSHINE_BUILD_VULKAN)
      vr_mv_vk::estimator_t mv_;
      bool mv_prepared_ = false;

      void sync_mv_cfg() {
        vr_mv_vk::cfg_t cfg;
        cfg.mode = vr_mv_mode;
        cfg.fps = vr_mv_fps;
        cfg.tile_w = vr_mv_tile_w;
        cfg.tile_h = vr_mv_tile_h;
        cfg.fovea_pct = vr_mv_fovea_pct;
        cfg.fovea_inset_u0 = vr_mv_fovea_inset_u0;
        cfg.tan_w = vr_mv_tan_w;
        cfg.tan_h = vr_mv_tan_h;
        cfg.cx_l = vr_mv_cx_l;
        cfg.cx_r = vr_mv_cx_r;
        cfg.cy_l = vr_mv_cy_l;
        cfg.cy_r = vr_mv_cy_r;
        cfg.test_delay_ms = vr_mv_test_delay_ms;
        cfg.test_delay_secs = vr_mv_test_delay_secs;
        mv_.configure(cfg);
      }
#endif

      bool try_import() {
        SharedRing &ring = shared_ring();
        std::lock_guard lock(ring.mu);
        if (!ring.pending) {
          ring.slots_live = imported && ring.generation == imported_generation;
          return ring.slots_live;
        }
        if (!ring.size_ok) {
          close_fds(ring.fds);
          ring.pending = false;
          ring.slots_live = false;
          return false;
        }
        const bool bgr = ring.vk_format == kVkFormatB8G8R8A8Unorm;
        if (ring.vk_format != 0 && ring.vk_format != kVkFormatB8G8R8A8Unorm && ring.vk_format != kVkFormatR8G8B8A8Unorm) {
          BOOST_LOG(warning) << "[VIPLE-VR-LINUX] vk_format=" << ring.vk_format << " treated as RGBA";
        }
        {
          int want = -1;
          {
            std::lock_guard wl(wanted_gpu().mu);
            if (wanted_gpu().have_uuid) {
              std::string error;
              want = NvencCuda::find_device_by_uuid(wanted_gpu().uuid, nullptr, 0, &error);
            }
          }
          if (want >= 0 && device_index >= 0 && want != device_index) {
            // 不匯入、保留 pending，讓 capture 迴圈 reinit 後由新的 encoder 在對的 GPU 上匯入。
            if (!g_gpu_mismatch.exchange(true)) {
              BOOST_LOG(info) << "[VIPLE-VR-LINUX] ring GPU " << want << " != encoder GPU " << device_index
                              << "; reinit before import";
            }
            return false;
          }
        }
        enc.set_source_bgr(bgr);
#if defined(SUNSHINE_BUILD_VULKAN)
        if (vr_mv_mode > 0) {
          int dups[3] = {-1, -1, -1};
          for (int i = 0; i < 3; ++i) {
            if (ring.fds[i] >= 0) {
              dups[i] = ::fcntl(ring.fds[i], F_DUPFD_CLOEXEC, 0);
            }
          }
          uint8_t uuid[16] {};
          {
            std::lock_guard wl(wanted_gpu().mu);
            if (wanted_gpu().have_uuid) {
              std::memcpy(uuid, wanted_gpu().uuid, 16);
            }
          }
          sync_mv_cfg();
          if (!mv_.import_ring(dups, ring.sizes, ring.width, ring.height, ring.vk_format, ring.layout, uuid)) {
            BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] capture import failed; this session will not attach vectors";
          }
        }
#endif
        const bool ok = enc.import_ring(ring.fds, ring.sizes, ring.width, ring.height);
        ring.pending = false;
        imported = ok;
        imported_generation = ring.generation;
        ring.slots_live = ok;
        if (!ok) {
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] import_ring failed: " << enc.last_error();
        }
        return ok;
      }

      int convert(img_t &img) override {
        auto *vr = dynamic_cast<linux_vr_img_t *>(&img);
        const bool live = try_import();
#if defined(SUNSHINE_BUILD_VULKAN)
        mv_prepared_ = false;
        if (vr != nullptr && vr->hold && live && imported && vr_mv_mode > 0) {
          sync_mv_cfg();
          mv_.set_video_kbps(vr_mv_video_kbps);
          const video::vr_frame_meta_t meta = img.vr ? *img.vr : video::vr_frame_meta_t {};
          mv_prepared_ = mv_.prepare_source(vr->slot, meta, std::max(1, vr_mv_enc_div), meta.game_mv != nullptr, static_cast<int>(enc.params().width), static_cast<int>(enc.params().height));
        }
#endif
        if (vr != nullptr && vr->hold && live && imported) {
          const ConvertResult converted = enc.convert_slot(static_cast<int>(vr->slot));
          vr->release_slot();
#if defined(SUNSHINE_BUILD_VULKAN)
          if (mv_prepared_) {
            mv_.dispatch_rest();
          }
#endif
          if (converted.ok) {
            pattern = false;
            last_convert_ms = converted.convert_ms;
            return 0;
          }
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] convert_slot failed: " << converted.error;
        } else if (vr != nullptr && vr->hold) {
          vr->release_slot();
        }
        pattern = true;
        return 0;
      }
    };

    class linux_vr_session_t: public video::encode_session_t {
    public:
      explicit linux_vr_session_t(std::unique_ptr<linux_vr_encode_device_t> device):
          device_(std::move(device)) {
      }

      int convert(img_t &img) override {
        if (!device_) {
          return -1;
        }
        return device_->convert(img);
      }

      void set_vr_mv_enc_div(int enc_div) override {
        if (device_) {
          device_->vr_mv_enc_div = std::max(1, enc_div);
        }
      }

      void set_vr_mv_video_kbps(int kbps) override {
        if (device_) {
          device_->vr_mv_video_kbps = kbps;
        }
      }

      void request_idr_frame() override {
        force_idr_ = true;
      }

      void request_normal_frame() override {
        force_idr_ = false;
      }

      void invalidate_ref_frames(int64_t, int64_t) override {
        force_idr_ = true;
      }

      bool request_intra_refresh(int frame_cnt) override {
        if (!device_ || frame_cnt <= 0 || !device_->enc.params().enable_intra_refresh) {
          return false;
        }
        intra_frames_ = static_cast<uint32_t>(frame_cnt);
        return true;
      }

      // §REVIEW-1204 U002#2：apply_encoder_bitrate 在 encode_run 的編碼執行緒呼叫（跟 encode_one 同一條），不需要鎖
      bool reconfigure_bitrate(int kbps) {
        if (!device_ || !device_->enc.is_open() || kbps <= 0) {
          return false;
        }
        return device_->enc.reconfigure_bitrate(static_cast<uint32_t>(kbps));
      }

      int encode_one(
        int64_t frame_nr,
        safe::mail_raw_t::queue_t<video::packet_t> &packets,
        void *channel_data,
        std::optional<std::chrono::steady_clock::time_point> frame_timestamp,
        const video::vr_frame_meta_t *vr_meta
      ) {
        if (!device_ || !device_->enc.is_open()) {
          return -1;
        }
        const auto enc_start = std::chrono::steady_clock::now();
        const bool want_idr = force_idr_;
        const uint32_t want_intra = intra_frames_;
        if (device_->pattern) {
          if (!device_->enc.fill_nv12(static_cast<uint64_t>(frame_nr))) {
            BOOST_LOG(error) << "[VIPLE-VR-LINUX] fill_nv12 failed: " << device_->enc.last_error();
            return -1;
          }
        }
        EncodedFrame encoded = device_->enc.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra);
        const auto enc_end = std::chrono::steady_clock::now();
        if (!encoded.ok || encoded.bitstream.empty()) {
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] encode failed: " << encoded.error;
          return -1;
        }
        force_idr_ = false;
        intra_frames_ = 0;
        const bool idr = want_idr || encoded.picture_type == kPicTypeIdr;
        if (idr) {
          BOOST_LOG(info) << "[VIPLE-QLOG] f=" << frame_nr << " sz=" << encoded.bitstream.size() << " IDR";
        }
        if (frames_ == 0 || (frames_ % 300) == 0) {
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] encoded f=" << frame_nr
                          << " bytes=" << encoded.bitstream.size()
                          << " picture=" << encoded.picture_type
                          << " idr=" << (idr ? 1 : 0)
                          << " pattern=" << (device_->pattern ? 1 : 0)
                          << " scale=" << (device_->enc.scaling() ? 1 : 0)
                          << " convert_ms=" << device_->last_convert_ms
                          << " ms=" << encoded.process_ms;
        }
        ++frames_;
        auto packet = std::make_unique<video::packet_raw_generic>(std::move(encoded.bitstream), frame_nr, idr);
        packet->channel_data = channel_data;
        packet->frame_timestamp = frame_timestamp;
        packet->encode_start = enc_start;
        packet->encode_end = enc_end;
        if (vr_meta) {
          packet->vr_meta = *vr_meta;
        }
#if defined(SUNSHINE_BUILD_VULKAN)
        // 重複幀不重算、不重送。已有遊戲內 MV 時只有 force_image 才改掛影像向量。
        // 不拿 packet.valid 當閘：向量是 convert 時用同一份 meta 算出來的，valid 只表示姿態回聲。
        {
          const bool repeated = (packet->vr_meta.flags & VIPLE_VR_FF_REPEATED) != 0;
          const bool have_game = packet->vr_meta.game_mv != nullptr;
          const bool force_image = config::vr.fruc_srv == config::vr_t::fruc_srv_e::force_image;
          if (vr_meta && !repeated && (!have_game || force_image)) {
            std::vector<uint8_t> comp;
            uint16_t gw = 0, gh = 0;
            bool host_off = false;
            if (device_->mv_.take(comp, gw, gh, host_off) && !comp.empty()) {
              auto job = std::make_shared<video::vr_game_mv_job_t>();
              job->compressed = std::move(comp);
              job->state.store(video::vr_game_mv_job_t::ready, std::memory_order_release);
              packet->vr_meta.game_mv = std::move(job);
              packet->vr_meta.game_mv_meta.grid_w = gw;
              packet->vr_meta.game_mv_meta.grid_h = gh;
              packet->vr_meta.game_mv_meta.k_step = 1;
              packet->vr_meta.game_mv_meta.gain_q10 = 1024;
              packet->vr_meta.game_mv_meta.repeat_marker = false;
            }
          }
        }
#endif
        packets->raise(std::move(packet));
        return 0;
      }

    private:
      std::unique_ptr<linux_vr_encode_device_t> device_;
      bool force_idr_ = false;
      uint32_t intra_frames_ = 0;
      uint64_t frames_ = 0;
    };

    class display_linux_vr_t: public display_t {
    public:
      explicit display_linux_vr_t(const video::config_t &config) {
        width = config.width;
        height = config.height;
        logical_width = config.width;
        logical_height = config.height;
        env_width = config.width;
        env_height = config.height;
        env_logical_width = config.width;
        env_logical_height = config.height;
        fps_ = std::max(config.framerate, 1);
      }

      ~display_linux_vr_t() override {
        if (server_) {
          server_->stop();
        }
      }

      capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *) override {
        if (!server_) {
          server_ = std::make_shared<CaptureServer>();
          CaptureServer::Options options;
          // vr_linux_capture_socket：測試用的 server 聽自己的路徑，不和常駐的 server 搶預設路徑（空＝預設）
          options.socket_path = config::vr.linux_capture_socket;
          if (!server_->start(options)) {
            BOOST_LOG(error) << "[VIPLE-VR-LINUX] capture socket failed: " << server_->last_error();
            return capture_e::error;
          }
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] capture listening " << server_->socket_path()
                          << " encode=" << width << "x" << height;
        }

        while (true) {
          if (g_gpu_mismatch.exchange(false)) {
            return capture_e::reinit;
          }
          CaptureServer::Event event;
          if (!server_->wait_event(event, 50ms)) {
            if (!push_pattern_if_idle(push, pull)) {
              return capture_e::ok;
            }
            continue;
          }
          if (event.kind == CaptureServer::Kind::Disconnected) {
            BOOST_LOG(info) << "[VIPLE-VR-LINUX] capture disconnected";
            std::lock_guard lock(shared_ring().mu);
            close_fds(shared_ring().fds);
            shared_ring().pending = false;
            shared_ring().slots_live = false;
            ++shared_ring().generation;
            continue;
          }
          if (event.kind == CaptureServer::Kind::Ring) {
            const capture_e status = on_ring(event);
            if (status == capture_e::reinit) {
              return status;
            }
            continue;
          }
          if (event.kind == CaptureServer::Kind::Frame) {
            if (!on_frame(event.frame, push, pull)) {
              return capture_e::ok;
            }
          }
        }
      }

      std::shared_ptr<img_t> alloc_img() override {
        auto img = std::make_shared<linux_vr_img_t>();
        img->width = width;
        img->height = height;
        img->pixel_pitch = 4;
        img->row_pitch = width * 4;
        img->server = server_;
        return img;
      }

      int dummy_img(img_t *img) override {
        if (img == nullptr) {
          return -1;
        }
        img->width = width;
        img->height = height;
        return 0;
      }

      bool is_codec_supported(std::string_view name, const video::config_t &config) override {
        if (config.dynamicRange != 0 || config.chromaSamplingType != 0) {
          return false;
        }
        if (name.find("av1") != std::string_view::npos) {
          return false;
        }
        return name.find("h264") != std::string_view::npos || name.find("hevc") != std::string_view::npos || name.find("h265") != std::string_view::npos;
      }

      bool is_event_driven() override {
        return true;
      }

      std::unique_ptr<linux_vr_encode_device_t> open_device(const video::config_t &config) {
        auto device = std::make_unique<linux_vr_encode_device_t>();
        EncoderRequest request;
        request.cuda_device = choose_cuda_device();
        request.width = static_cast<uint32_t>(width);
        request.height = static_cast<uint32_t>(height);
        request.fps = static_cast<uint32_t>(std::max(config.framerate, 1));
        request.bitrate_kbps = static_cast<uint32_t>(std::max(config.bitrate, 1));
        request.vr_intra_refresh = config.vrProfile != 0 && config.enableIntraRefresh != 0;
        request.intra_refresh_cnt = static_cast<uint32_t>(std::max(config.vrIntraRefreshFrames, 0));
        request.intra_refresh_period = static_cast<uint32_t>(std::max(config.vrIntraRefreshPeriodFrames, 0));
        request.pixel = PixelInput::Nv12;
        request.source_bgr = false;
        const std::string ptx = ptx_beside_executable();
        if (!device->enc.open(request, ptx)) {
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] nvenc open failed: " << device->enc.last_error();
          return nullptr;
        }
        device->device_index = device->enc.cuda_device();
        g_open_device.store(device->device_index);
        g_intra.store(device->enc.params().enable_intra_refresh);
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] encoder ready device=" << device->device_index
                        << " " << width << "x" << height
                        << " intra=" << (device->enc.params().enable_intra_refresh ? 1 : 0);
        return device;
      }

    private:
      capture_e on_ring(CaptureServer::Event &event) {
        const ParsedInit &ring = event.ring;
        const bool dims_ok = ring.ok && ring.msg.width > 0 && ring.msg.height > 0 && ring.msg.width <= NvencCuda::kMaxCaptureEdge && ring.msg.height <= NvencCuda::kMaxCaptureEdge;
        const bool encode_even = width > 0 && height > 0 && (width % 2) == 0 && (height % 2) == 0;
        bool bytes_ok = dims_ok;
        if (dims_ok) {
          for (int i = 0; i < kSlots; ++i) {
            const uint64_t need = static_cast<uint64_t>(ring.msg.width) * ring.msg.height * 4u;
            if (ring.msg.alloc_size[i] < need) {
              bytes_ok = false;
            }
          }
        }
        const bool size_ok = dims_ok && encode_even && bytes_ok;
        const bool exact = size_ok && ring.msg.width == static_cast<uint32_t>(width) && ring.msg.height == static_cast<uint32_t>(height);
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] ring " << ring.msg.width << "x" << ring.msg.height
                        << " vk=" << ring.msg.vk_format
                        << " encode=" << width << "x" << height
                        << " match=" << (exact ? 1 : 0)
                        << " scale=" << (size_ok && !exact ? 1 : 0);

        int uuid_device = -1;
        if (ring.ok) {
          std::string error;
          uuid_device = NvencCuda::find_device_by_uuid(ring.msg.device_uuid, nullptr, 0, &error);
          std::lock_guard lock(wanted_gpu().mu);
          wanted_gpu().have_uuid = true;
          std::memcpy(wanted_gpu().uuid, ring.msg.device_uuid, 16);
        }

        const int opened = g_open_device.load();
        if (size_ok && opened >= 0 && uuid_device >= 0 && uuid_device != opened) {
          close_fds(event.fds);
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] capture GPU " << uuid_device << " != encoder GPU " << opened << "; reinit";
          return capture_e::reinit;
        }

        {
          std::lock_guard lock(shared_ring().mu);
          close_fds(shared_ring().fds);
          if (size_ok) {
            for (int i = 0; i < kSlots; ++i) {
              shared_ring().fds[i] = event.fds[i];
              event.fds[i] = -1;
              shared_ring().sizes[i] = ring.msg.alloc_size[i];
            }
            shared_ring().width = ring.msg.width;
            shared_ring().height = ring.msg.height;
            shared_ring().vk_format = ring.msg.vk_format;
            shared_ring().layout = static_cast<int>(ring.layout);
            shared_ring().pending = true;
            shared_ring().size_ok = true;
          } else {
            close_fds(event.fds);
            shared_ring().pending = false;
            shared_ring().size_ok = false;
            shared_ring().slots_live = false;
            if (!logged_size_) {
              logged_size_ = true;
              BOOST_LOG(warning) << "[VIPLE-VR-LINUX] ring rejected; sending a moving test bar";
            }
          }
          ++shared_ring().generation;
        }
        return capture_e::ok;
      }

      bool on_frame(const FrameMsg &frame, const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull) {
        bool size_ok = false;
        {
          std::lock_guard lock(shared_ring().mu);
          size_ok = shared_ring().size_ok;
        }
        if (!size_ok) {
          server_->release(frame.epoch, frame.slot);
        }

        std::shared_ptr<img_t> img;
        if (!pull(img) || !img) {
          if (size_ok) {
            server_->release(frame.epoch, frame.slot);
          }
          return false;
        }
        auto *vr = dynamic_cast<linux_vr_img_t *>(img.get());
        if (vr == nullptr) {
          if (size_ok) {
            server_->release(frame.epoch, frame.slot);
          }
          return push(std::move(img), false);
        }
        vr->release_slot();
        vr->server = server_;
        if (size_ok) {
          vr->epoch = frame.epoch;
          vr->slot = frame.slot;
          vr->hold = true;
        }
        video::vr_frame_meta_t meta;
        meta.valid = false;
        meta.frame_id = frame.tick;
        meta.present_qpc = frame.display_time_ns != 0 ? frame.display_time_ns : platf::vr_clock_ticks();
        float pos[3] {};
        float rot[4] {0.0f, 0.0f, 0.0f, 1.0f};
        uint32_t sample_id = 0;
        // 只認 in-tree OpenXR runtime 依 tick 蓋章的姿態（遊戲這一幀真的用的那顆）。對不到就維持 valid=false，
        // 不拿最新的追蹤樣本頂替：那不是這一幀的算圖姿態，會讓 client 的重投影與向量扣旋轉都算錯。
        // 帕魯走 present layer，沒有戳記，行為跟之前一樣。
        if (read_stamped_pose(frame.tick, pos, rot, sample_id)) {
          meta.valid = true;
          meta.echoSampleId = sample_id;
          std::memcpy(meta.pos, pos, sizeof(pos));
          std::memcpy(meta.rot, rot, sizeof(rot));
          meta.flags = VIPLE_VR_FF_POSE_VALID | VIPLE_VR_FF_ECHO_MATCHED;
        }
        img->vr = meta;
        img->frame_timestamp = std::chrono::steady_clock::now();
        img->width = width;
        img->height = height;
        return push(std::move(img), true);
      }

      // 還沒有相符的擷取環時，照協商幀率送測試亮條。有環之後不再插幀。
      bool push_pattern_if_idle(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull) {
        if (!push(nullptr, false)) {
          return false;
        }
        bool live = false;
        {
          std::lock_guard lock(shared_ring().mu);
          live = shared_ring().slots_live;
        }
        if (live) {
          return true;
        }
        const auto now = std::chrono::steady_clock::now();
        const auto interval = std::chrono::microseconds(1000000 / fps_);
        if (last_pattern_.time_since_epoch().count() != 0 && now - last_pattern_ < interval) {
          return true;
        }
        std::shared_ptr<img_t> img;
        if (!pull(img) || !img) {
          return false;
        }
        if (auto *vr = dynamic_cast<linux_vr_img_t *>(img.get())) {
          vr->release_slot();
          vr->server = server_;
          vr->hold = false;
        }
        video::vr_frame_meta_t meta;
        meta.valid = false;
        meta.frame_id = ++pattern_tick_;
        meta.present_qpc = platf::vr_clock_ticks();
        img->vr = meta;
        img->frame_timestamp = now;
        img->width = width;
        img->height = height;
        last_pattern_ = now;
        return push(std::move(img), true);
      }

      std::shared_ptr<CaptureServer> server_;
      bool logged_size_ = false;
      int fps_ = 60;
      uint64_t pattern_tick_ = 0;
      std::chrono::steady_clock::time_point last_pattern_ {};
    };
  }  // namespace

  std::shared_ptr<display_t> make_display(mem_type_e, const std::string &, const video::config_t &config) {
    if (config.width <= 0 || config.height <= 0) {
      BOOST_LOG(error) << "[VIPLE-VR-LINUX] display size is empty";
      return nullptr;
    }
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] display " << config.width << "x" << config.height
                    << " fps=" << config.framerate << " kbps=" << config.bitrate;
    return std::make_shared<display_linux_vr_t>(config);
  }

  bool is_linux_vr_display(const display_t &disp) {
    return dynamic_cast<const display_linux_vr_t *>(&disp) != nullptr;
  }

  std::unique_ptr<encode_device_t> try_make_encode_device(display_t &disp, const video::config_t &config) {
    auto *vr = dynamic_cast<display_linux_vr_t *>(&disp);
    if (vr == nullptr) {
      return nullptr;
    }
    return vr->open_device(config);
  }

  std::unique_ptr<video::encode_session_t> adopt_session(std::unique_ptr<encode_device_t> &device) {
    auto *vr = dynamic_cast<linux_vr_encode_device_t *>(device.get());
    if (vr == nullptr) {
      return nullptr;
    }
    device.release();
    return std::make_unique<linux_vr_session_t>(std::unique_ptr<linux_vr_encode_device_t>(vr));
  }

  int encode_if_ours(
    int64_t frame_nr,
    video::encode_session_t &session,
    safe::mail_raw_t::queue_t<video::packet_t> &packets,
    void *channel_data,
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp,
    const video::vr_frame_meta_t *vr_meta
  ) {
    auto *ours = dynamic_cast<linux_vr_session_t *>(&session);
    if (ours == nullptr) {
      return 1;
    }
    return ours->encode_one(frame_nr, packets, channel_data, frame_timestamp, vr_meta);
  }

  int reconfigure_bitrate_if_ours(video::encode_session_t &session, int bitrate_kbps) {
    auto *ours = dynamic_cast<linux_vr_session_t *>(&session);
    if (ours == nullptr) {
      return 1;
    }
    return ours->reconfigure_bitrate(bitrate_kbps) ? 0 : -1;
  }

  bool encoder_supports_intra_refresh() {
    return g_intra.load();
  }
}  // namespace platf::linux_vr
