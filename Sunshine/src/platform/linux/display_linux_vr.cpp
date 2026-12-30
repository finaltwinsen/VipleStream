/**
 * @file src/platform/linux/display_linux_vr.cpp
 * @brief VXR1 擷取環 → NvencCuda HEVC → encode_run 的 packet_raw_generic。
 *
 * Socket 只在 capture() 裡聽。探測用 dummy_img，不佔 capture.sock。
 * 環的寬高跟 client 協商的尺寸不一樣時仍匯入，轉 NV12 時縮放到協商尺寸。
 * 寬高為 0、超過單邊 16384、配置比影像小，或編碼尺寸不是正偶數時不匯入，改送等待畫面（純黑）。
 *
 * §VR-DUAL-EYE（video::config_t::vrDualEye）：左右眼各一個 NvencCuda、各一段 HEVC，接在同一幀裡送
 * （格式見 VipleVr.h 的 VIPLE_VR_DUAL_*）。擷取端可以同時有兩條連線（左眼、右眼各在自己的顯示卡上），
 * 依 tick 配對。細節寫在下面「§VR-DUAL-EYE」那一段。沒有協商 dual 時走原本的單一編碼器，行為不變。
 *
 * 注視點分塊（vrTileW＞0，版面與規則見 src/vr/vr_dual_tiles.h）：§VR-DUAL-TILES 每張卡編自己那一眼的兩塊；
 * §VR-SINGLE-TILES 單一編碼器把兩眼的四塊排進同一張。
 */
#include "src/platform/linux/display_linux_vr.h"

#include "src/abr_signals.h"
#include "src/config.h"
#include "src/host_stall.h"
#include "src/logging.h"
#include "src/nvenc/nvenc_cuda_tune.h"  // §VR-CUDA-TUNE
#include "src/nvenc/nvenc_dual_frame.h"
#include "src/platform/linux/linux_vr_pose.h"
#include "src/platform/linux/nvenc_cuda.h"
#include "src/platform/linux/vr_dual_mode.h"
#include "src/platform/linux/vr_linux_capture.h"
#if !defined(_WIN32)
  #include "src/platform/linux/probe_identity.h"
  #include "src/platform/linux/vr_linux_guard.h"
#endif
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/platform/linux/vr_linux_pair.h"
#include "src/platform/linux/vr_os_handle.h"
#if defined(_WIN32)
  // §VR-WIN-RUNTIME（異色瞳 Windows M1）：這份檔在 Windows 也編（runtime 經 named pipe 交 OPAQUE_WIN32 擷取環）。
  // 平台不同的只有：擷取環的 handle 型別（vr_os_handle.h）、PTX 與測試開關檔的位置、runtime 的 ns 時鐘換成 QPC tick、
  // 還沒收到擷取環時暖機用哪張卡
  #include "src/platform/windows/gpu_priority.h"
  #include "src/platform/windows/vr_win_runtime.h"
  #include "src/vr/vr_clock.h"
#endif
#include "src/vr/vr_bridge.h"  // §VR-RUNTIME-HEALTH：set_capture_health
#include "src/vr/vr_compat_host.h"
#include "src/vr/vr_dualgpu_latency.h"  // §VR-DUAL-AUTO：姿態發布 → 編碼完成
#include "src/vr/vr_dualgpu_decision.h"  // §VR-DUAL-AV1：dual_av1_failures
#include "src/vr/vr_dual_cadence.h"  // §VR-ARRIVAL-JITTER
#include "src/vr/vr_encode_offload.h"  // §VR-ENC-OFFLOAD
#include "src/vr/vr_dual_tiles.h"
#include "src/vr/vr_platform.h"  // §VR-ARRIVAL-JITTER：foreground_kind
#include "src/vr/vr_game_mv_job.h"
#include "src/vr/vr_gpu_prio_auto.h"
#if defined(_WIN32) || defined(SUNSHINE_BUILD_VULKAN)
  // §VR-DUAL-MV：向量的打包（vr_mv_codec）在 Linux 只跟著 Vulkan 建置編進來；協商那邊（nvhttp.cpp）用同一個條件
  #define VIPLE_VR_DUAL_MV 1
  #include "src/vr/vr_mv_codec.h"
  #include "src/vr/vr_mv_dual.h"
#endif
#include "src/vr/vr_host_phase.h"  // §VR-LATCH-ONTIME：影像從不從格線上開始
#include "src/vr/vr_hud.h"  // §VR-HUD：遊戲實際交出來的每眼大小（狀態面板的渲染解析度）
#include "src/vr/vr_rate_guard.h"  // §VR-RATE-AUTO：發布擷取狀態給降速防護
#include "src/vr/vr_render_scale.h"  // §VR-RSCALE-RT：算圖比例的取樣
#include "src/vr/vr_runtime_health.h"  // §VR-RUNTIME-HEALTH：擷取健康
#include "tools/linux_vr/common/viple_vr_retry_policy.h"
#if defined(SUNSHINE_BUILD_VULKAN) && !defined(_WIN32)
  #include <vulkan/vulkan.h>
#endif

#include <optional>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
  #include <fcntl.h>
  #include <unistd.h>
#endif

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
      os_handle_t fds[3] = {kNoOsHandle, kNoOsHandle, kNoOsHandle};
      uint64_t sizes[3] {};
      uint32_t width = 0;
      uint32_t height = 0;
      uint32_t vk_format = 0;
      EyeSplit split;  ///< §VR-SINGLE-TILES：左右眼各在這張影像的哪一段
      bool pending = false;
      bool size_ok = false;
      bool slots_live = false;
      uint64_t generation = 0;
    };

    SharedRing &shared_ring() {
      static SharedRing ring;
      return ring;
    }

    void close_fds(os_handle_t (&fds)[3]) {
      for (os_handle_t &fd : fds) {
        close_os_handle(fd);
      }
    }

    std::string ptx_beside_executable() {
#if defined(_WIN32)
      // §VR-WIN-RUNTIME：<install>\vr_bgra_to_nv12.ptx（建置輸出）或 <install>\vr\（vr/vr_win_runtime_policy.h）
      const std::filesystem::path p = platf::win_vr::find_vr_ptx();
      return p.empty() ? std::string("vr_bgra_to_nv12.ptx") : platf::win_vr::path_u8(p);
#else
      // §VR-PKG：執行檔旁邊（開發建置）或安裝的 lib/viplestream/vr（.deb、可攜版）
      const std::filesystem::path p = find_vr_ptx(server_exe_dir());
      return p.empty() ? std::string("vr_bgra_to_nv12.ptx") : p.string();
#endif
    }

    /// runtime 的時間（FrameMsg 的 *_ns、stamp）→ server 的 vr_clock tick。Linux 兩者都是 CLOCK_MONOTONIC ns（原樣）；
    /// Windows 的 runtime 用 QPC 換成的 ns、server 的 tick 是 QPC 本身（§VR-WIN-RUNTIME）
    int64_t runtime_ns_to_vr_ticks(int64_t ns) {
#if defined(_WIN32)
      return ::vr::clk::ns_to_ticks(ns, platf::vr_clock_frequency());
#else
      return ns;
#endif
    }

#if defined(_WIN32)
    /// 反過來：server 的 vr_clock tick → runtime 的 ns（給「擷取端佔到 slot → 編好」這類跟 FrameMsg 時間相減的量）。
    /// Linux 那邊直接用 steady_clock（同一個 CLOCK_MONOTONIC）
    int64_t vr_ticks_to_runtime_ns(int64_t ticks) {
      return ::vr::clk::ticks_to_ns(ticks, platf::vr_clock_frequency());
    }
#endif

#if !defined(_WIN32)
    /// 暖機時依 runtime 預設交給遊戲的 Vulkan 實體裝置（列舉順序第 gpu_index 張）比對 CUDA UUID；行程內快取。
    int warmup_cuda_device_from_vulkan(std::string *why) {
      struct Cache {
        std::once_flag once;
        int cuda_dev = -1;
        std::string note;
      };
      static Cache cache;
      std::call_once(cache.once, [] {
  #if !defined(SUNSHINE_BUILD_VULKAN)
        cache.note = "Vulkan support disabled at build time";
  #else
        VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "sunshine-vr-warmup";
        app.apiVersion = VK_API_VERSION_1_1;
        const char *iext[] = {
          VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
          VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
        };
        VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = 2;
        ici.ppEnabledExtensionNames = iext;
        VkInstance inst = VK_NULL_HANDLE;
        VkResult r = vkCreateInstance(&ici, nullptr, &inst);
        if (r != VK_SUCCESS) {
          ici.enabledExtensionCount = 0;
          ici.ppEnabledExtensionNames = nullptr;
          r = vkCreateInstance(&ici, nullptr, &inst);
        }
        if (r != VK_SUCCESS || inst == VK_NULL_HANDLE) {
          cache.note = "vkCreateInstance failed (" + std::to_string(static_cast<int>(r)) + ")";
          return;
        }
        uint32_t count = 0;
        r = vkEnumeratePhysicalDevices(inst, &count, nullptr);
        if (r != VK_SUCCESS || count == 0) {
          vkDestroyInstance(inst, nullptr);
          cache.note = "vkEnumeratePhysicalDevices found no devices";
          return;
        }
        std::vector<VkPhysicalDevice> devs(count);
        r = vkEnumeratePhysicalDevices(inst, &count, devs.data());
        if (r != VK_SUCCESS || count == 0) {
          vkDestroyInstance(inst, nullptr);
          cache.note = "vkEnumeratePhysicalDevices failed (" + std::to_string(static_cast<int>(r)) + ")";
          return;
        }
        // runtime 預設交給遊戲的是 Vulkan 列舉第 gpu_index 張（server 未使用 runtime.conf，預設為 0）
        constexpr uint32_t gpu_index = 0;
        const uint32_t idx = gpu_index < count ? gpu_index : 0;
        VkPhysicalDeviceIDProperties id {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &id;
        vkGetPhysicalDeviceProperties2(devs[idx], &p2);
        const std::string vk_name = p2.properties.deviceName;
        vkDestroyInstance(inst, nullptr);
        bool all_zero = true;
        for (uint8_t b : id.deviceUUID) {
          if (b != 0) {
            all_zero = false;
            break;
          }
        }
        if (all_zero) {
          cache.note = "Vulkan device[" + std::to_string(idx) + "] '" + vk_name + "' has zero UUID";
          return;
        }
        std::string cuda_err;
        const int found = NvencCuda::find_device_by_uuid(id.deviceUUID, nullptr, 0, &cuda_err);
        if (found < 0) {
          cache.note = "Vulkan device[" + std::to_string(idx) + "] '" + vk_name + "' has no CUDA match (" + cuda_err + ")";
          return;
        }
        cache.cuda_dev = found;
        cache.note = "Vulkan device[" + std::to_string(idx) + "] '" + vk_name + "' -> CUDA " + std::to_string(found);
  #endif
      });
      if (why) {
        *why = cache.note;
      }
      return cache.cuda_dev;
    }
#endif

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
#if defined(_WIN32)
      // §VR-WIN-RUNTIME：還沒收到擷取環（不知道遊戲在哪張卡）時的暖機猜測：runtime 預設把第一張硬體 DXGI adapter 的 LUID
      // 交給遊戲（viple_openxr.cpp 的 xrGetD3D11GraphicsRequirementsKHR），就先開在那張卡上。不假設 CUDA 0 號：兩張 NVIDIA 時
      // CUDA 的順序（快的在前）跟 DXGI 不一定一樣。擷取環到了以 InitMsg 的 UUID 為準，對不上就 reinit（on_ring／try_import）
      {
        std::string why;
        const int guess = platf::win_vr::cuda_device_for_first_adapter(&why);
        if (guess >= 0) {
          return guess;
        }
        BOOST_LOG(info) << "[VIPLE-VR-WINRT] warm-up GPU guess unavailable (" << why << "); using CUDA device 0 until the capture ring names its GPU";
      }
      return 0;
#else
      std::string why;
      const int guess = warmup_cuda_device_from_vulkan(&why);
      if (guess >= 0) {
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] warm-up GPU guess: CUDA device " << guess << " (" << why << ")";
        return guess;
      }
      const int count = NvencCuda::device_count();
      const int fallback = count >= 2 ? 1 : 0;
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] warm-up GPU guess: fallback to CUDA device " << fallback
                      << " of " << count << " (" << why << ")";
      return fallback;
#endif
    }

    /// §VR-FOVEA-TILES：0x82 的四欄＝這張影像（NV12 裡實際編的那一張，重送上一張時也是它）的注視點左上角，算圖像素除以 65535
    /// （stream.cpp 乘回去四捨五入就是原值）。等待畫面沒有注視點那塊：不標 foveated，client 只畫全視野。
    /// 單卡（§VR-SINGLE-TILES）與一卡一眼（§VR-DUAL-TILES）共用。只寫進 packet：擷取時寫進 img->vr 的話，重送與等待畫面會帶著
    /// 別張影像的位置，協力向量的估計器也會把它當成光軸中心
    void stamp_gaze_tiles(video::vr_frame_meta_t &meta, const int org[2][2], bool pattern) {
      meta.foveated = !pattern;
      for (int e = 0; e < 2; ++e) {
        meta.fovea_centre[e][0] = ::vr::dual_tiles::header_coord(org[e][0]);
        meta.fovea_centre[e][1] = ::vr::dual_tiles::header_coord(org[e][1]);
      }
    }

    class linux_vr_img_t: public img_t {
    public:
      std::shared_ptr<CaptureServer> server;
      int conn = 0;  ///< 哪一條擷取連線（只有一條時是 0）
      uint32_t ring = 0;  ///< §REVIEW-1215 R006：單眼影像屬於哪一個 CaptureServer 環，還 slot 時要帶，避免 ack 落到換掉後的新環
      uint64_t generation = 0;  ///< 擷取這張影像時 shared_ring 的 generation，轉換前比對是否已換環
      uint32_t epoch = 0;
      uint32_t slot = 0;
      bool hold = false;

      // §VR-DUAL-EYE：這張影像佔著的 slot。左右眼各一條連線時各佔一個（eye_hold＝{0,1}）；
      // 兩隻眼讀同一個 slot（Sbs、Mono）時只用 holds[0]（eye_hold＝{0,0}、shared_hold）。
      struct Hold {
        int conn = 0;
        uint32_t ring = 0;  ///< CaptureServer::Event::ring_id：這張影像可能在池子裡放很久，環換掉之後就不能再還
        uint32_t epoch = 0;
        uint32_t slot = 0;
        bool active = false;
      };

      bool dual = false;
      Hold holds[2];
      int eye_hold[2] = {0, 1};
      bool shared_hold = false;
      uint64_t plan = 0;  ///< 擷取時的來源版本（SharedDual::plan）
      uint64_t tick = 0;
      int64_t t_submit_ns = 0;  ///< 兩眼裡較早的那個「佔到 slot」時刻
      int64_t t_ready_ns = 0;  ///< 兩眼裡較晚的那個「畫面寫完」時刻
      double pair_skew_ms = 0;
      /// 分塊（§VR-DUAL-TILES、§VR-SINGLE-TILES）：擷取時依視線算好的注視點那塊左上角（算圖座標，[眼][x,y]）。
      /// have_tile_org＝false 時用影像正中
      int tile_org[2][2] = {{0, 0}, {0, 0}};
      bool have_tile_org = false;

      void release_slot() {
        if (!hold) {
          return;
        }
        hold = false;
        if (server) {
          // §REVIEW-1215 R006：帶 ring_id；環已換掉、連線編號被重用時 server 不會誤 ack 新環
          server->release(conn, ring, epoch, slot);
        }
      }

      void release_hold(int index) {
        Hold &h = holds[index];
        if (!h.active) {
          return;
        }
        h.active = false;
        if (server) {
          server->release(h.conn, h.ring, h.epoch, h.slot);
        }
      }

      void release_all() {
        release_slot();
        release_hold(0);
        release_hold(1);
      }

      void reset_dual() {
        dual = false;
        ring = 0;
        generation = 0;
        holds[0] = holds[1] = Hold {};
        eye_hold[0] = 0;
        eye_hold[1] = 1;
        shared_hold = false;
        plan = 0;
        tick = 0;
        t_submit_ns = t_ready_ns = 0;
        pair_skew_ms = 0;
        have_tile_org = false;
      }

      ~linux_vr_img_t() override {
        release_all();
      }
    };

    /// §VR-CUDA-TUNE：一個編碼器現在的設定與最近約一秒的編碼時間（給 log）
    std::string tune_status(const NvencCuda &enc, const ::nvenc::cuda_tune::speed_guard_t &guard) {
      const auto &w = guard.last_window();
      char text[160];
      if (w.frames > 0) {
        std::snprintf(text, sizeof(text), " busy avg/max=%.2f/%.2f ms over=%d/%d budget=%.2f ms", w.avg_ms(), w.max_ms, w.over, w.frames, w.budget_ms);
      } else {
        std::snprintf(text, sizeof(text), " busy=-");
      }
      return "device=" + std::to_string(enc.cuda_device()) + " level=" + std::to_string(enc.tune_level()) + "/" + std::to_string(enc.tune_last_level()) +
             " " + ::nvenc::cuda_tune::describe(enc.params().tune) + text;
    }

    /// 有東西可看才定期印：使用者的設定在用，或退過
    bool tune_active(const NvencCuda &enc) {
      return enc.tune_level() > 0 || !enc.params().tune.built_in();
    }

    /// 估向量要知道的這一張（encode_one 當下的值）
    struct MotionInput {
      int64_t frame_nr = 0;
      std::optional<video::vr_frame_meta_t> vr_meta;
      bool pattern = true;
      bool fresh = false;  ///< 這一張是新轉好的畫面（不是重編上一張、不是等待畫面）
      int mv_div = 1;  ///< 編碼分頻；0＝這一張不估、不送（§VR-MV-HALF）
      int mv_fps = 0;  ///< 主機出幀率（沒除分頻）
      int mv_video_kbps = 0;
    };

#if defined(VIPLE_VR_DUAL_MV)
    /// 一隻眼在哪個編碼器、編碼影像的哪一部分上估
    struct MotionEye {
      NvencCuda *enc = nullptr;
      MotionView view = MotionView::Whole;
    };

    /// 建立這一隻眼的估計器（已經有就不做事）。編碼器每次重開都要再做一次。失敗只是沒有向量
    void enable_eye_motion(const encode_device_t &dev, const MotionEye &eye, int index, const char *path) {
      if (dev.vr_mv_mode <= 0 || (!eye.enc->is_open() && !eye.enc->is_convert_open()) || eye.enc->motion_enabled(eye.view)) {
        return;
      }
      if (eye.enc->enable_motion(index == 0 ? dev.vr_mv_cx_l : dev.vr_mv_cx_r, index == 0 ? dev.vr_mv_cy_l : dev.vr_mv_cy_r, dev.vr_mv_tan_w, dev.vr_mv_tan_h, VRMV_MAX_GRID_W, VRMV_MAX_GRID_H, eye.view)) {
        BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] " << path << ": eye " << index << " motion estimator ready on device " << eye.enc->cuda_device();
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] " << path << ": eye " << index << " motion estimator unavailable on device " << eye.enc->cuda_device() << " ("
                           << eye.enc->last_error() << "); no vectors are sent, the headset estimates motion itself";
      }
    }

    /// §VR-DUAL-MV：我們自己的編碼器上的主機協力向量。雙顯卡每眼一個編碼器（兩張卡同時估）；§VR-SINGLE-MV（單顯卡：Linux 主機、
    /// Windows 的 runtime 路徑）兩眼在同一個編碼器的同一張影像上，一前一後估。全部只在編這一張的那條執行緒上用（雙顯卡的管線開著是 enc_lane），一次一張。
    /// 順序：begin()（決定這一張要不要估、跟上一張能不能比）→ 影像交給 NVENC 之後每眼 launch() → attach()（封包送出之前
    /// 掛上「還沒好」的工作）→ 封包送出 → finish()（等 GPU、合併、壓縮、標成好了）。影像不等向量。
    class CudaMotion {
    public:
      /// dev：協商的參數（vr_mv_*）。one_gpu＝兩眼在同一個編碼器上
      CudaMotion(const encode_device_t &dev, MotionEye left, MotionEye right, bool one_gpu):
          dev_(dev),
          eye_ {left, right},
          one_gpu_(one_gpu),
          path_(one_gpu ? "single" : "dual") {
        rate_.set_dense_cap(::vr::mv_budget::k_dense_cap_bytes);
      }

      struct Picture {
        bool run = false;
        ::vr::mv_dual::pair_t pair;
        bool launched[2] = {false, false};
        std::shared_ptr<video::vr_game_mv_job_t> job;
      };

      double last_gpu_ms[2] = {-1.0, -1.0};  ///< 上一次 finish() 每隻眼的估計時間（沒有 event 時用 wait_ms）
      bool last_ok[2] = {false, false};       ///< 上一次 finish() 每隻眼的估計有沒有成功
      bool last_timeout[2] = {false, false};  ///< 上一次 finish() 哪隻眼逾時

      /// 這隻眼的編碼器換了物件（§VR-ENC-OFFLOAD 退回強卡）：舊的參考影像不能再用
      void rebind_eye(int index, MotionEye eye) {
        if (eye_[index].enc != eye.enc) {
          eye_[index] = eye;
          ref_.drop();
        }
      }

      Picture begin(const MotionInput &j) {
        Picture pic;
        if (dev_.vr_mv_mode <= 0 || !j.vr_meta) {
          return pic;
        }
        const double now = now_s();
        log_stats(now);
        const bool ready = eye_[0].enc->motion_enabled(eye_[0].view) && eye_[1].enc->motion_enabled(eye_[1].view);
        if (!ready || j.mv_div <= 0 || j.pattern) {
          ref_.drop();
          budget_mon_.idle();
          if (ready && j.mv_div <= 0) {
            ++half_idle_;
          }
          // 送過向量之後估計器沒了（換卡重開失敗）：告訴頭盔改用自己估的
          if (!ready && sent_any_ && !j.pattern) {
            notice_ = true;
            sent_any_ = false;
          }
          return pic;
        }
        if (!j.fresh) {
          return pic;  // 重編上一張：畫面沒變，參考照留（跟單顯卡一樣，重複幀不估、不送）
        }
        bool retried = false;
        if (budget_mon_.blocked(now, &retried)) {
          ref_.drop();
          return pic;
        }
        if (retried) {
          fails_ = 0;
          BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] " << path_ << ": retrying after cooldown (stopped " << budget_mon_.mon.retries << " time(s))";
        }
        pic.run = true;
        notice_ = false;  // 又開始送向量了：還沒送出去的停用標記作廢，不要在之後某張沒有向量的影像上才送
        // 有一隻眼的編碼器剛換卡重開：那張卡上沒有上一張的亮度，換完的第一張又可能就是新畫面（中間沒有等待畫面）
        ref_.require(eye_[0].enc->motion_has_reference(eye_[0].view), eye_[1].enc->motion_has_reference(eye_[1].view));
        pic.pair = ref_.pair(j.vr_meta->valid, j.vr_meta->rot, j.vr_meta->pos);
        rot_skip_ += pic.pair.too_fast ? 1 : 0;
        return pic;
      }

      /// 各眼自己的執行緒，影像剛交給 NVENC
      void launch(Picture &pic, int index) {
        if (one_gpu_ && index == 1 && !pic.launched[0]) {
          return;  // 左眼沒排進去，這一張兩眼都不送：右眼不必白算；也不要在這裡把左眼的逾時標記清掉，finish() 要靠它分「太忙」與「壞掉」
        }
        if (pic.run) {
          float move[3];
          pic.pair.eye_move((index == 0 ? -0.5f : 0.5f) * dev_.vr_mv_ipd_m, move);
          pic.launched[index] = eye_[index].enc->motion_launch(pic.pair.ok, pic.pair.wvec, move, eye_[index].view);
        }
      }

      /// 這一張不送出去了（編碼失敗）：等 GPU 做完（一樣有期限）就好
      void abandon(Picture &pic) {
        for (int i = 0; i < 2; ++i) {
          if (pic.launched[i]) {
            eye_[i].enc->motion_finish(::vr::mv_dual::k_wait_max_ms, eye_[i].view);
          }
        }
        ref_.drop();
      }

      /// 封包送出之前。重複幀、已經有遊戲自己的向量（沒有 force_image）時不掛——但參考照樣更新
      void attach(Picture &pic, video::vr_frame_meta_t &meta) {
        if ((meta.flags & VIPLE_VR_FF_REPEATED) != 0 || (meta.game_mv != nullptr && dev_.vr_mv_mode != 2)) {
          return;
        }
        auto job = std::make_shared<video::vr_game_mv_job_t>();
        if (notice_ && !pic.run) {
          // 停用：一個標頭，頭盔收到就改用自己估的（單顯卡照舊只留時間扭曲，見 client 的 serverMvOnly）
          notice_ = false;
          const auto marker = ::vr::mv_codec::make_host_off_marker();
          job->compressed.assign(marker.begin(), marker.end());
          job->state.store(video::vr_game_mv_job_t::ready, std::memory_order_release);
        } else if (pic.launched[0] && pic.launched[1]) {
          pic.job = job;
        } else {
          return;
        }
        meta.game_mv = std::move(job);
        meta.game_mv_meta.k_step = 1;
        meta.game_mv_meta.gain_q10 = 1024;
        meta.game_mv_meta.repeat_marker = false;
      }

      /// 封包已經送出
      void finish(Picture &pic, const MotionInput &j) {
        last_gpu_ms[0] = last_gpu_ms[1] = -1.0;
        last_ok[0] = last_ok[1] = false;
        last_timeout[0] = last_timeout[1] = false;
        if (!pic.run) {
          return;
        }
        const auto t_sent = std::chrono::steady_clock::now();
        const double now = now_s();
        MotionResult r[2];
        double wait_ms = 0.0;
        bool slow = false;  // GPU 沒在期限內做完，或上一次放棄的那一趟還在跑
        for (int i = 0; i < 2; ++i) {
          if (pic.launched[i]) {
            r[i] = eye_[i].enc->motion_finish(std::max(0.0, ::vr::mv_dual::k_wait_max_ms - wait_ms), eye_[i].view);
            wait_ms += r[i].wait_ms;
          }
          slow = slow || r[i].timeout || eye_[i].enc->motion_stale(eye_[i].view);
        }
        if (dev_.vr_mv_test_delay_ms > 0) {
          // 測試用（vr_fruc_srv_test_delay_*）：假裝 GPU 慢，驗自動停用
          if (test_start_s_ < 0.0) {
            test_start_s_ = now;
          }
          if (dev_.vr_mv_test_delay_secs <= 0 || now - test_start_s_ < dev_.vr_mv_test_delay_secs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(dev_.vr_mv_test_delay_ms));
            wait_ms += dev_.vr_mv_test_delay_ms;
          }
        }
        for (int i = 0; i < 2; ++i) {
          if (pic.launched[i]) {
            last_gpu_ms[i] = r[i].ok ? (r[i].gpu_ms >= 0.0 ? r[i].gpu_ms : r[i].wait_ms) : -1.0;
            last_ok[i] = r[i].ok;
            last_timeout[i] = r[i].timeout;
          }
        }
        const auto t_pack = std::chrono::steady_clock::now();
        const bool ok = r[0].ok && r[1].ok && r[0].grid_w == r[1].grid_w && r[0].grid_h == r[1].grid_h;
        double reduce_ms = 0.0;
        bool encoded = false;
        if (ok) {
          fails_ = 0;
          // 兩眼的亮度都換成這一張了：下一張跟它比
          ref_.set(j.vr_meta->valid, j.vr_meta->rot, j.vr_meta->pos);
          if (pic.job) {
            encoded = pack(pic, j, r, reduce_ms);
          }
        } else {
          // 任一隻眼沒算出來：這一張兩眼都不送，下一張沒有參考、從歸零標記重新開始
          ref_.drop();
          ++eye_fail_;
          if (slow) {
            // 卡太忙不是壞掉：當作來不及，交給下面的預算規則（一直這樣才停用）
            if (++timeouts_ == 1) {
              BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] " << path_ << ": estimate gave up after " << wait_ms << "ms f=" << j.frame_nr
                              << " (GPU busy); the video does not wait for it (count in the 10s line)";
            }
          } else if (++fails_ == 1 || fails_ == k_max_fails) {
            BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] " << path_ << ": estimate failed f=" << j.frame_nr << " (left=" << (r[0].ok ? "ok" : eye_[0].enc->last_error())
                               << " right=" << (r[1].ok ? "ok" : eye_[1].enc->last_error()) << "); neither eye is sent for this picture";
          }
        }
        if (pic.job) {
          pic.job->state.store(encoded ? video::vr_game_mv_job_t::ready : video::vr_game_mv_job_t::failed, std::memory_order_release);
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double pack_ms = std::max(0.0, std::chrono::duration<double, std::milli>(t_end - t_pack).count() - reduce_ms);
        const double lag_ms = std::chrono::duration<double, std::milli>(t_end - t_sent).count();
        const bool late = slow || lag_ms > ::vr::mv_dual::k_late_ms;
        sent_any_ = sent_any_ || encoded;
        ++frames_;
        late_ += late ? 1 : 0;
        for (int i = 0; i < 2; ++i) {
          add(gpu_[i], r[i].gpu_ms);
        }
        add(wait_, wait_ms);
        add(cpu_, pack_ms);
        const double interval_ms = 1000.0 / std::max(15.0, static_cast<double>(j.mv_fps > 0 ? j.mv_fps : 90) / std::max(1, j.mv_div));
        const double cost = ::vr::mv_dual::picture_cost_ms(::vr::mv_dual::both_eyes_gpu_ms(r[0].gpu_ms, r[1].gpu_ms, one_gpu_), wait_ms, pack_ms);
        const bool stop = budget_mon_.on_picture(now, cost, late, interval_ms);
        if (stop || fails_ >= k_max_fails) {
          if (!stop) {
            // GPU 那邊一直失敗：照嚴重超標的間隔再試，不要每一張都試一次
            budget_mon_.mon.last_severe = true;
            budget_mon_.cooldown_s = budget_mon_.mon.on_disable();
            budget_mon_.off = true;
            budget_mon_.off_until_s = now + budget_mon_.cooldown_s;
            budget_mon_.idle();
          }
          fails_ = 0;
          notice_ = true;
          sent_any_ = false;
          ref_.drop();
          BOOST_LOG(warning) << "[VIPLE-VR-FRUC-SRV] " << path_ << ": auto_off triggered (" << (stop ? "over budget" : "estimates keep failing") << ", cost avg="
                             << budget_mon_.last_avg_ms << "ms, interval=" << interval_ms << "ms, last gpu L=" << r[0].gpu_ms << " R=" << r[1].gpu_ms << " wait=" << wait_ms
                             << " lag=" << lag_ms << "ms, cooldown=" << budget_mon_.cooldown_s << "s); the headset estimates motion itself meanwhile (one-GPU clients before 2.1.64 only reproject head rotation)";
        }
      }

    private:
      static constexpr int k_max_fails = 30;

      struct Sum {
        double sum = 0, max = 0;
        uint64_t n = 0;
      };

      static void add(Sum &s, double v) {
        if (v >= 0) {
          s.sum += v;
          s.max = std::max(s.max, v);
          ++s.n;
        }
      }

      static double now_s() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
      }

      bool pack(Picture &pic, const MotionInput &j, const MotionResult r[2], double &reduce_ms) {
        const int eye_w = r[0].grid_w;
        const int h = r[0].grid_h;
        const size_t cells = static_cast<size_t>(eye_w) * 2u * h;
        vx_.assign(cells, 0);
        vy_.assign(cells, 0);
        uint8_t flags = ::vr::mv_codec::k_flag_server_assist | ::vr::mv_codec::k_flag_head_rot_subtracted;
        bool usable = pic.pair.ok && r[0].cells != nullptr && r[1].cells != nullptr;
        if (usable) {
          ::vr::mv_dual::stats_t stats;
          for (int i = 0; i < 2; ++i) {
            ::vr::mv_dual::merge_eye(r[i].cells, i, eye_w, h, vx_.data(), vy_.data(), stats);
          }
          if (::vr::mv_dual::low_confidence(static_cast<uint32_t>(cells), stats)) {
            ++low_conf_;
            usable = false;
            std::fill(vx_.begin(), vx_.end(), static_cast<int16_t>(0));
            std::fill(vy_.begin(), vy_.end(), static_cast<int16_t>(0));
          }
        }
        if (!usable) {
          flags |= ::vr::mv_codec::k_flag_reset;
        }
        const auto t0 = std::chrono::steady_clock::now();
        const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(t0.time_since_epoch()).count();
        rate_.set_rate(j.mv_video_kbps, (j.mv_fps > 0 ? j.mv_fps : 90) / std::max(1, j.mv_div), now_us);
        uint16_t gw = 0, gh = 0;
        const bool ok = ::vr::mv_codec::encode_budgeted(rate_, now_us, static_cast<uint16_t>(eye_w * 2), static_cast<uint16_t>(h), flags, vx_.data(), vy_.data(), pic.job->compressed, gw, gh, &scratch_);
        if (rate_.level() > 0) {
          reduce_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();  // §VR-MV-BUDGET：省流量多花的 CPU 不算
        }
        grid_w_ = eye_w * 2;
        grid_h_ = h;
        bytes_ += pic.job->compressed.size();
        return ok && !pic.job->compressed.empty();
      }

      void log_stats(double now) {
        if (last_log_s_ < 0.0) {
          last_log_s_ = now;
          return;
        }
        const double secs = now - last_log_s_;
        if (secs < 10.0) {
          return;
        }
        const auto show = [](const Sum &s) {
          char text[48];
          if (s.n == 0) {
            return std::string("-");
          }
          std::snprintf(text, sizeof(text), "%.2f/%.2f", s.sum / static_cast<double>(s.n), s.max);
          return std::string(text);
        };
        BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] server 10s: dual=" << (one_gpu_ ? 0 : 1) << (one_gpu_ ? " cuda=1" : "") << " frames=" << frames_ << " grid=" << grid_w_ << "x" << grid_h_
                        << " auto_off=" << (budget_mon_.off ? 1 : 0) << " low_conf=" << low_conf_ << " rot_skip=" << rot_skip_ << " eye_fail=" << eye_fail_ << " timeout=" << timeouts_
                        << " late=" << late_ << " avg/max ms: gpu L=" << show(gpu_[0]) << " R=" << show(gpu_[1]) << " wait=" << show(wait_) << " cpu=" << show(cpu_)
                        << " mv_kbps=" << static_cast<double>(bytes_) * 8.0 / 1000.0 / secs << " level=" << rate_.level() << " budget_kbps=" << rate_.budget()
                        << " video_kbps=" << rate_.video_kbps() << " level_switches=" << (rate_.switches() - switches_seen_)
                        << (half_idle_ > 0 ? " half_idle=" + std::to_string(half_idle_) : std::string());
        switches_seen_ = rate_.switches();
        last_log_s_ = now;
        frames_ = low_conf_ = rot_skip_ = eye_fail_ = timeouts_ = late_ = half_idle_ = bytes_ = 0;
        gpu_[0] = gpu_[1] = wait_ = cpu_ = {};
      }

      const encode_device_t &dev_;
      MotionEye eye_[2];
      const bool one_gpu_;
      const char *const path_;
      ::vr::mv_dual::ref_t ref_;
      ::vr::mv_dual::budget_monitor_t budget_mon_;
      ::vr::mv_budget::controller_t rate_;
      std::vector<int16_t> vx_, vy_;
      std::vector<uint8_t> scratch_;
      bool notice_ = false;  ///< 下一個封包要帶停用標記
      bool sent_any_ = false;
      int fails_ = 0;  ///< 連續失敗幾張
      double test_start_s_ = -1.0;
      double last_log_s_ = -1.0;
      uint64_t frames_ = 0, low_conf_ = 0, rot_skip_ = 0, eye_fail_ = 0, timeouts_ = 0, late_ = 0, half_idle_ = 0, bytes_ = 0;
      uint64_t switches_seen_ = 0;
      int grid_w_ = 0, grid_h_ = 0;
      Sum gpu_[2], wait_, cpu_;
    };
#endif

    class linux_vr_encode_device_t: public encode_device_t {
    public:
      NvencCuda enc;
      bool pattern = true;
      bool fresh = false;  ///< §VR-SINGLE-MV：convert 轉好了一張新的，還沒編（重編上一張時是 false）
      double last_convert_ms = 0;
      uint64_t imported_generation = 0;
      bool imported = false;
      int device_index = -1;
      // §REVIEW-1215 R006：單眼 import 失敗時保留 pending 與原始 fds，退避後重試，不再一次失敗就永久降級
      uint64_t import_attempt_generation = 0;
      std::chrono::steady_clock::time_point import_retry_at {};
      int import_failures = 0;
      // §VR-SINGLE-TILES：編碼影像是 (2·tile_w)×(2·tile_h) 的四塊（上排兩眼全視野、下排兩眼注視點）。tile_w＝0＝編整張
      int tile_w = 0;
      int tile_h = 0;
      int tile_render_w = 0;
      int tile_render_h = 0;
      ::vr::dual_tiles::eye_spans_t tile_eyes {};  ///< 兩眼在目前匯入的擷取影像裡的範圍
      int pic_org[2][2] = {{0, 0}, {0, 0}};  ///< NV12 裡現在那張影像的注視點左上角（算圖座標），上線的 0x82 照它填
      bool logged_tile_scale = false;

      ~linux_vr_encode_device_t() override {
        enc.close();
        if (g_open_device.load() == device_index) {
          g_open_device.store(-1);
        }
      }

      bool try_import() {
        SharedRing &ring = shared_ring();
        std::lock_guard lock(ring.mu);
        if (!ring.pending) {
          ring.slots_live = imported && ring.generation == imported_generation;
          ::video::vr_capture_state.store(
            static_cast<uint8_t>(ring.slots_live ? ::vr::rate_guard::capture_state_e::live : ::vr::rate_guard::capture_state_e::pattern),
            std::memory_order_relaxed);
          return ring.slots_live;
        }
        if (!ring.size_ok) {
          close_fds(ring.fds);
          ring.pending = false;
          ring.slots_live = false;
          ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
          return false;
        }
        if (ring.generation != import_attempt_generation) {
          import_attempt_generation = ring.generation;
          import_retry_at = {};
          import_failures = 0;
        }
        const auto now = std::chrono::steady_clock::now();
        if (import_retry_at != std::chrono::steady_clock::time_point {} && now < import_retry_at) {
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
        // §REVIEW-1215 R006：import_ring 會吃掉 fds；改 dup 一份給它，原始的留在 shared_ring 供失敗重試，
        // 成功後才關掉原始 fds。上次已經把失敗的視為已消費清掉 pending，一次暫時性失敗就永久停在等待畫面。
        os_handle_t import_fds[3] = {kNoOsHandle, kNoOsHandle, kNoOsHandle};
        for (int i = 0; i < 3; ++i) {
          import_fds[i] = dup_os_handle(ring.fds[i]);
        }
        const bool ok = enc.import_ring(import_fds, ring.sizes, ring.width, ring.height);
        imported_generation = ring.generation;
        if (ok) {
          ring.pending = false;
          imported = true;
          ring.slots_live = true;
          ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::live), std::memory_order_relaxed);
          close_fds(ring.fds);
          import_retry_at = {};
          import_failures = 0;
          if (tile_w > 0) {
            // §VR-SINGLE-TILES：兩眼的範圍跟著這個環走
            const EyeSplit &split = ring.split;
            tile_eyes = ::vr::dual_tiles::eye_spans(split.stereo, static_cast<int>(split.left_x), static_cast<int>(split.left_w), static_cast<int>(split.right_x), static_cast<int>(split.right_w), static_cast<int>(ring.width));
            BOOST_LOG(info) << "[VIPLE-VR-FOVEA] single encoder tiles: capture " << ring.width << "x" << ring.height << ", left eye x=" << tile_eyes.eye[0].x
                            << " w=" << tile_eyes.eye[0].w << ", right eye x=" << tile_eyes.eye[1].x << " w=" << tile_eyes.eye[1].w
                            << (split.stereo ? "" : " (one eye only: both eyes show it)");
          }
        } else {
          imported = false;
          ring.slots_live = false;
          ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
          const int shift = std::min(import_failures, 4);
          import_retry_at = now + std::chrono::milliseconds(250 * (1 << shift));
          ++import_failures;
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] import_ring failed: " << enc.last_error()
                           << " (retrying in " << (250 * (1 << shift)) << " ms)";
        }
        return ok;
      }

      /// §VR-SINGLE-TILES：兩眼的四塊一次轉完。org 回傳這一張用的注視點左上角（轉成功才由呼叫端記進 pic_org）
      ConvertResult convert_tiles(const linux_vr_img_t &vr, int org[2][2]) {
        for (int e = 0; e < 2; ++e) {
          // 擷取端沒算位置（不該發生）就用影像正中
          org[e][0] = vr.have_tile_org ? vr.tile_org[e][0] : std::max(0, (tile_render_w - tile_w) / 2);
          org[e][1] = vr.have_tile_org ? vr.tile_org[e][1] : std::max(0, (tile_render_h - tile_h) / 2);
        }
        NvencCuda::TileCrop crop[2];
        const ConvertResult converted = enc.convert_slot_packed_tiles(static_cast<int>(vr.slot), tile_eyes, org, crop);
        if (converted.ok && !logged_tile_scale && (crop[0].src_w != tile_render_w || crop[0].src_h != tile_render_h)) {
          // 遊戲交出的不是協商的算圖尺寸（不照建議、或自己又乘了算圖倍率）：裁切照比例換算，注視點那塊不再剛好 1:1
          logged_tile_scale = true;
          BOOST_LOG(warning) << "[VIPLE-VR-FOVEA] single encoder tiles: the game renders " << crop[0].src_w << "x" << crop[0].src_h << " per eye, not the negotiated "
                             << tile_render_w << "x" << tile_render_h << "; gaze tile scaled from a " << crop[0].w << "x" << crop[0].h << " crop";
        }
        return converted;
      }

      int convert(img_t &img) override {
        auto *vr = dynamic_cast<linux_vr_img_t *>(&img);
        const bool live = try_import();
        // §REVIEW-1215 R006：單眼影像也要比對 shared_ring generation；舊環的影像不能拿去讀新環的同一個 slot
        const bool ring_current = vr != nullptr && vr->generation == imported_generation;
        if (vr != nullptr && vr->hold && live && imported && ring_current) {
          int org[2][2] = {{0, 0}, {0, 0}};
          const ConvertResult converted = tile_w > 0 ? convert_tiles(*vr, org) : enc.convert_slot(static_cast<int>(vr->slot));
          vr->release_slot();
          if (converted.ok) {
            pattern = false;
            fresh = true;
            last_convert_ms = converted.convert_ms;
            ::vr::gpu_prio::inbox().note(::vr::gpu_prio::lane_e::convert_left, converted.convert_ms);  // §VR-GPU-PRIO-AUTO
            if (tile_w > 0) {
              std::memcpy(pic_org, org, sizeof(pic_org));
            }
            if (converted.luma >= 0 && converted.luma_max >= 0) {
              // §VR-COMPAT 黑畫面檢查：約每秒一筆（NvencCuda 在 convert 同步後稀疏取樣 Y 平面）。
              ::vr::compat::note_frame_luma(converted.luma, converted.luma_max, converted.luma_full_range);
            }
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
#if defined(VIPLE_VR_DUAL_MV)
        // §VR-SINGLE-MV：協商的值（vr_mv_*）在編碼器開好之後才填進 device，所以在這裡開。換卡會 reinit，整個 session 重建。
        // §REVIEW-1224 P9-3：Linux 單顯卡原本另有一份 Vulkan 估計器，在轉換之前同步等它讀完來源，顯示卡吃滿時每張多等幾毫秒、
        // 幀率掉約四分之一。改成跟 Windows 與雙顯卡同一份：影像送出之後才等，最多 k_wait_max_ms
        if (device_ && device_->vr_mv_mode > 0) {
          const MotionEye left {&device_->enc, MotionView::LeftEye};
          const MotionEye right {&device_->enc, MotionView::RightEye};
          enable_eye_motion(*device_, left, 0, "single");
          enable_eye_motion(*device_, right, 1, "single");
          motion_.emplace(*device_, left, right, true);
        }
#endif
      }

      int convert(img_t &img) override {
        if (!device_) {
          return -1;
        }
        return device_->convert(img);
      }

      void set_vr_mv_enc_div(int enc_div) override {
        if (device_) {
          device_->vr_mv_enc_div = std::max(0, enc_div);  // §VR-MV-HALF：0＝這一張不估、不送
        }
      }

      // §VR-RT-PACE：S2C_HZ 的 MV_LIVE 旗標說的就是這件事；runtime 的更新率能中途換之前這裡沒有接
      void set_vr_mv_live_fps(int fps) override {
        if (device_) {
          device_->vr_mv_live_fps = fps;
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

      // §VR-RFI：這裡只確認做得到並記下起點，真正作廢在 encode_one 編下一張之前
      bool vr_invalidate_refs(uint32_t first_lost) override {
        if (!device_ || !device_->enc.can_invalidate_from(first_lost)) {
          return false;
        }
        rfi_first_ = first_lost;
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
        relax_tune_if_slow(frame_nr);  // §VR-CUDA-TUNE：換了設定會設 force_idr_
        const auto enc_start = std::chrono::steady_clock::now();
        bool want_idr = force_idr_;
        const uint32_t want_intra = intra_frames_;
        if (rfi_first_) {
          // §VR-RFI：這一張改參考丟張之前那張。作廢失敗就用 IDR 當恢復點（上層已經把這一張標成恢復點）
          if (!want_idr && !device_->enc.invalidate_from(*rfi_first_)) {
            BOOST_LOG(warning) << "[VIPLE-VR-RFI] f=" << frame_nr << " invalidation failed (" << device_->enc.last_error() << "), sending an IDR";
            want_idr = true;
          }
          rfi_first_.reset();
        }
        if (device_->pattern) {
          if (!device_->enc.fill_nv12(static_cast<uint64_t>(frame_nr))) {
            BOOST_LOG(error) << "[VIPLE-VR-LINUX] fill_nv12 failed: " << device_->enc.last_error();
            return -1;
          }
        }
#if defined(VIPLE_VR_DUAL_MV)
        // §VR-SINGLE-MV：順序同雙顯卡（run_job）：影像交給 NVENC 之後才排估計，封包送出之後才等結果
        MotionInput mv_in;
        CudaMotion::Picture mv;
        if (motion_) {
          mv_in.frame_nr = frame_nr;
          if (vr_meta) {
            mv_in.vr_meta = *vr_meta;
          }
          mv_in.pattern = device_->pattern;
          mv_in.fresh = device_->fresh && !device_->pattern;
          mv_in.mv_div = device_->vr_mv_enc_div;
          mv_in.mv_fps = device_->vr_mv_live_fps > 0 ? device_->vr_mv_live_fps : device_->vr_mv_fps;
          mv_in.mv_video_kbps = device_->vr_mv_video_kbps;
          mv = motion_->begin(mv_in);
        }
        device_->fresh = false;
        EncodedFrame encoded = device_->enc.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra, [&] {
          if (motion_) {
            motion_->launch(mv, 0);
            motion_->launch(mv, 1);
          }
        });
#else
        EncodedFrame encoded = device_->enc.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra);
#endif
        const auto enc_end = std::chrono::steady_clock::now();
        if (!encoded.ok || encoded.bitstream.empty()) {
#if defined(VIPLE_VR_DUAL_MV)
          if (motion_) {
            motion_->abandon(mv);
          }
#endif
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] encode failed: " << encoded.error;
          return -1;
        }
        force_idr_ = false;
        intra_frames_ = 0;
        const bool idr = want_idr || encoded.picture_type == kPicTypeIdr;
        if (!idr && !device_->pattern) {
          // §VR-CUDA-TUNE：這條路轉換與編碼在同一條執行緒上接著做，兩段加起來才是一幀佔用的時間
          tune_guard_.note(encoded.process_ms + device_->last_convert_ms, device_->vr_mv_live_fps > 0 ? device_->vr_mv_live_fps : static_cast<int>(device_->enc.params().fps));
        }
        // §VR-LINUX-QP（2026-12-07）：平均 QP 交給碼率控制器（Windows 由 nvenc_base 做）。以前 Linux 的 VR 場次 10 秒行一直是 qp=-，
        // 畫質閘（block=quality、quality-trim）沒有依據
        abr_signals::note_frame_qp(encoded.gate_qp, idr);  // §VR-FOVEA-QP：周邊刻意加粗的量已扣掉
        if (idr) {
          // §VR-AV1-IDR-QUALITY：跟 Windows 的 video.cpp 一樣帶平均 QP（AV1 是 qindex），恢復 IDR 的畫質才比得出前後
          BOOST_LOG(info) << "[VIPLE-QLOG] f=" << frame_nr << " sz=" << encoded.bitstream.size() << " IDR"
                          << (encoded.avg_qp >= 0 ? " qp=" + std::to_string(encoded.avg_qp) : std::string());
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
          if (frames_ > 0 && tune_active(device_->enc)) {
            BOOST_LOG(info) << "[VIPLE-VR-ENCCFG] f=" << frame_nr << " single: " << tune_status(device_->enc, tune_guard_);
          }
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
        if (device_->tile_w > 0) {
          stamp_gaze_tiles(packet->vr_meta, device_->pic_org, device_->pattern);  // §VR-SINGLE-TILES
        }
#if defined(VIPLE_VR_DUAL_MV)
        if (motion_ && vr_meta) {
          motion_->attach(mv, packet->vr_meta);
        }
#endif
        // §HOST-STALL：在封包喚醒廣播執行緒之前把這一張的擷取／轉色與編碼時間點發布出去並放進封包後備
        auto &stall = host_stall::current_encode;
        stall.log = host_stall::for_channel(channel_data);
        host_stall::fill_packet_stage_times(*packet, stall);
        host_stall::publish_encode(stall, frame_nr, host_stall::to_ns(enc_start), host_stall::to_ns(enc_end));
        packets->raise(std::move(packet));
#if defined(VIPLE_VR_DUAL_MV)
        if (motion_) {
          motion_->finish(mv, mv_in);  // 影像已經送出，這裡才等 GPU、合併、壓縮（最多 k_wait_max_ms）
        }
#endif
        return 0;
      }

    private:
      /// §VR-CUDA-TUNE：使用者的 NVENC 設定持續編不完一幀時換到更快的一級（只退不升）。下一張是 IDR
      void relax_tune_if_slow(int64_t frame_nr) {
        NvencCuda &enc = device_->enc;
        const int from = enc.tune_level();
        const int to = tune_guard_.want(from, enc.tune_last_level());
        if (to <= from) {
          return;
        }
        const std::string before = tune_status(enc, tune_guard_);
        if (enc.relax_tune(to)) {
          force_idr_ = true;
          BOOST_LOG(warning) << "[VIPLE-VR-ENCCFG] f=" << frame_nr << " single: encoding does not fit in one frame (" << before
                             << "); stepped down to level " << enc.tune_level() << " " << ::nvenc::cuda_tune::describe(enc.params().tune) << ", next frame is an IDR";
        } else {
          BOOST_LOG(warning) << "[VIPLE-VR-ENCCFG] f=" << frame_nr << " single: encoding does not fit in one frame (" << before
                             << ") and the driver refused faster settings mid-session; keeping these, the next session starts faster";
        }
        tune_guard_.reset();
      }

      std::unique_ptr<linux_vr_encode_device_t> device_;
      ::nvenc::cuda_tune::speed_guard_t tune_guard_;  ///< §VR-CUDA-TUNE

#if defined(VIPLE_VR_DUAL_MV)
      std::optional<CudaMotion> motion_;  ///< §VR-SINGLE-MV：協商了協力向量才有；用到 device_，要排在它後面（先解構）
#endif
      bool force_idr_ = false;
      uint32_t intra_frames_ = 0;
      std::optional<uint64_t> rfi_first_;  ///< §VR-RFI：下一張編碼前要從這一張開始作廢參考
      uint64_t frames_ = 0;
    };

    // ── §VR-DUAL-EYE：一張顯示卡畫一隻眼，兩張卡各編一段位元流，接在同一幀裡送 ─────────────────────────
    //
    // 來源有五種，擷取執行緒決定、編碼執行緒照做（兩邊只靠 shared_dual() 交接）：
    //   Pattern  沒有可用的擷取環：兩個編碼器各送等待畫面（純黑）。
    //   Sbs      一條連線、一張並排影像（遊戲只用一張卡）：兩個編碼器都開在那張卡上，各取影像的一半。
    //   Mono     只有一隻眼的連線，而且等過 kLoneEyeGrace 另一隻眼還是沒來：兩個編碼器都開在那張卡上、編同一張圖
    //            （兩眼看到同一個畫面，沒有立體，但不黑、不停）。
    //   Pair     左右眼各一條連線、各在自己的卡上：依 tick 配對，每張卡就地轉換與編碼，像素不跨卡。
    //   Hold     原本有畫面、現在只剩一隻眼或兩眼同時暫時斷開且還在寬限時間（kLoneEyeGrace）之內：兩眼都停在最後一張。
    // 編碼器跟著來源所在的卡走：來源換卡時，那隻眼的 NvencCuda 在編碼執行緒就地關掉重開，兩眼一起從 IDR 開始。
    // 這裡不回 capture_e::reinit，所以換卡不會拆掉擷取 socket、遊戲那邊不用重連。
    // DualMode、dual_mode_name 與 kLoneEyeGrace 定義在 vr_dual_mode.h，供單元測試共用。
    // 一隻眼的幀等另一隻眼最久多久。超過就退回那個 slot（不編），擷取端的三個 slot 不會被佔死。
    constexpr auto kPairMaxWait = 100ms;

    struct DualEyeSource {
      os_handle_t fds[3] = {kNoOsHandle, kNoOsHandle, kNoOsHandle};  ///< 這隻眼自己的一份 fd（dup 出來的），編碼端匯入時吃掉
      uint64_t sizes[3] {};
      uint32_t tex_w = 0;  ///< 匯入的影像大小
      uint32_t tex_h = 0;
      uint32_t rect_x = 0;  ///< 只取橫向一段（Sbs）；rect_w＝0 表示整張
      uint32_t rect_w = 0;
      uint32_t vk_format = 0;
      int cuda_device = -1;  ///< 這隻眼的像素在哪張卡；-1＝沒有來源
      int last_device = -1;  ///< 上一次有來源時在哪張卡（編碼裝置重建時當預設，省一次搬家）
    };

    struct SharedDual {
      std::mutex mu;
      DualMode mode = DualMode::Pattern;
      uint64_t plan = 1;  ///< 每換一次來源 +1。影像、編碼端都記著自己是哪一版
      DualEyeSource eye[2];
      uint64_t applied_plan = 0;  ///< 編碼端已經照做到哪一版
      bool applied_ok = false;  ///< 那一版兩隻眼都匯入成功
      bool republish = false;  ///< 編碼裝置重建了（舊的把 fd 吃掉了），請擷取端重發一版
    };

    SharedDual &shared_dual() {
      static SharedDual dual;
      return dual;
    }

    // §DUAL-RULES：第二張卡開不起編碼器的原因（空＝沒有），編排器輪詢（dual_encoder_failure）
    std::mutex g_encoder_failure_mu;
    // 最近一次配對時兩眼有沒有對調（§DUAL-SWAP-EYES）：shared_dual().eye[].last_device 是照眼睛記的，換算成第幾張卡要靠它
    std::atomic<bool> g_eyes_swapped {false};
    std::string g_encoder_failure;

    // 測試用的開關檔：擷取 socket 同一個目錄下的 dual-test.conf（那個目錄是 0700，只有自己能寫）。
    // 沒有這個檔就全部關閉。每行「key = value」：
    //   force = 1         client 沒協商 dual 也照樣送兩段（舊 client 解不了，只用來在主機端存檔驗證）
    //   dump = <目錄>     把送出的每一幀與時間記錄存到這個目錄（每個編碼裝置一組 dual-<n>.bin、dual-<n>.csv）
    //   idr_every = N     每 N 幀要一張 IDR（驗兩眼同步）
    //   intra_every = N   每 N 幀要一次 intra refresh 波
    //   ignore_right = 1  當作右眼那條連線沒來（驗「只有一隻眼」的處理）
    //   assume_dual_tiles = 1  協商時當作 client 懂這一場的分塊（§VR-DUAL-TILES 的一卡一眼、§VR-SINGLE-TILES 的單卡；
    //                          舊 client 與模擬頭盔畫不對，只驗主機端）
    //   synthetic_gaze = 1     分塊時改用主機合成的視線（模擬頭盔沒有眼動，驗注視點那塊會不會跟著移）
    struct DualTest {
      bool present = false;
      bool force = false;
      std::string dump;
      int idr_every = 0;
      int intra_every = 0;
      bool ignore_right = false;
      bool assume_dual_tiles = false;  ///< §VR-DUAL-TILES、§VR-SINGLE-TILES：協商時當作 client 懂分塊（display_linux_vr.h）
      bool synthetic_gaze = false;  ///< §VR-DUAL-TILES：分塊時不看 client 的視線，改用主機自己合成的（緩慢繞圈＋每 3 秒跳一次）
      std::string layer_extra;  ///< 開發用：接在這一場 layer 設定後面的 KEY=VALUE（以 ; 分隔），試新遊戲的設定用
      bool pipeline = true;  ///< §VR-DUAL-PIPE：編這一張的同時轉下一張（pipeline=0＝照以前先轉再編，A/B 用）
      int fail_open = 0;  ///< §VR-CAP-RETRY：測試用，開兩眼編碼器的前幾次直接當成失敗（驗重試與收場打斷）
      vr::encode_offload::config_t offload;  ///< §VR-ENC-OFFLOAD：encode_offload／encode_offload_mv／encode_offload_fail_after
    };

    DualTest read_dual_test() {
      DualTest test;
#if defined(_WIN32)
      // §VR-WIN-RUNTIME：server 以 SYSTEM 跑，這個檔可以叫它把幀存到任意目錄（dump=）：只讀 server 自己的 protected 設定目錄
      // （<install>\config\vr\dual-test.conf），不讀一般使用者寫得到的地方
      std::ifstream in(platf::appdata() / "vr" / "dual-test.conf");
#else
      std::string path = config::vr.linux_capture_socket.empty() ? default_capture_socket_path() : config::vr.linux_capture_socket;
      const auto slash = path.rfind('/');
      if (slash == std::string::npos) {
        return test;
      }
      std::ifstream in(path.substr(0, slash) + "/dual-test.conf");
#endif
      if (!in) {
        return test;
      }
      test.present = true;
      std::string line;
      auto trim = [](std::string text) {
        const auto first = text.find_first_not_of(" \t\r");
        const auto last = text.find_last_not_of(" \t\r");
        return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
      };
      while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') {
          continue;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        if (key == "force") {
          test.force = value == "1";
        } else if (key == "dump") {
          test.dump = value;
        } else if (key == "idr_every") {
          test.idr_every = std::atoi(value.c_str());
        } else if (key == "intra_every") {
          test.intra_every = std::atoi(value.c_str());
        } else if (key == "ignore_right") {
          test.ignore_right = value == "1";
        } else if (key == "assume_dual_tiles") {
          test.assume_dual_tiles = value == "1";
        } else if (key == "synthetic_gaze") {
          test.synthetic_gaze = value == "1";
        } else if (key == "layer_extra") {
          // 值本身含 '='（KEY=VALUE;KEY=VALUE）：取第一個 '=' 之後的整段
          test.layer_extra = value;
        } else if (key == "pipeline") {
          test.pipeline = value != "0";
        } else if (key == "fail_open") {
          test.fail_open = std::max(0, std::atoi(value.c_str()));
        } else {
          test.offload.parse(key, value);  // §VR-ENC-OFFLOAD：encode_offload、encode_offload_mv、encode_offload_fail_after
        }
      }
      return test;
    }

    // 右眼的工作在這條執行緒跑，左眼在呼叫端的執行緒跑，兩張卡同時動。
    class EyeWorker {
    public:
      EyeWorker():
          thread_([this] {
            run();
          }) {
      }

      ~EyeWorker() {
        {
          std::lock_guard lock(mu_);
          quit_ = true;
        }
        cv_.notify_all();
        thread_.join();
      }

      void start(std::function<void()> job) {
        {
          std::lock_guard lock(mu_);
          job_ = std::move(job);
          busy_ = true;
        }
        cv_.notify_all();
      }

      void wait() {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [this] {
          return !busy_;
        });
      }

    private:
      void run() {
        std::unique_lock lock(mu_);
        while (true) {
          cv_.wait(lock, [this] {
            return quit_ || job_;
          });
          if (quit_) {
            return;
          }
          auto job = std::move(job_);
          job_ = nullptr;
          lock.unlock();
          job();
          lock.lock();
          busy_ = false;
          cv_.notify_all();
        }
      }

      std::mutex mu_;
      std::condition_variable cv_;
      std::function<void()> job_;
      bool busy_ = false;
      bool quit_ = false;
      std::thread thread_;
    };

    struct DualTimes {
      double convert_ms[2] {};
      double convert_wall_ms = 0;
      double encode_ms[2] {};
      double encode_wall_ms = 0;
      double pair_skew_ms = 0;  ///< 兩隻眼的幀到達 server 的時間差
      double submit_to_done_ms = -1;  ///< 擷取端佔到 slot → 兩段都編好、接好
      double ready_to_done_ms = -1;  ///< 兩眼的畫面都寫完 → 兩段都編好、接好
      double pipe_wait_ms = -1;  ///< §VR-DUAL-PIPE：encode_one 開頭等上一張編完的時間（轉完這一張時上一張還在編）
    };

    class linux_vr_dual_device_t: public encode_device_t {
    public:
      struct Eye {
        NvencCuda enc;
        int device_index = -1;
        bool imported = false;
        bool has_picture = false;
        uint32_t kbps = 0;
        EncodedFrame out;
        ::nvenc::cuda_tune::speed_guard_t tune_guard;  ///< §VR-CUDA-TUNE：編碼執行緒寫、encode_one 在 wait_encode() 之後讀
      };

      Eye eye[2];
      // §VR-ENC-OFFLOAD：右眼在強卡用 eye[1].enc 只轉 NV12（convert-only），第二張卡的 NVENC 是 weak。
      // 第二張卡出錯時 weak 關掉、eye[1].enc 就地接上 NVENC（promote_to_encoder）變回強卡的編碼器，同一場不再試。
      NvencCuda weak;
      int weak_device_index = -1;
      ::nvenc::cuda_tune::speed_guard_t weak_tune_guard;  ///< weak 的 §VR-CUDA-TUNE（eye[1].tune_guard 是強卡右眼的）
      bool offload_requested = false;  ///< 測試鍵與協商都成立
      std::atomic<bool> offload_active {false};  ///< 現在真的用弱卡編右眼。退回時由 enc_lane 改，convert() 可能同時在讀
      bool offload_dead = false;       ///< 這一場退回過強卡，不再試
      bool offload_mv_weak = true;     ///< encode_offload_mv：向量由哪張卡算（1＝第二張卡）
      int offload_fail_after = 0;      ///< encode_offload_fail_after：第 N 幀假裝失敗
      uint64_t offload_frames = 0;     ///< 已經讓弱卡處理幾張（fail_after 計數用，只在右眼工作執行緒寫）
      int offload_pending_failure = 0; ///< 上一張第二張卡向量失敗（failure_e），下一張當場退回強卡
      int offload_fallback_count = 0;  ///< 這一場退回強卡幾次（最多 1）
      int offload_other_hint = -1;     ///< 第二張卡先猜哪個 CUDA 編號（開場 want[1]）
#if defined(_WIN32)
      std::unique_ptr<platf::win_vr::gpu_clock_hold_t> weak_clock_hold;  ///< 弱卡編碼器開著時才有
#endif
      void *offload_host = nullptr;    ///< 釘住、兩個 context 都讀得到的中繼（≥2 格）
      size_t offload_host_bytes = 0;
      size_t offload_slot_bytes = 0;
      uint32_t offload_stage_pitch = 0;
      uint32_t offload_stage_rows = 0;
      uint32_t offload_stage_width = 0;
      /// 主執行緒的 convert()／搬運，與退回時關掉弱卡、就地接 NVENC（enc_lane）不重疊；也保護 offload_ring 與中繼
      std::mutex offload_conv_mu;
      vr::encode_offload::staging_ring_t offload_ring;
      EncoderRequest base;  ///< 單眼尺寸；cuda_device 與碼率每隻眼自己填
      std::string ptx;
      EyeWorker worker;  ///< convert 的右眼
      // §VR-DUAL-PIPE（2026-12-09）：編碼在自己的兩條執行緒跑（enc_lane＝左眼＋接起來送出，enc_right＝右眼），
      // encode_run 送出這一張就回去拿下一張來轉；每隻眼的 NV12 有兩塊（NvencCuda::enable_double_nv12），轉跟編碰不同塊。
      // 一次只有一張在編：下一次 encode_one、換來源（apply_eye）、改碼率、作廢參考、拆掉之前都先 wait_encode()。
      EyeWorker enc_lane;
      EyeWorker enc_right;
      bool fresh = false;  ///< §VR-DUAL-PIPE：這次 convert 兩眼都轉出新的一張（在後面那塊），下一次 encode_one 換到前面
      uint64_t plan_seen = 0;
      // §REVIEW-1215 R006：open／import 失敗的來源版本以退避重試（要求擷取端重發同一版來源），不再永久停在等待畫面
      std::chrono::steady_clock::time_point retry_at {};
      int retry_failures = 0;
      DualMode mode = DualMode::Pattern;
      bool pattern = true;  ///< 這一幀兩隻眼都送等待畫面（純黑）
      DualTimes times;
      // §VR-DUAL-CONSIST：兩眼共用的 2 秒取樣排程。由下面的 convert 迴圈每幀問一次，序號同時交給兩隻眼。
      vr::compat::dual_sample_scheduler_t consist_sched;
      // §DUAL-CONSIST-BURST（2026-12-14）：開頭 20 秒每幀都取一對（只做開場統計，抓單一幀的錯位）
      vr::compat::dual_burst_window_t consist_burst;
      uint64_t consist_burst_seq = 0;
      int64_t frame_submit_ns = 0;
      int64_t frame_ready_ns = 0;
      uint64_t frame_tick = 0;
      DualTest test;
      std::ofstream dump_bin;
      std::ofstream dump_csv;
      // §VR-DUAL-TILES：每眼那段是 tile_w×(2·tile_h)（上全視野、下注視點）。tile_w＝0＝不分塊
      int tile_w = 0;
      int tile_h = 0;
      int tile_render_w = 0;
      int tile_render_h = 0;
      int pic_org[2][2] = {{0, 0}, {0, 0}};  ///< NV12 裡現在那張影像的注視點左上角（算圖座標），上線的 0x82 照它填
      NvencCuda::TileCrop last_crop[2];  ///< 給 log：實際裁到來源的哪一塊
      bool logged_tile_scale = false;

      linux_vr_dual_device_t() {
        std::lock_guard lock(shared_dual().mu);
        shared_dual().republish = true;
        shared_dual().applied_ok = false;
      }

      ~linux_vr_dual_device_t() override {
        wait_encode();
        if (offload_host != nullptr) {
          eye[1].enc.free_portable_host(offload_host);
          offload_host = nullptr;
        }
        close_weak();
        eye[0].enc.close();
        eye[1].enc.close();
        std::lock_guard lock(shared_dual().mu);
        shared_dual().applied_ok = false;
      }

      /// §VR-ENC-OFFLOAD：關掉弱卡編碼器，連同維持時脈的小裝置
      void close_weak() {
#if defined(_WIN32)
        weak_clock_hold.reset();
#endif
        weak.close();
      }

      /// §VR-DUAL-PIPE：等在途的那一張編完、送出（沒有在途時立刻回來）
      void wait_encode() {
        enc_lane.wait();
      }

      /// §VR-ENC-OFFLOAD：右眼一張從強卡經中繼搬到弱卡的結果
      struct OffloadMove {
        bool done = false;
        vr::encode_offload::failure_e failure = vr::encode_offload::failure_e::none;
        std::string error;
        double copy_ms = -1;
        double upload_ms = -1;
      };

      /// §VR-ENC-OFFLOAD：搬右眼。back＝剛轉好的那塊（上一張還在編時就先搬），否則是前面那塊。
      /// 弱卡已經退回（或正在退回）時什麼都不做、done=false
      OffloadMove move_right_eye(uint64_t frame_nr, bool back) {
        using vr::encode_offload::failure_e;
        OffloadMove m;
        std::lock_guard lock(offload_conv_mu);
        if (!offload_active || offload_host == nullptr) {
          return m;
        }
        if (back && !(test.pipeline && eye[1].enc.double_nv12() && weak.double_nv12())) {
          return m;  // 只有一塊 NV12：編碼中不能寫，輪到這一張時再搬
        }
        const int slot = offload_ring.acquire(frame_nr);
        const auto fail = [&](failure_e kind, std::string why) {
          if (slot >= 0) {
            offload_ring.mark_failed(slot);
          }
          m.failure = kind;
          m.error = std::move(why);
          return m;
        };
        if (slot < 0) {
          return fail(failure_e::copy_to_staging, "staging ring has no free slot");
        }
        char *stage = static_cast<char *>(offload_host) + static_cast<size_t>(slot) * offload_slot_bytes;
        std::string error;
        if (!eye[1].enc.offload_read_to_host(back, stage, offload_stage_pitch, offload_stage_width, offload_stage_rows, &m.copy_ms, &error)) {
          return fail(failure_e::copy_to_staging, error.empty() ? "copy to staging failed" : error);
        }
        if (vr::encode_offload::exceeded_timeout(m.copy_ms)) {
          return fail(failure_e::timeout, "copy to staging took " + std::to_string(m.copy_ms) + " ms");
        }
        if (!offload_ring.mark_filled(slot) || !offload_ring.begin_move(slot)) {
          return fail(failure_e::copy_to_staging, "staging ring state error");
        }
        if (!weak.offload_write_from_host(back, stage, offload_stage_pitch, offload_stage_width, offload_stage_rows, &m.upload_ms, &error)) {
          return fail(failure_e::copy_to_weak, error.empty() ? "copy to second GPU failed" : error);
        }
        if (vr::encode_offload::exceeded_timeout(m.upload_ms)) {
          return fail(failure_e::timeout, "copy to second GPU took " + std::to_string(m.upload_ms) + " ms");
        }
        offload_ring.finish_move(slot);
        m.done = true;
        return m;
      }

      /// §VR-DUAL-PIPE：兩隻眼都有兩塊 NV12 才交給編碼執行緒；否則照以前在呼叫端先轉再編
      bool pipelined() const {
        if (!test.pipeline) {
          return false;
        }
        if (offload_active) {
          return eye[0].enc.double_nv12() && eye[1].enc.double_nv12() && weak.double_nv12();
        }
        return eye[0].enc.double_nv12() && eye[1].enc.double_nv12();
      }

      /// §VR-ENC-OFFLOAD：現在真正編右眼的物件（弱卡或退回後的強卡）
      NvencCuda &right_encoder() {
        return offload_active ? weak : eye[1].enc;
      }
      const NvencCuda &right_encoder() const {
        return offload_active ? weak : eye[1].enc;
      }
      ::nvenc::cuda_tune::speed_guard_t &right_tune_guard() {
        return offload_active ? weak_tune_guard : eye[1].tune_guard;
      }
      int right_device_index() const {
        return offload_active ? weak_device_index : eye[1].device_index;
      }
      bool right_ready() const {
        return offload_active ? (eye[1].enc.is_convert_open() && weak.is_open()) : eye[1].enc.is_open();
      }
      int other_device_for(int strong) const {
        const int count = NvencCuda::device_count();
        if (count < 2) {
          return -1;
        }
        if (offload_other_hint >= 0 && offload_other_hint != strong && offload_other_hint < count) {
          return offload_other_hint;
        }
        if (weak_device_index >= 0 && weak_device_index != strong && weak_device_index < count) {
          return weak_device_index;
        }
        for (int d = 0; d < count; ++d) {
          if (d != strong) {
            return d;
          }
        }
        return -1;
      }

      // §VR-ENC-OFFLOAD：強卡右眼轉換器（不開 NVENC session）
      bool open_convert_eye(int index, int cuda_device) {
        Eye &e = eye[index];
        e.enc.close();
        e.imported = false;
        e.has_picture = false;
        EncoderRequest request = base;
        request.cuda_device = cuda_device;
        request.bitrate_kbps = std::max<uint32_t>(e.kbps, 1);
        if (!e.enc.open_convert_only(request, ptx)) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] eye " << index << " convert-only open failed on device " << cuda_device << ": " << e.enc.last_error();
          e.device_index = -1;
          return false;
        }
        e.device_index = e.enc.cuda_device();
        e.tune_guard.reset();
        if (test.pipeline && !e.enc.enable_double_nv12()) {
          BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] eye " << index << " converter second NV12 unavailable (" << e.enc.last_error()
                             << "); converting and moving one after the other";
        }
        if (tile_w > 0 && !e.enc.set_tiles(static_cast<uint32_t>(tile_w), static_cast<uint32_t>(tile_h), static_cast<uint32_t>(tile_render_w), static_cast<uint32_t>(tile_render_h))) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] eye " << index << " converter foveation tiles unavailable on device " << cuda_device << ": " << e.enc.last_error();
          e.enc.close();
          e.device_index = -1;
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] right converter ready device=" << e.device_index << " " << base.width << "x" << base.height
                        << " tiles=" << (tile_w > 0 ? 1 : 0) << " nv12_buffers=" << (e.enc.double_nv12() ? 2 : 1);
        return true;
      }

      // §VR-ENC-OFFLOAD：第二張卡的右眼編碼器（不匯入擷取環，NV12 由中繼搬進來）
      bool open_weak_eye(int cuda_device) {
        close_weak();
        weak_device_index = -1;
        EncoderRequest request = base;
        request.cuda_device = cuda_device;
        request.bitrate_kbps = std::max<uint32_t>(eye[1].kbps, 1);
        if (!weak.open(request, ptx)) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] second GPU encoder open failed on device " << cuda_device << ": " << weak.last_error();
          return false;
        }
        weak_device_index = weak.cuda_device();
#if defined(_WIN32)
        weak_clock_hold = std::make_unique<platf::win_vr::gpu_clock_hold_t>(weak_device_index);
#endif
        weak_tune_guard.reset();
        if (test.pipeline && !weak.enable_double_nv12()) {
          BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] second GPU second NV12 unavailable (" << weak.last_error()
                             << "); converting and encoding one after the other";
        }
        if (tile_w > 0 && !weak.set_tiles(static_cast<uint32_t>(tile_w), static_cast<uint32_t>(tile_h), static_cast<uint32_t>(tile_render_w), static_cast<uint32_t>(tile_render_h))) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] second GPU foveation tiles unavailable on device " << cuda_device << ": " << weak.last_error();
          close_weak();
          weak_device_index = -1;
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] second GPU encoder ready device=" << weak_device_index << " " << base.width << "x" << base.height
                        << " kbps=" << eye[1].kbps << " nv12_buffers=" << (weak.double_nv12() ? 2 : 1)
                        << " mv=" << (offload_mv_weak ? "second GPU" : "strong GPU");
        return true;
      }

      void free_offload_host() {
        if (offload_host != nullptr) {
          eye[1].enc.free_portable_host(offload_host);
          offload_host = nullptr;
        }
        offload_host_bytes = 0;
        offload_slot_bytes = 0;
      }

      bool setup_offload_staging() {
        free_offload_host();
        const vr::encode_offload::layout_t layout = vr::encode_offload::make_layout(base.width, base.height, static_cast<uint32_t>(eye[1].enc.nv12_pitch()), static_cast<uint32_t>(weak.nv12_pitch()));
        if (!layout.ok) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] staging layout rejected: " << layout.error;
          return false;
        }
        const size_t bytes = static_cast<size_t>(layout.slot_bytes) * static_cast<size_t>(vr::encode_offload::kMinStagingSlots);
        void *ptr = nullptr;
        std::string err;
        if (!eye[1].enc.alloc_portable_host(bytes, &ptr, &err)) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] staging allocation failed: " << err;
          return false;
        }
        if (!offload_ring.configure(layout)) {
          eye[1].enc.free_portable_host(ptr);
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] staging ring configure failed";
          return false;
        }
        offload_host = ptr;
        offload_host_bytes = bytes;
        offload_slot_bytes = static_cast<size_t>(layout.slot_bytes);
        offload_stage_pitch = layout.pitch;
        offload_stage_rows = layout.rows;
        offload_stage_width = layout.width;
        BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] staging: " << vr::encode_offload::kMinStagingSlots << " slots x " << layout.slot_bytes
                        << " B (pitch " << layout.pitch << ", " << layout.rows << " rows, PORTABLE pinned)";
        return true;
      }

      void drop_offload_resources() {
        offload_pending_failure = 0;
        offload_ring.reset_encoder();
        free_offload_host();
        close_weak();
        weak_device_index = -1;
        if (eye[1].enc.is_convert_open() || eye[1].enc.convert_only()) {
          eye[1].enc.close();
        }
        eye[1].device_index = -1;
      }

      // 這個場次決定不再用弱卡（開不起來、搬運／編碼失敗、格式不支援）：資源收乾淨，呼叫端負責把右眼開回強卡
      void disable_offload(const char *why, bool count_fallback) {
        const bool was_active = offload_active;
        offload_active = false;
        offload_dead = true;
        if (count_fallback && was_active) {
          ++offload_fallback_count;
        }
        drop_offload_resources();
        BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] falling back to the strong GPU for the right eye: " << why
                           << " (offload off for the rest of this session)";
      }

      bool open_eye(int index, int cuda_device) {
        Eye &e = eye[index];
        e.enc.close();
        e.imported = false;
        e.has_picture = false;
        EncoderRequest request = base;
        request.cuda_device = cuda_device;
        request.bitrate_kbps = std::max<uint32_t>(e.kbps, 1);
        if (!e.enc.open(request, ptx)) {
          BOOST_LOG(error) << "[VIPLE-VR-DUAL] eye " << index << " nvenc open failed on device " << cuda_device << ": " << e.enc.last_error();
          e.device_index = -1;
          return false;
        }
        e.device_index = e.enc.cuda_device();
        e.tune_guard.reset();
        if (test.pipeline && !e.enc.enable_double_nv12()) {
          // 多一塊 NV12 開不起來：這隻眼維持一塊，整個場次照以前先轉再編（pipelined() 會是 false）
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] eye " << index << " second NV12 unavailable (" << e.enc.last_error()
                             << "); converting and encoding one after the other";
        }
        if (tile_w > 0 && !e.enc.set_tiles(static_cast<uint32_t>(tile_w), static_cast<uint32_t>(tile_h), static_cast<uint32_t>(tile_render_w), static_cast<uint32_t>(tile_render_h))) {
          // 編碼尺寸已經是分塊的版面，沒辦法退回整張：這一隻眼當作開不起來（上層重建／結束場次）
          BOOST_LOG(error) << "[VIPLE-VR-DUAL] eye " << index << " foveation tiles unavailable on device " << cuda_device << ": " << e.enc.last_error();
          e.enc.close();
          e.device_index = -1;
          return false;
        }
        enable_motion(index);
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] eye " << index << " encoder ready device=" << e.device_index
                        << " codec=" << (e.enc.params().codec == VideoCodec::Av1 ? "av1" : "hevc")
                        << " " << base.width << "x" << base.height
                        << " kbps=" << e.kbps
                        << " intra=" << (e.enc.params().enable_intra_refresh ? 1 : 0)
                        << " refs=" << e.enc.params().max_num_ref_frames << " rfi=" << (e.enc.params().ref_pic_invalidation ? 1 : 0)
                        << " nv12_buffers=" << (e.enc.double_nv12() ? 2 : 1)
                        << (tile_w > 0 ? " tiles=" + std::to_string(tile_w) + "x" + std::to_string(tile_h) + " (full view on top, gaze tile below; render " +
                                           std::to_string(tile_render_w) + "x" + std::to_string(tile_render_h) + ")" :
                                         std::string());
        return true;
      }

      /// §VR-DUAL-MV：協商了協力向量的場次，這張卡也估這一隻眼。編碼器每次重開都要再做一次；開場時協商的值是在
      /// 編碼器開好之後才填進來的（video.cpp 的 make_encode_device），所以 session 建構時再呼叫一次。失敗只是沒有向量
      void enable_motion(int index) {
#if defined(VIPLE_VR_DUAL_MV)
        if (index == 1 && offload_active) {
          NvencCuda *target = offload_mv_weak ? &weak : &eye[1].enc;
          enable_eye_motion(*this, {target, MotionView::Whole}, index, offload_mv_weak ? "offload-weak" : "offload-strong");
          return;
        }
        enable_eye_motion(*this, {&eye[index].enc, MotionView::Whole}, index, "dual");
#else
        (void) index;
#endif
      }

      // 原本的單眼換來源（一卡一眼或退回強卡後）。spec 的 fd 一律吃掉。
      void apply_eye_normal(int index, DualEyeSource &spec, DualMode new_mode) {
        Eye &e = eye[index];
        e.imported = false;
        if (new_mode == DualMode::Pattern || new_mode == DualMode::Hold || spec.cuda_device < 0) {
          close_fds(spec.fds);
          if (e.enc.is_open()) {
            e.enc.release_ring();
          }
          return;
        }
        if (!e.enc.is_open() || spec.cuda_device != e.device_index) {
          const int from = e.device_index;
          if (index == 1 && new_mode == DualMode::Pair && e.enc.is_open() && dual_encoder_failure(nullptr)) {
            // §DUAL-RULES：第二張卡的編碼器已經確定開不起來，編排器正要改一張卡重開：不要為了搬過去把還能用的這一個關掉，
            // 不然這段期間每一幀都編失敗、一直重建。來源當作沒匯入，兩眼停在上一張
            close_fds(spec.fds);
            return;
          }
          if (!open_eye(index, spec.cuda_device)) {
            close_fds(spec.fds);
            return;
          }
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] eye " << index << " encoder moved from device " << from << " to " << e.device_index
                          << " to stay on the GPU that renders it";
          need_idr_flag_.store(true);
        }
        if (spec.vk_format != 0 && spec.vk_format != kVkFormatB8G8R8A8Unorm && spec.vk_format != kVkFormatR8G8B8A8Unorm) {
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] vk_format=" << spec.vk_format << " treated as RGBA";
        }
        e.enc.set_source_bgr(spec.vk_format == kVkFormatB8G8R8A8Unorm);
        bool ok = e.enc.import_ring(spec.fds, spec.sizes, spec.tex_w, spec.tex_h);
        if (ok && spec.rect_w > 0) {
          ok = e.enc.set_source_rect(spec.rect_x, spec.rect_w);
        }
        if (!ok) {
          BOOST_LOG(error) << "[VIPLE-VR-DUAL] eye " << index << " import failed: " << e.enc.last_error();
          e.enc.release_ring();
        }
        e.imported = ok;
      }

      // §VR-ENC-OFFLOAD：右眼在強卡用 eye[1].enc 只轉 NV12、weak 在第二張卡編碼；來源的 fds 先 dup 一份給轉換器，
      // 成功才吃掉，失敗就還原成強卡編碼（同一場不再試）。
      void apply_eye_offload(DualEyeSource &spec, DualMode new_mode) {
        Eye &e = eye[1];
        e.imported = false;
        if (new_mode == DualMode::Pattern || new_mode == DualMode::Hold || spec.cuda_device < 0) {
          close_fds(spec.fds);
          if (e.enc.is_convert_open()) {
            e.enc.release_ring();
          }
          return;
        }
        if (new_mode != DualMode::Sbs && new_mode != DualMode::Mono) {
          disable_offload("capture is not one side-by-side picture", true);
          apply_eye_normal(1, spec, new_mode);
          return;
        }
        const int strong = spec.cuda_device;
        const int weak_dev = other_device_for(strong);
        if (weak_dev < 0) {
          disable_offload("no second CUDA device", true);
          apply_eye_normal(1, spec, new_mode);
          return;
        }
        if (!e.enc.is_convert_open() || e.device_index != strong || !weak.is_open() || weak_device_index != weak_dev || offload_host == nullptr) {
          free_offload_host();
          if (e.enc.is_convert_open() || e.enc.convert_only()) {
            e.enc.close();
          }
          close_weak();
          weak_device_index = -1;
          e.device_index = -1;
          if (!open_convert_eye(1, strong)) {
            disable_offload("right converter open failed", true);
            apply_eye_normal(1, spec, new_mode);
            return;
          }
          if (!open_weak_eye(weak_dev)) {
            const std::string why = "second GPU encoder open failed: " + weak.last_error();
            disable_offload(why.c_str(), true);
            apply_eye_normal(1, spec, new_mode);
            return;
          }
          if (!setup_offload_staging()) {
            disable_offload("staging memory allocation failed", true);
            apply_eye_normal(1, spec, new_mode);
            return;
          }
          offload_ring.reset_encoder();
          need_idr_flag_.store(true);
          enable_motion(1);
        }
        if (spec.vk_format != 0 && spec.vk_format != kVkFormatB8G8R8A8Unorm && spec.vk_format != kVkFormatR8G8B8A8Unorm) {
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] vk_format=" << spec.vk_format << " treated as RGBA";
        }
        e.enc.set_source_bgr(spec.vk_format == kVkFormatB8G8R8A8Unorm);
        os_handle_t cfds[3] = {dup_os_handle(spec.fds[0]), dup_os_handle(spec.fds[1]), dup_os_handle(spec.fds[2])};
        bool ok = e.enc.import_ring(cfds, spec.sizes, spec.tex_w, spec.tex_h);
        if (ok && spec.rect_w > 0) {
          ok = e.enc.set_source_rect(spec.rect_x, spec.rect_w);
        }
        if (!ok) {
          BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] right converter import failed: " << e.enc.last_error();
          e.enc.release_ring();
          disable_offload("right converter import failed", true);
          apply_eye_normal(1, spec, new_mode);
          return;
        }
        close_fds(spec.fds);
        spec.fds[0] = spec.fds[1] = spec.fds[2] = kNoOsHandle;
        e.imported = true;
      }

      // 把這隻眼換到新的來源：需要時把編碼器搬到來源所在的卡，再匯入擷取環。spec 的 fd 一律吃掉。
      void apply_eye(int index, DualEyeSource &spec, DualMode new_mode) {
        if (index == 1 && offload_active) {
          apply_eye_offload(spec, new_mode);
          return;
        }
        apply_eye_normal(index, spec, new_mode);
      }

      int convert(img_t &img) override {
        auto *vr = dynamic_cast<linux_vr_img_t *>(&img);
        const auto t0 = std::chrono::steady_clock::now();

        // 兩隻眼一起換到同一版來源：不會出現一隻眼已經換、另一隻眼還是舊的。
        DualEyeSource spec[2];
        bool take = false;
        {
          SharedDual &shared = shared_dual();
          std::lock_guard lock(shared.mu);
          if (shared.plan != plan_seen) {
            take = true;
            plan_seen = shared.plan;
            mode = shared.mode;
            for (int i = 0; i < 2; ++i) {
              spec[i] = shared.eye[i];
              for (os_handle_t &fd : shared.eye[i].fds) {
                fd = kNoOsHandle;
              }
            }
          }
        }
        if (take) {
          // §VR-DUAL-PIPE：換來源可能要重開編碼器、換擷取環：在途的那一張先編完
          wait_encode();
          worker.start([&] {
            apply_eye(1, spec[1], mode);
          });
          apply_eye(0, spec[0], mode);
          worker.wait();
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] source plan=" << plan_seen << " mode=" << dual_mode_name(mode)
                          << " left=device " << eye[0].device_index << (eye[0].imported ? " imported" : " -")
                          << " right=device " << eye[1].device_index << (eye[1].imported ? " imported" : " -");
        }
        const bool has_source = mode == DualMode::Sbs || mode == DualMode::Mono || mode == DualMode::Pair;
        const bool sources_ok = has_source && eye[0].imported && eye[1].imported;
        {
          SharedDual &shared = shared_dual();
          std::lock_guard lock(shared.mu);
          if (shared.plan == plan_seen) {
            shared.applied_plan = plan_seen;
            shared.applied_ok = sources_ok;
            // §REVIEW-1215 R006：apply_eye 失敗時 applied_ok=false 就不再變化，只有 plan 再變才會重試；
            // 以退避設定 republish，要求擷取端重發同一版來源（重 dup fds）讓失敗的 open／import 有機會恢復。
            const auto now = std::chrono::steady_clock::now();
            if (sources_ok || !has_source) {
              retry_failures = 0;
              retry_at = {};
            } else if (retry_at == std::chrono::steady_clock::time_point {}) {
              retry_at = now + std::chrono::milliseconds(250);
              retry_failures = 1;
            } else if (now >= retry_at) {
              const int shift = std::min(retry_failures, 4);
              retry_at = now + std::chrono::milliseconds(250 * (1 << shift));
              if (retry_failures < 5) {
                ++retry_failures;
              }
              shared.republish = true;
            }
          }
        }

        times = DualTimes {};
        bool failed = false;
        // 這張影像是照目前這一版來源擷取的、而且兩隻眼都有 slot 可讀，才轉換；否則兩隻眼都沿用上一張（或等待畫面）。
        // 兩眼一律同進退：不會一隻眼是新的、另一隻眼是舊的。
        const bool usable = vr != nullptr && vr->dual && vr->plan == plan_seen && sources_ok &&
                            vr->holds[vr->eye_hold[0]].active && vr->holds[vr->eye_hold[1]].active;
        if (usable) {
          bool ok[2] = {false, false};
          ConvertResult res[2];
          // §VR-DUAL-CONSIST：同一個迴圈決定這一幀要不要取樣，序號同時交給兩隻眼（同一幀一對，不再靠兩眼各自計時）。
          const int64_t consist_now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
          const uint64_t consist_regular = consist_sched.due(consist_now_ns);
          const bool consist_burst_on = consist_burst.active(consist_now_ns);
          // 開場窗口的序號放在高位，跟 2 秒排程的序號分開（兩眼同一個值才算一對）
          const uint64_t consist_seq = consist_regular ? consist_regular : (consist_burst_on ? (1ull << 62) + ++consist_burst_seq : 0);
          // §VR-DUAL-TILES：擷取端沒算位置（不該發生）就用正前方
          int org[2][2];
          for (int i = 0; i < 2; ++i) {
            org[i][0] = vr->have_tile_org ? vr->tile_org[i][0] : std::max(0, (tile_render_w - tile_w) / 2);
            org[i][1] = vr->have_tile_org ? vr->tile_org[i][1] : std::max(0, (tile_render_h - tile_h) / 2);
          }
          auto one = [&](int index) {
            const int hold = vr->eye_hold[index];
            ConvertResult converted;
            if (index == 1 && offload_active) {
              // §VR-ENC-OFFLOAD：上一張可能正在退回強卡、就地替轉換器接上 NVENC，用同一個鎖排開
              std::lock_guard conv_lock(offload_conv_mu);
              converted = tile_w > 0 ?
                            eye[index].enc.convert_slot_tiles(static_cast<int>(vr->holds[hold].slot), org[index][0], org[index][1], &last_crop[index], consist_seq) :
                            eye[index].enc.convert_slot(static_cast<int>(vr->holds[hold].slot), consist_seq);
            } else {
              converted = tile_w > 0 ?
                            eye[index].enc.convert_slot_tiles(static_cast<int>(vr->holds[hold].slot), org[index][0], org[index][1], &last_crop[index], consist_seq) :
                            eye[index].enc.convert_slot(static_cast<int>(vr->holds[hold].slot), consist_seq);
            }
            // 各有各的 slot 時，這隻眼讀完就還，不等另一張卡。
            if (!vr->shared_hold) {
              vr->release_hold(hold);
            }
            ok[index] = converted.ok;
            res[index] = converted;
            times.convert_ms[index] = converted.convert_ms;
            if (converted.ok && converted.luma >= 0 && converted.luma_max >= 0) {
              // §VR-COMPAT：雙卡（一卡一眼）同樣餵給黑畫面檢查，避免全黑串流仍判為 works
              ::vr::compat::note_frame_luma(converted.luma, converted.luma_max, converted.luma_full_range);
            }
            if (!converted.ok) {
              BOOST_LOG(error) << "[VIPLE-VR-DUAL] eye " << index << " convert failed: " << converted.error;
            }
          };
          worker.start([&] {
            one(1);
          });
          one(0);
          worker.wait();
          if (ok[0] && ok[1]) {
            ::vr::gpu_prio::inbox().note(::vr::gpu_prio::lane_e::convert_left, times.convert_ms[0]);  // §VR-GPU-PRIO-AUTO
            ::vr::gpu_prio::inbox().note(::vr::gpu_prio::lane_e::convert_right, times.convert_ms[1]);
            // §VR-DUAL-CONSIST：兩眼的縮圖帶同一個取樣序號才是同一幀的一對；一眼取樣失敗就跳過這一對。
            if (res[0].has_thumb && res[1].has_thumb && res[0].thumb_seq != 0 && res[0].thumb_seq == res[1].thumb_seq) {
              ::vr::compat::note_dual_thumbs(res[0].thumb, res[1].thumb, res[0].thumb_ms + res[1].thumb_ms, vr->tick, consist_regular != 0, consist_burst_on);
            }
            eye[0].has_picture = eye[1].has_picture = true;
            fresh = true;  // §VR-DUAL-PIPE：新的一張在後面那塊，encode_one 送出時兩眼一起換到前面
            std::memcpy(pic_org, org, sizeof(pic_org));
            if (tile_w > 0 && !logged_tile_scale && (last_crop[0].src_w != tile_render_w || last_crop[0].src_h != tile_render_h)) {
              // 遊戲交出的不是協商的算圖尺寸（自己又乘了算圖倍率）：裁切照比例換算，注視點那塊不再剛好 1:1
              logged_tile_scale = true;
              BOOST_LOG(warning) << "[VIPLE-VR-DUAL] tiles: the game renders " << last_crop[0].src_w << "x" << last_crop[0].src_h << " per eye, not the negotiated "
                                 << tile_render_w << "x" << tile_render_h << "; gaze tile scaled from a " << last_crop[0].w << "x" << last_crop[0].h << " crop";
            }
            frame_submit_ns = vr->t_submit_ns;
            frame_ready_ns = vr->t_ready_ns;
            frame_tick = vr->tick;
            times.pair_skew_ms = vr->pair_skew_ms;
          } else {
            // 只有一隻眼換成新畫面：這一幀不能送，讓上層重建。
            failed = true;
          }
        } else {
          // 沿用上一張：frame_tick 留著（存檔時仍是畫面上那一張的 tick），時間不計
          frame_submit_ns = 0;
          frame_ready_ns = 0;
        }
        if (vr != nullptr) {
          vr->release_all();
        }
        // Hold：沒有來源但留著最後一張。Pattern、匯入失敗、或編碼器剛重開還沒有畫面：等待畫面（純黑）。
        pattern = mode == DualMode::Pattern || (has_source && !sources_ok) || !eye[0].has_picture || !eye[1].has_picture;
        times.convert_wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return failed ? -1 : 0;
      }

      bool take_need_idr() {
        return need_idr_flag_.exchange(false);
      }

    private:
      std::atomic<bool> need_idr_flag_ {false};
    };

    class linux_vr_dual_session_t: public video::encode_session_t {
    public:
      explicit linux_vr_dual_session_t(std::unique_ptr<linux_vr_dual_device_t> device):
          device_(std::move(device)) {
        if (device_) {
          device_->enable_motion(0);
          device_->enable_motion(1);
#if defined(VIPLE_VR_DUAL_MV)
          NvencCuda *right_mv = (device_->offload_active && device_->offload_mv_weak) ? &device_->weak : &device_->eye[1].enc;
          motion_.emplace(*device_, MotionEye {&device_->eye[0].enc, MotionView::Whole}, MotionEye {right_mv, MotionView::Whole}, false);
#endif
          if (device_->offload_active) {
            BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] start: strong GPU " << device_->eye[0].device_index
                            << " converts+encodes left eye and converts right eye; second GPU " << device_->weak_device_index
                            << " copies right NV12 via " << vr::encode_offload::kMinStagingSlots << " staging slots and encodes it"
                            << (device_->offload_mv_weak ? " + estimates motion vectors" : "; motion vectors stay on the strong GPU");
          }
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] encode pipeline " << (device_->pipelined() ? "on" : "off")
                          << " (convert the next picture while both GPUs encode this one"
                          << (device_->test.pipeline ? "" : "; disabled by dual-test.conf pipeline=0") << ")";
        }
      }

      ~linux_vr_dual_session_t() override {
        // §VR-DUAL-PIPE：在途的那一張用到 device_ 與這個物件的成員：編完、送出才拆
        if (device_) {
          device_->wait_encode();
        }
      }

      int convert(img_t &img) override {
        if (!device_) {
          return -1;
        }
        return device_->convert(img);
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
        if (!device_ || frame_cnt <= 0 || !both_intra()) {
          return false;
        }
        intra_frames_ = static_cast<uint32_t>(frame_cnt);
        return true;
      }

      // §VR-RFI：兩隻眼都做得到才算（兩邊幀號相同、一起作廢）。真正作廢在 encode_one 編下一張之前
      bool vr_invalidate_refs(uint32_t first_lost) override {
        if (!device_) {
          return false;
        }
        // §VR-DUAL-PIPE：「最後編好的是哪一張」由編碼執行緒寫，在途那一張編完再算
        device_->wait_encode();
        if (!device_->eye[0].enc.can_invalidate_from(first_lost) || !device_->right_encoder().can_invalidate_from(first_lost)) {
          return false;
        }
        rfi_first_ = first_lost;
        return true;
      }

      // §VR-DUAL-MV：encode_run 在 convert 之前呼叫；值在 encode_one 抄進這一張的工作，編碼執行緒不讀這幾個成員
      void set_vr_mv_enc_div(int enc_div) override {
        mv_enc_div_ = enc_div;
      }

      void set_vr_mv_live_fps(int fps) override {
        mv_live_fps_ = fps;
      }

      void set_vr_mv_video_kbps(int kbps) override {
        mv_video_kbps_ = kbps;
      }

      // 兩隻眼各拿一半。有一邊沒改成，就把另一邊改回去，回報失敗（呼叫端不會記成已套用）。
      bool reconfigure_bitrate(int kbps) {
        if (!device_ || kbps <= 1 || !device_->eye[0].enc.is_open() || !device_->right_ready()) {
          return false;
        }
        // §VR-DUAL-PIPE：nvEncReconfigureEncoder 不跟編碼同時呼叫
        device_->wait_encode();
        NvencCuda &right_enc = device_->right_encoder();
        const uint32_t want[2] = {
          static_cast<uint32_t>(nvenc::dual_eye_kbps(kbps, true)),
          static_cast<uint32_t>(nvenc::dual_eye_kbps(kbps, false)),
        };
        const uint32_t before[2] = {device_->eye[0].kbps, device_->eye[1].kbps};
        if (!device_->eye[0].enc.reconfigure_bitrate(want[0])) {
          return false;
        }
        if (!right_enc.reconfigure_bitrate(want[1])) {
          if (!device_->eye[0].enc.reconfigure_bitrate(before[0])) {
            BOOST_LOG(error) << "[VIPLE-VR-DUAL] the two eyes are now at different bitrates (" << want[0] << " and " << before[1] << " kbps)";
            device_->eye[0].kbps = want[0];
          }
          return false;
        }
        device_->eye[0].kbps = want[0];
        device_->eye[1].kbps = want[1];
        return true;
      }

      int encode_one(
        int64_t frame_nr,
        safe::mail_raw_t::queue_t<video::packet_t> &packets,
        void *channel_data,
        std::optional<std::chrono::steady_clock::time_point> frame_timestamp,
        const video::vr_frame_meta_t *vr_meta
      ) {
        if (!device_ || !device_->eye[0].enc.is_open() || !device_->right_ready()) {
          return -1;
        }
        linux_vr_dual_device_t &dev = *device_;
        // §VR-ENC-OFFLOAD：上一張還在編的時候就先把這一張的右眼搬到弱卡後面那塊，搬運不再占用編碼的一格
        // （3400×3400：搬 4.1 ms＋編 7.7 ms，接著做時遊戲畫 108 張只送得出 84 張）。失敗留到輪到這一張時才處理
        linux_vr_dual_device_t::OffloadMove early_move;
        if (dev.fresh && !dev.pattern) {
          early_move = dev.move_right_eye(static_cast<uint64_t>(frame_nr), true);
        }
        // §VR-DUAL-PIPE：上一張還在編就等它編完、送出。每隻眼一次只編一張，封包順序與 NV12 交換都靠這個點
        const auto wait_t0 = std::chrono::steady_clock::now();
        dev.wait_encode();
        const double waited_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_t0).count();
        if (job_failed_.exchange(false)) {
          // 上一張在編碼執行緒上編壞了（log 已寫）：跟以前同步時一樣，下一次兩眼一起從 IDR 開始，並讓上層重建
          force_idr_ = true;
          return -1;
        }
        if (relax_tune_if_slow(frame_nr)) {
          force_idr_ = true;  // §VR-CUDA-TUNE：換了設定，兩眼一起從 IDR 開始
        }
        const DualTest &test = dev.test;
        if (test.idr_every > 0 && frame_nr > 0 && (frame_nr % test.idr_every) == 0) {
          force_idr_ = true;
        }
        if (test.intra_every > 0 && frame_nr > 0 && (frame_nr % test.intra_every) == 0 && both_intra()) {
          intra_frames_ = std::max<uint32_t>(dev.eye[0].enc.params().intra_refresh_cnt, 2);
        }
        const auto enc_start = std::chrono::steady_clock::now();
        // IDR 與 intra refresh 波兩隻眼用同一組旗標、同一個幀號。
        bool want_idr_now = force_idr_ || dev.take_need_idr();
        if (rfi_first_) {
          // §VR-RFI：兩隻眼這一張都改參考丟張之前那張。任一邊作廢失敗，兩邊一起用 IDR 當恢復點
          if (!want_idr_now) {
            for (int index = 0; index < 2; ++index) {
              NvencCuda &enc = index == 0 ? dev.eye[0].enc : dev.right_encoder();
              if (!enc.invalidate_from(*rfi_first_)) {
                BOOST_LOG(warning) << "[VIPLE-VR-RFI] f=" << frame_nr << " eye " << index << " invalidation failed ("
                                   << enc.last_error() << "), sending an IDR on both eyes";
                want_idr_now = true;
                break;
              }
            }
          }
          rfi_first_.reset();
        }
        // §VR-DUAL-PIPE：這一張要用到的東西在這裡抄一份交給編碼執行緒。convert 下一張時會改 dev.times／pattern／
        // pic_org／frame_*，vr_meta 指向 encode_run 的區域變數，packets 是呼叫端的參考
        auto job = std::make_shared<DualJob>();
        job->frame_nr = frame_nr;
        job->want_idr = want_idr_now;
        job->want_intra = intra_frames_;
        job->pattern = dev.pattern;
        job->mode = dev.mode;
        job->times = dev.times;
        job->times.pipe_wait_ms = waited_ms;
        job->frame_submit_ns = dev.frame_submit_ns;
        job->frame_ready_ns = dev.frame_ready_ns;
        job->frame_tick = dev.frame_tick;
        std::memcpy(job->pic_org, dev.pic_org, sizeof(job->pic_org));
        job->packets = packets;
        job->channel_data = channel_data;
        job->frame_timestamp = frame_timestamp;
        if (vr_meta) {
          job->vr_meta = *vr_meta;
        }
        job->enc_start = enc_start;
        // §HOST-STALL：主執行緒現在這張的 pending 抄一份給編碼執行緒，避免之後換下一張或讀到別條執行緒的空 pending
        job->stall = host_stall::copy_pending_for_worker(host_stall::current_encode);
        job->stall.log = host_stall::for_channel(channel_data);
        host_stall::current_encode.age_noted_by_worker = true;  // §VR-DUAL-AUTO：encode_run 不記，run_job 編完才記
        host_stall::current_encode.published = true;  // run_job 會在封包進佇列前用自己的複本發布，encode_run 不必事後補發
        // 每個 session 的第一張同步編：video.cpp 的編碼器探測是「while (!packets->peek()) encode(...)」，第一張非同步的話
        // 迴圈會多送一張，編好的那張留在全域的 video_packets 佇列裡
        job->async = dev.pipelined() && first_done_;
        first_done_ = true;
        job->fresh = dev.fresh && !dev.pattern;
        job->offload_move = std::move(early_move);
        job->hz = mv_live_fps_ > 0 ? mv_live_fps_ : static_cast<int>(dev.base.fps);
        job->mv_div = mv_enc_div_;
        job->mv_fps = mv_live_fps_ > 0 ? mv_live_fps_ : dev.vr_mv_fps;
        job->mv_video_kbps = mv_video_kbps_;
        // 剛轉好的那一張（後面那塊）兩眼一起換到前面；這次沒有新的一張（重編上一張、等待畫面）就沿用前面那塊
        if (dev.fresh) {
          dev.eye[0].enc.swap_nv12();
          dev.eye[1].enc.swap_nv12();
          if (dev.offload_active) {
            dev.weak.swap_nv12();  // 第二張卡那一塊也跟著換：先搬好的在後面那塊，換過來就能編
          }
          dev.fresh = false;
        }
        // 旗標在送出時就取走（以前是編好才清）；編壞時下一次 encode_one 回 -1 並補 IDR，跟以前一樣
        force_idr_ = false;
        intra_frames_ = 0;
        if (job->async) {
          // 封包在兩眼編完的當下由編碼執行緒送出，不等下一次 encode_one
          dev.enc_lane.start([this, job] {
            run_job(*job);
          });
          return 0;
        }
        run_job(*job);
        if (job_failed_.exchange(false)) {
          force_idr_ = true;
          return -1;
        }
        return 0;
      }

    private:
      /// §VR-DUAL-PIPE：encode_one 交給編碼執行緒的一張（全部是送出當下的值）
      struct DualJob: MotionInput {
        bool want_idr = false;
        uint32_t want_intra = 0;
        DualMode mode = DualMode::Pattern;
        DualTimes times;
        int64_t frame_submit_ns = 0;
        int64_t frame_ready_ns = 0;
        uint64_t frame_tick = 0;
        int pic_org[2][2] = {{0, 0}, {0, 0}};
        safe::mail_raw_t::queue_t<video::packet_t> packets;
        void *channel_data = nullptr;
        std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
        std::chrono::steady_clock::time_point enc_start;
        host_stall::encode_pending_t stall {};  ///< §HOST-STALL：encode_one 在呼叫端執行緒抄過來的這一張資料
        int hz = 0;  ///< §VR-CUDA-TUNE：目前的更新率（一幀的編碼預算）
        bool async = false;
        // §VR-ENC-OFFLOAD：這一張右眼走弱卡的各段時間；offload_failed 由右眼工作執行緒寫，enc_lane 等它結束才讀
        linux_vr_dual_device_t::OffloadMove offload_move;  ///< 送出前就先搬好的（沒有先搬時 done=false、failure=none）
        bool offload_used = false;
        bool offload_failed = false;
        int offload_fail_kind = 0;  ///< vr::encode_offload::failure_e
        std::string offload_error;
        double offload_copy_ms = -1;
        double offload_upload_ms = -1;
        double offload_weak_encode_ms = -1;
        double offload_mv_ms = -1;
        uint64_t offload_bytes = 0;
      };

      /// §VR-DUAL-PIPE：編一張、接起來、送出。管線開著時在 enc_lane 上跑（一次只有一張），否則在 encode_run 上。
      /// 不碰 force_idr_／intra_frames_／rfi_first_（那些只在 encode_run 上改）；失敗設 job_failed_。
      void run_job(DualJob &j) {
        linux_vr_dual_device_t &dev = *device_;
        const int64_t frame_nr = j.frame_nr;
        const bool want_idr = j.want_idr;
        const uint32_t want_intra = j.want_intra;
        const bool pattern = j.pattern;
        const auto enc_start = j.enc_start;
#if defined(VIPLE_VR_DUAL_MV)
        // 換來源時（apply_eye）也可能退回強卡，那條路碰不到 motion_：每張開始前對齊一次
        motion_->rebind_eye(1, MotionEye {(dev.offload_active && dev.offload_mv_weak) ? &dev.weak : &dev.eye[1].enc, MotionView::Whole});
        CudaMotion::Picture mv = motion_->begin(j);
#endif
        auto encode_strong_eye = [&](int index, bool force_idr, bool with_motion) -> EncodedFrame {
          linux_vr_dual_device_t::Eye &e = dev.eye[index];
          if (pattern && !e.enc.fill_nv12(static_cast<uint64_t>(frame_nr))) {
            EncodedFrame out;
            out.error = "fill_nv12 failed: " + e.enc.last_error();
            return out;
          }
#if defined(VIPLE_VR_DUAL_MV)
          if (with_motion) {
            return e.enc.encode_copied(static_cast<uint64_t>(frame_nr), force_idr, want_intra, [&, index] {
              motion_->launch(mv, index);
            });
          }
#endif
          return e.enc.encode_copied(static_cast<uint64_t>(frame_nr), force_idr, want_intra);
        };
        auto left_body = [&] {
          const auto t0 = std::chrono::steady_clock::now();
          dev.eye[0].out = encode_strong_eye(0, want_idr, true);
          j.times.encode_ms[0] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        };
        auto right_body = [&] {
          if (!dev.offload_active) {
            const auto t0 = std::chrono::steady_clock::now();
            dev.eye[1].out = encode_strong_eye(1, want_idr, true);
            j.times.encode_ms[1] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return;
          }
          const auto fail = [&](vr::encode_offload::failure_e kind, const std::string &why) {
            j.offload_failed = true;
            j.offload_fail_kind = static_cast<int>(kind);
            j.offload_error = why;
          };
          if (dev.offload_pending_failure != 0) {
            const auto kind = static_cast<vr::encode_offload::failure_e>(dev.offload_pending_failure);
            dev.offload_pending_failure = 0;
            fail(kind, std::string("previous frame: ") + vr::encode_offload::failure_name(kind));
            return;
          }
          if (pattern) {
            const auto t0 = std::chrono::steady_clock::now();
            if (!dev.weak.fill_nv12(static_cast<uint64_t>(frame_nr))) {
              fail(vr::encode_offload::failure_e::weak_encode, "fill_nv12 failed on second GPU: " + dev.weak.last_error());
              return;
            }
#if defined(VIPLE_VR_DUAL_MV)
            dev.eye[1].out = dev.weak.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra, [&] {
              motion_->launch(mv, 1);
            });
#else
            dev.eye[1].out = dev.weak.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra);
#endif
            j.times.encode_ms[1] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            j.offload_weak_encode_ms = j.times.encode_ms[1];
            if (!dev.eye[1].out.ok || dev.eye[1].out.bitstream.empty()) {
              fail(vr::encode_offload::failure_e::weak_encode, dev.eye[1].out.error.empty() ? "second GPU encode failed" : dev.eye[1].out.error);
              return;
            }
            if (vr::encode_offload::exceeded_timeout(j.offload_weak_encode_ms)) {
              fail(vr::encode_offload::failure_e::timeout, "second GPU pattern encode took " + std::to_string(j.offload_weak_encode_ms) + " ms");
              return;
            }
            j.offload_used = true;
            return;
          }
          ++dev.offload_frames;
          if (dev.offload_fail_after > 0 && dev.offload_frames == static_cast<uint64_t>(dev.offload_fail_after)) {
            BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] f=" << frame_nr << " development fault injection: encode_offload_fail_after="
                               << dev.offload_fail_after << " treats offload frame " << dev.offload_frames << " as a second-GPU failure";
            fail(vr::encode_offload::failure_e::weak_encode, "development fault injection (encode_offload_fail_after)");
            return;
          }
          linux_vr_dual_device_t::OffloadMove move = j.offload_move;
          if (!move.done && move.failure == vr::encode_offload::failure_e::none) {
            move = dev.move_right_eye(static_cast<uint64_t>(frame_nr), false);  // 第一張、重編上一張、或沒有兩塊 NV12
          }
          j.offload_copy_ms = move.copy_ms;
          j.offload_upload_ms = move.upload_ms;
          if (!move.done) {
            fail(move.failure, move.error);
            return;
          }
          const auto t0 = std::chrono::steady_clock::now();
#if defined(VIPLE_VR_DUAL_MV)
          dev.eye[1].out = dev.weak.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra, [&] {
            motion_->launch(mv, 1);
          });
#else
          dev.eye[1].out = dev.weak.encode_copied(static_cast<uint64_t>(frame_nr), want_idr, want_intra);
#endif
          j.times.encode_ms[1] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
          j.offload_weak_encode_ms = j.times.encode_ms[1];
          if (!dev.eye[1].out.ok || dev.eye[1].out.bitstream.empty()) {
            fail(vr::encode_offload::failure_e::weak_encode, dev.eye[1].out.error.empty() ? "second GPU encode failed" : dev.eye[1].out.error);
            return;
          }
          if (vr::encode_offload::exceeded_timeout(j.offload_weak_encode_ms)) {
            fail(vr::encode_offload::failure_e::timeout, "second GPU encode took " + std::to_string(j.offload_weak_encode_ms) + " ms");
            return;
          }
          j.offload_bytes = static_cast<uint64_t>(dev.offload_stage_width) * dev.offload_stage_rows * 2u;  // 去、回各一份
          j.offload_used = true;
        };
        dev.enc_right.start(right_body);
        left_body();
        dev.enc_right.wait();
#if defined(VIPLE_VR_DUAL_MV)
        bool mv_abandoned = false;
#endif
        // §VR-ENC-OFFLOAD：第二張卡任何一步失敗，這張當場改在強卡編右眼，兩眼一起用 IDR 接上，場次不中斷。
        if (j.offload_failed && dev.offload_active) {
          const std::string why = j.offload_error.empty() ? vr::encode_offload::failure_name(static_cast<vr::encode_offload::failure_e>(j.offload_fail_kind)) : j.offload_error;
          BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] f=" << frame_nr << " second GPU failed (" << why << "); switching the right eye back to the strong GPU with an IDR";
#if defined(VIPLE_VR_DUAL_MV)
          motion_->abandon(mv);
          mv_abandoned = true;
#endif
          EncoderRequest req = dev.base;
          req.cuda_device = dev.eye[1].device_index;
          req.bitrate_kbps = std::max<uint32_t>(dev.eye[1].kbps, 1);
          dev.offload_dead = true;
          ++dev.offload_fallback_count;
          bool promoted = false;
          {
            // 主執行緒可能正在轉或搬下一張：等它做完才收弱卡與中繼；之後它進來看到中繼沒了就不搬
            std::lock_guard conv_lock(dev.offload_conv_mu);
            dev.offload_ring.reset_encoder();
            dev.free_offload_host();
            dev.close_weak();
            dev.weak_device_index = -1;
            promoted = dev.eye[1].enc.promote_to_encoder(req);
            dev.offload_active = false;  // 接好才放：convert() 看到 true 會來等這個鎖
          }
          if (!promoted) {
            BOOST_LOG(error) << "[VIPLE-VR-OFFLOAD] promoting the right converter to an encoder failed: " << dev.eye[1].enc.last_error();
            job_failed_.store(true);
            return;
          }
#if defined(VIPLE_VR_DUAL_MV)
          motion_->rebind_eye(1, MotionEye {&dev.eye[1].enc, MotionView::Whole});
          {
            std::lock_guard conv_lock(dev.offload_conv_mu);
            enable_eye_motion(dev, MotionEye {&dev.eye[1].enc, MotionView::Whole}, 1, "offload-fallback");
          }
#endif
          dev.eye[1].tune_guard.reset();
          const auto t1 = std::chrono::steady_clock::now();
          if (pattern && !dev.eye[1].enc.fill_nv12(static_cast<uint64_t>(frame_nr))) {
            dev.eye[1].out = EncodedFrame {};
            dev.eye[1].out.error = "fill_nv12 failed: " + dev.eye[1].enc.last_error();
          } else {
            dev.eye[1].out = dev.eye[1].enc.encode_copied(static_cast<uint64_t>(frame_nr), true, want_intra);
          }
          j.times.encode_ms[1] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
          // 兩眼要同時是 IDR 才接得起來：左眼已經編好的那張丟掉，改用 IDR 再編一次
          const auto t0 = std::chrono::steady_clock::now();
          dev.eye[0].out = encode_strong_eye(0, true, false);
          j.times.encode_ms[0] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
          BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] f=" << frame_nr << " fallback frame encoded on strong GPU " << dev.eye[1].device_index
                          << " with IDR on both eyes";
        }
        EncodedFrame &left = dev.eye[0].out;
        EncodedFrame &right = dev.eye[1].out;
        // 任一邊失敗整幀算失敗：不送出；下一次 encode_one 回 -1、兩眼一起從 IDR 開始，並讓上層重建。
        if (!left.ok || !right.ok || left.bitstream.empty() || right.bitstream.empty()) {
          BOOST_LOG(error) << "[VIPLE-VR-DUAL] encode failed f=" << frame_nr
                           << " left=" << (left.ok ? "ok" : left.error)
                           << " right=" << (right.ok ? "ok" : right.error);
#if defined(VIPLE_VR_DUAL_MV)
          if (!mv_abandoned) {
            motion_->abandon(mv);
          }
#endif
          job_failed_.store(true);
          return;
        }
        const uint32_t pic[2] = {left.picture_type, right.picture_type};
        const size_t bytes[2] = {left.bitstream.size(), right.bitstream.size()};
        const bool idr_eye[2] = {want_idr || pic[0] == kPicTypeIdr, want_idr || pic[1] == kPicTypeIdr};
        // §VR-LINUX-QP：兩眼取較大（較差）的 QP——兩眼都夠好才算畫質飽和、停止加碼
        const int frame_qp = abr_signals::dual_frame_qp(left.avg_qp, right.avg_qp);
        // §VR-FOVEA-QP：給控制器的要扣掉周邊刻意加粗的量（每眼各扣各的，再取較大）；log 印編碼器回報的原值
        abr_signals::note_frame_qp(abr_signals::dual_frame_qp(left.gate_qp, right.gate_qp), idr_eye[0] || idr_eye[1]);
        nvenc::nvenc_encoded_frame joined_left;
        joined_left.data = std::move(left.bitstream);
        joined_left.frame_index = static_cast<uint64_t>(frame_nr);
        joined_left.idr = idr_eye[0];
        nvenc::nvenc_encoded_frame joined_right;
        joined_right.data = std::move(right.bitstream);
        joined_right.frame_index = static_cast<uint64_t>(frame_nr);
        joined_right.idr = idr_eye[1];
        nvenc::nvenc_encoded_frame joined = (dev.base.codec == VideoCodec::Av1) ?
                                              nvenc::join_dual_av1_frame(std::move(joined_left), joined_right) :
                                              nvenc::join_dual_frame(std::move(joined_left), joined_right);
        if (joined.data.empty()) {
          BOOST_LOG(error) << "[VIPLE-VR-DUAL] the two eyes disagree f=" << frame_nr
                           << " picture=" << pic[0] << "/" << pic[1] << " bytes=" << bytes[0] << "/" << bytes[1];
#if defined(VIPLE_VR_DUAL_MV)
          if (!mv_abandoned) {
            motion_->abandon(mv);
          }
#endif
          job_failed_.store(true);
          return;
        }
        const auto enc_end = std::chrono::steady_clock::now();
        const bool idr = joined.idr;

        DualTimes &t = j.times;
        if (!idr && !pattern) {
          // §VR-CUDA-TUNE：兩張卡各記各的。管線開著時轉換跟編碼同時做，只算編碼；沒開時是接著做的，兩段都算
          const EncodedFrame *const out[2] = {&left, &right};
          for (int i = 0; i < 2; ++i) {
            ::nvenc::cuda_tune::speed_guard_t &guard = i == 0 ? dev.eye[0].tune_guard : dev.right_tune_guard();
            guard.note(out[i]->process_ms + (dev.pipelined() ? 0.0 : t.convert_ms[i]), j.hz);
          }
        }
        t.encode_wall_ms = std::chrono::duration<double, std::milli>(enc_end - enc_start).count();
#if defined(_WIN32)
        // §VR-WIN-RUNTIME：frame_submit_ns／frame_ready_ns 是 runtime 的時鐘（QPC 換成的 ns），不是 steady_clock
        const int64_t done_ns = vr_ticks_to_runtime_ns(platf::vr_clock_ticks());
#else
        const int64_t done_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(enc_end.time_since_epoch()).count();
#endif
        // 只算新的一張：遊戲停住時重編上一張，拿舊的時間去減會變成 100、200…600 ms，看起來像主機卡住
        if (j.fresh && j.frame_submit_ns > 0) {
          t.submit_to_done_ms = static_cast<double>(done_ns - j.frame_submit_ns) / 1e6;
        }
        if (j.fresh && j.frame_ready_ns > 0) {
          t.ready_to_done_ms = static_cast<double>(done_ns - j.frame_ready_ns) / 1e6;
        }
        if (idr) {
          // §VR-AV1-IDR-QUALITY：帶平均 QP（兩眼較大的那個，沒有扣周邊加粗的平均）
          BOOST_LOG(info) << "[VIPLE-QLOG] f=" << frame_nr << " sz=" << joined.data.size() << " IDR"
                          << (frame_qp >= 0 ? " qp=" + std::to_string(frame_qp) : std::string());
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] f=" << frame_nr << " IDR on both eyes bytes=" << bytes[0] << "+" << bytes[1];
        } else if (want_intra > 0) {
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] f=" << frame_nr << " intra refresh wave starts on both eyes frames=" << want_intra
                          << " picture=" << pic[0] << "/" << pic[1];
        }
        note_times(frame_nr, t, pattern, bytes, j.mode, j.async, j, done_ns, enc_end);
        if (dev.dump_bin.is_open()) {
          // 存檔在量完時間之後才寫，不算進上面的數字。內容就是送出去的那一幀（含尾巴）。
          struct {
            uint32_t magic;
            uint32_t total;
            uint32_t left_len;
            uint8_t idr;
            uint8_t pic_left;
            uint8_t pic_right;
            uint8_t pattern;
            uint64_t frame_nr;
            uint64_t tick;
          } header {0x31464456u, static_cast<uint32_t>(joined.data.size()), static_cast<uint32_t>(bytes[0]), static_cast<uint8_t>(idr ? 1 : 0), static_cast<uint8_t>(pic[0]), static_cast<uint8_t>(pic[1]), static_cast<uint8_t>(pattern ? 1 : 0), static_cast<uint64_t>(frame_nr), j.frame_tick};
          dev.dump_bin.write(reinterpret_cast<const char *>(&header), sizeof(header));
          dev.dump_bin.write(reinterpret_cast<const char *>(joined.data.data()), static_cast<std::streamsize>(joined.data.size()));
          dev.dump_csv << frame_nr << ',' << j.frame_tick << ',' << joined.data.size() << ',' << bytes[0] << ',' << bytes[1] << ','
                       << (idr ? 1 : 0) << ',' << pic[0] << ',' << pic[1] << ',' << (pattern ? 1 : 0) << ',' << want_intra << ','
                       << t.convert_ms[0] << ',' << t.convert_ms[1] << ',' << t.convert_wall_ms << ','
                       << t.encode_ms[0] << ',' << t.encode_ms[1] << ',' << t.encode_wall_ms << ','
                       << t.pair_skew_ms << ',' << t.submit_to_done_ms << ',' << t.ready_to_done_ms << ','
                       << dev.eye[0].device_index << ',' << dev.right_device_index() << ',' << dual_mode_name(j.mode) << '\n';
        }

        auto packet = std::make_unique<video::packet_raw_generic>(std::move(joined.data), frame_nr, idr);
        packet->channel_data = j.channel_data;
        packet->frame_timestamp = j.frame_timestamp;
        packet->encode_start = enc_start;
        packet->encode_end = enc_end;
        if (j.vr_meta) {
          packet->vr_meta = *j.vr_meta;
        }
        if (dev.tile_w > 0) {
          stamp_gaze_tiles(packet->vr_meta, j.pic_org, pattern);  // §VR-DUAL-TILES
        }
#if defined(VIPLE_VR_DUAL_MV)
        if (j.vr_meta && !mv_abandoned) {
          motion_->attach(mv, packet->vr_meta);
        }
#endif
        // §HOST-STALL：這條路徑可能在編碼執行緒上跑；用 job 帶過來的複本在封包進佇列前發布
        host_stall::fill_packet_stage_times(*packet, j.stall);
        host_stall::publish_encode(j.stall, frame_nr, host_stall::to_ns(enc_start), host_stall::to_ns(enc_end));
        if (j.vr_meta) {
          // §VR-DUAL-AUTO：兩眼都編完的這一刻才是終點（管線開著時 encode() 早就回來了）
          ::vr::dualgpu_latency::note_encoded(j.vr_meta->echo_published_ns, (j.vr_meta->flags & VIPLE_VR_FF_ECHO_MATCHED) != 0,
                                              (j.vr_meta->flags & VIPLE_VR_FF_REPEATED) != 0,
                                              ::vr::clk::ticks_to_ns(platf::vr_clock_ticks(), platf::vr_clock_frequency()));
        }
        j.packets->raise(std::move(packet));
#if defined(VIPLE_VR_DUAL_MV)
        if (!mv_abandoned) {
          motion_->finish(mv, j);  // 影像已經送出，這裡才等 GPU、合併、壓縮
          j.offload_mv_ms = motion_->last_gpu_ms[1];
          if (dev.offload_active && dev.offload_mv_weak && mv.run && mv.launched[1] &&
              (!motion_->last_ok[1] || motion_->last_timeout[1])) {
            const auto kind = motion_->last_timeout[1] ? vr::encode_offload::failure_e::timeout : vr::encode_offload::failure_e::weak_motion;
            dev.offload_pending_failure = static_cast<int>(kind);
            BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] f=" << frame_nr << " second GPU motion estimate failed (" << vr::encode_offload::failure_name(kind)
                               << "); the right eye switches back to the strong GPU on the next frame";
          }
        }
#endif
        note_offload(j, t);
      }

      /// §VR-ENC-OFFLOAD：每 10 秒一行；只有真的走過 offload / 退回過才印。欄位是 p50/p95 毫秒。
      void note_offload(const DualJob &j, const DualTimes &t) {
        if (!device_ || (!device_->offload_requested && !device_->offload_active && !device_->offload_dead)) {
          return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!off_win_started_) {
          off_win_started_ = true;
          off_win_start_ = now;
        }
        if (j.offload_used || j.offload_failed) {
          ++off_frames_;
          if (j.offload_used) {
            off_conv_.add(t.convert_ms[1]);
            off_copy_.add(j.offload_copy_ms);
            off_upload_.add(j.offload_upload_ms);
            off_weak_.add(j.offload_weak_encode_ms);
            if (j.offload_mv_ms >= 0.0) {
              off_mv_.add(j.offload_mv_ms);
            }
            off_bytes_ += j.offload_bytes;
          }
        }
        const bool fallback_changed = off_logged_fallbacks_ != device_->offload_fallback_count;
        if (now - off_win_start_ < std::chrono::seconds(10) || (off_frames_ == 0 && !fallback_changed)) {
          return;
        }
        auto show = [](const vr::encode_offload::samples_t &s) {
          if (s.size() == 0) {
            return std::string("-");
          }
          char buf[48];
          std::snprintf(buf, sizeof(buf), "%.2f/%.2f", s.p50(), s.p95());
          return std::string(buf);
        };
        const double secs = std::max(0.001, std::chrono::duration<double>(now - off_win_start_).count());
        char moved[48];
        std::snprintf(moved, sizeof(moved), "%.3f", static_cast<double>(off_bytes_) / secs / 1e9);
        BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] 10s: frames=" << off_frames_
                        << " strong_convert_ms=" << show(off_conv_)
                        << " copy_to_staging_ms=" << show(off_copy_)
                        << " copy_to_weak_ms=" << show(off_upload_)
                        << " weak_encode_ms=" << show(off_weak_)
                        << " mv_ms=" << show(off_mv_)
                        << " p50/p95 moved_GB_s=" << moved
                        << " fallbacks=" << device_->offload_fallback_count
                        << " mv_card=" << (device_->offload_active ? (device_->offload_mv_weak ? "second" : "strong") : std::string("strong"));
        off_conv_.clear();
        off_copy_.clear();
        off_upload_.clear();
        off_weak_.clear();
        off_mv_.clear();
        off_frames_ = 0;
        off_bytes_ = 0;
        off_logged_fallbacks_ = device_->offload_fallback_count;
        off_win_start_ = now;
      }

      /// §VR-CUDA-TUNE：使用者的 NVENC 設定在哪張卡上持續編不完一幀，那隻眼就換到更快的一級（只退不升、不改成單顯卡）；
      /// 兩眼最多差一級，差太多時另一隻眼跟著退。在 wait_encode() 之後、編下一張之前呼叫。任一隻眼換了回 true（要 IDR）
      bool relax_tune_if_slow(int64_t frame_nr) {
        linux_vr_dual_device_t &dev = *device_;
        auto &eye = dev.eye;
        auto enc = [&](int i) -> NvencCuda & {
          return i == 0 ? eye[0].enc : dev.right_encoder();
        };
        auto guard = [&](int i) -> ::nvenc::cuda_tune::speed_guard_t & {
          return i == 0 ? eye[0].tune_guard : dev.right_tune_guard();
        };
        bool slow[2];
        for (int i = 0; i < 2; ++i) {
          slow[i] = guard(i).want(enc(i).tune_level(), enc(i).tune_last_level()) > enc(i).tune_level();
        }
        const auto levels = [&] {
          return std::array<int, 2> {enc(0).tune_level(), enc(1).tune_level()};
        };
        const auto lasts = [&] {
          return std::array<int, 2> {enc(0).tune_last_level(), enc(1).tune_last_level()};
        };
        if (!slow[0] && !slow[1] && ::nvenc::cuda_tune::pair_levels(levels(), levels(), lasts()) == levels()) {
          return false;
        }
        const std::string before = "L: " + tune_status(enc(0), guard(0)) + " | R: " + tune_status(enc(1), guard(1));
        bool changed = false;
        const auto relax = [&](int i, int to, const char *why) {
          if (enc(i).relax_tune(to)) {
            changed = true;
            BOOST_LOG(warning) << "[VIPLE-VR-ENCCFG] f=" << frame_nr << " eye " << i << ": " << why << " (" << before << "); stepped down to level "
                               << enc(i).tune_level() << " " << ::nvenc::cuda_tune::describe(enc(i).params().tune) << ", next frame is an IDR on both eyes";
          } else {
            BOOST_LOG(warning) << "[VIPLE-VR-ENCCFG] f=" << frame_nr << " eye " << i << ": " << why << " (" << before
                               << ") but the driver refused faster settings mid-session; keeping these, the next session starts faster";
          }
        };
        // 先換慢的那隻眼，再照實際換到的級數決定另一隻要不要跟：慢的那隻被驅動拒絕時，不白白降低另一隻的畫質
        for (int i = 0; i < 2; ++i) {
          if (slow[i]) {
            relax(i, guard(i).want(enc(i).tune_level(), enc(i).tune_last_level()), "encoding does not fit in one frame");
          }
        }
        const std::array<int, 2> now = levels();
        const std::array<int, 2> to = ::nvenc::cuda_tune::pair_levels(now, now, lasts());
        for (int i = 0; i < 2; ++i) {
          if (to[i] > now[i]) {
            relax(i, to[i], "staying within one level of the other eye");
          }
        }
        // 一隻眼換了設定，另一隻眼的時間也可能跟著變（共用同一張卡、等待互相影響）：兩邊都重新量
        guard(0).reset();
        guard(1).reset();
        return changed;
      }

      bool both_intra() const {
        // §VR-DUAL-AV1：雙卡 AV1 一律兩眼同步用 IDR 恢復，不跑部分刷新波
        if (!device_ || device_->base.codec == VideoCodec::Av1) {
          return false;
        }
        return device_->eye[0].enc.params().enable_intra_refresh && device_->right_encoder().params().enable_intra_refresh;
      }

      // 每 300 幀印一次這段期間的平均與最大值。
      void note_times(int64_t frame_nr, const DualTimes &t, bool pattern, const size_t bytes[2], DualMode mode, bool async,
                      const DualJob &j, int64_t done_ns, std::chrono::steady_clock::time_point now) {
        auto add = [](Acc &acc, double value) {
          if (value < 0) {
            return;
          }
          acc.sum += value;
          acc.max = std::max(acc.max, value);
          ++acc.n;
        };
        add(conv_[0], t.convert_ms[0]);
        add(conv_[1], t.convert_ms[1]);
        add(conv_wall_, t.convert_wall_ms);
        add(enc_[0], t.encode_ms[0]);
        add(enc_[1], t.encode_ms[1]);
        add(enc_wall_, t.encode_wall_ms);
        add(skew_, pattern ? -1 : t.pair_skew_ms);
        add(submit_, t.submit_to_done_ms);
        add(ready_, t.ready_to_done_ms);
        add(wait_, t.pipe_wait_ms);
        note_cadence(j, done_ns, now);
        bytes_[0] += bytes[0];
        bytes_[1] += bytes[1];
        ++frames_;
        if (frames_ != 1 && (frames_ % 300) != 0) {
          return;
        }
        auto show = [](const Acc &acc) {
          char text[48];
          if (acc.n == 0) {
            return std::string("-");
          }
          std::snprintf(text, sizeof(text), "%.2f/%.2f", acc.sum / static_cast<double>(acc.n), acc.max);
          return std::string(text);
        };
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] f=" << frame_nr << " mode=" << dual_mode_name(mode)
                        << " pattern=" << (pattern ? 1 : 0)
                        << " gpu=" << device_->eye[0].device_index << "/" << device_->right_device_index()
                        << " avg/max ms: convert L=" << show(conv_[0]) << " R=" << show(conv_[1]) << " both=" << show(conv_wall_)
                        << " encode L=" << show(enc_[0]) << " R=" << show(enc_[1]) << " both=" << show(enc_wall_)
                        << " pair_skew=" << show(skew_)
                        << " submit_to_done=" << show(submit_) << " ready_to_done=" << show(ready_)
                        << " pipe=" << (async ? 1 : 0) << " pipe_wait=" << show(wait_)  // §VR-DUAL-PIPE（放在 bytes 前，srvsum.py 的比對不變）
                        << " bytes L=" << bytes_[0] << " R=" << bytes_[1];
        if (frames_ > 1 && (tune_active(device_->eye[0].enc) || tune_active(device_->right_encoder()))) {
          BOOST_LOG(info) << "[VIPLE-VR-ENCCFG] f=" << frame_nr << " L: " << tune_status(device_->eye[0].enc, device_->eye[0].tune_guard)
                          << " | R: " << tune_status(device_->right_encoder(), device_->right_tune_guard());
        }
        conv_[0] = conv_[1] = conv_wall_ = enc_[0] = enc_[1] = enc_wall_ = skew_ = submit_ = ready_ = wait_ = Acc {};
        bytes_[0] = bytes_[1] = 0;
      }

      /// §VR-ARRIVAL-JITTER：雙顯卡主機出幀節奏與相位抖動，每 10 秒印一行（不改行為）。
      void note_cadence(const DualJob &j, int64_t done_ns, std::chrono::steady_clock::time_point now) {
        // j.fresh 排除逾時重編（convert 沒跑、還留著上一幀的時間戳），避免製造假的 0 µs 間隔
        if (j.fresh && !j.pattern && j.frame_submit_ns > 0 && j.frame_ready_ns > 0 && done_ns > 0 && j.hz > 0) {
          // 動態半速（§VR-RATE-AUTO）時 j.hz 是分頻前的更新率，j.mv_div 帶有分頻係數
          const int stream_div = std::max(1, j.mv_div);
          const int stream_hz = std::max(1, j.hz / stream_div);
          const int64_t period_ns = (1'000'000'000LL * static_cast<int64_t>(stream_div)) / static_cast<int64_t>(j.hz);
          cadence_.push(j.frame_submit_ns, j.frame_ready_ns, done_ns, period_ns);
          cadence_hz_ = stream_hz;
        }
        if (!cadence_win_started_) {
          cadence_win_started_ = true;
          cadence_win_start_ = now;
          return;
        }
        if (now - cadence_win_start_ < std::chrono::seconds(10)) {
          return;
        }
        const auto s = cadence_.take_summary();
        cadence_win_start_ = now;
        if (s.n == 0) {
          return;
        }
        char phase_text[64];
        std::snprintf(phase_text, sizeof(phase_text), "submit=%.2f ready=%.2f done=%.2f",
                      s.phase_r_submit, s.phase_r_ready, s.phase_r_done);
        BOOST_LOG(info) << "[VIPLE-VR-DUAL-CADENCE] 10s: n=" << s.n << " hz=" << cadence_hz_
                        << " | interval us p50/p95/max: submit=" << s.interval_submit.p50_us << "/" << s.interval_submit.p95_us << "/" << s.interval_submit.max_us
                        << " ready=" << s.interval_ready.p50_us << "/" << s.interval_ready.p95_us << "/" << s.interval_ready.max_us
                        << " done=" << s.interval_done.p50_us << "/" << s.interval_done.p95_us << "/" << s.interval_done.max_us
                        << " | phaseR " << phase_text
                        << " | submit->ready us p50/p95/max=" << s.submit_to_ready.p50_us << "/" << s.submit_to_ready.p95_us << "/" << s.submit_to_ready.max_us
                        << " ready->done=" << s.ready_to_done.p50_us << "/" << s.ready_to_done.p95_us << "/" << s.ready_to_done.max_us
                        << " | gaps=" << s.gaps << " gapMax=" << s.gap_max_us << " us"
                        << (s.capped ? " capped=1" : "");
      }

      struct Acc {
        double sum = 0;
        double max = 0;
        uint64_t n = 0;
      };

      // §VR-ENC-OFFLOAD：10 秒一行的統計（只在 run_job／enc_lane 這一條上用，一次一張）
      vr::encode_offload::samples_t off_conv_, off_copy_, off_upload_, off_weak_, off_mv_;
      uint64_t off_frames_ = 0;
      uint64_t off_bytes_ = 0;
      int off_logged_fallbacks_ = 0;
      std::chrono::steady_clock::time_point off_win_start_ {};
      bool off_win_started_ = false;
      std::unique_ptr<linux_vr_dual_device_t> device_;
      bool force_idr_ = false;
      uint32_t intra_frames_ = 0;
      std::optional<uint64_t> rfi_first_;  ///< §VR-RFI：下一張編碼前要從這一張開始作廢參考
      std::atomic<bool> job_failed_ {false};  ///< §VR-DUAL-PIPE：編碼執行緒上那一張編壞了，下一次 encode_one 回 -1
      int mv_enc_div_ = 1;  ///< §VR-DUAL-MV：encode_run 寫、encode_one 抄進 DualJob（同一條執行緒）
      int mv_live_fps_ = 0;
      int mv_video_kbps_ = 0;
#if defined(VIPLE_VR_DUAL_MV)
      std::optional<CudaMotion> motion_;  ///< §VR-DUAL-MV：有 device_ 就有；只在 run_job 裡用
#endif
      bool first_done_ = false;  ///< §VR-DUAL-PIPE：已經送出過一張（之後才交給編碼執行緒）
      uint64_t frames_ = 0;  // 以下只在 run_job 裡用（一次只有一張，不需要鎖）
      Acc conv_[2], conv_wall_, enc_[2], enc_wall_, skew_, submit_, ready_, wait_;
      uint64_t bytes_[2] {};
      ::vr::dual_cadence::accumulator_t cadence_;
      std::chrono::steady_clock::time_point cadence_win_start_ {};
      bool cadence_win_started_ = false;
      int cadence_hz_ = 0;
    };

    class display_linux_vr_t: public display_t {
    public:
      explicit display_linux_vr_t(const video::config_t &config) {
        dual_test_ = read_dual_test();
        dual_ = config.vrDualEye || dual_test_.force;
        if (dual_test_.present) {
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] test file dual-test.conf is in effect: force=" << (dual_test_.force ? 1 : 0)
                             << " dump=" << (dual_test_.dump.empty() ? "-" : dual_test_.dump)
                             << " idr_every=" << dual_test_.idr_every << " intra_every=" << dual_test_.intra_every
                             << (dual_test_.force && !config.vrDualEye ? " (the client did not ask for two pictures per frame and cannot decode this)" : "");
        }
        if (dual_) {
          // 新的 display 會開新的擷取 socket：上一個 display 留下的來源全部作廢。
          SharedDual &shared = shared_dual();
          std::lock_guard lock(shared.mu);
          for (DualEyeSource &eye : shared.eye) {
            close_fds(eye.fds);
            eye = DualEyeSource {};
          }
          shared.mode = DualMode::Pattern;
          ++shared.plan;
          shared.applied_ok = false;
          shared.republish = false;
          dual_plan_ = shared.plan;
        }
        if (config.vrTileW > 0 && config.vrTileH > 0 &&
            ::vr::dual_tiles::packed_splits_into_eyes(config.width, config.height, config.vrTileW, config.vrTileH)) {
          // 分塊（協商結果，rtsp.cpp 帶進來）：一卡一眼是 §VR-DUAL-TILES、單一編碼器是 §VR-SINGLE-TILES
          tile_w_ = config.vrTileW;
          tile_h_ = config.vrTileH;
          tile_render_w_ = config.vrTileRenderW;
          tile_render_h_ = config.vrTileRenderH;
          tile_gaze_ = config.vrTileGaze;
          std::memcpy(fov_tan_, config.vrFovTan, sizeof(fov_tan_));
          if (dual_) {
            BOOST_LOG(info) << "[VIPLE-VR-DUAL] foveation tiles: " << tile_w_ << "x" << tile_h_ << " per tile, each eye encodes "
                            << tile_w_ << "x" << tile_h_ * 2 << " (render " << tile_render_w_ << "x" << tile_render_h_ << ", gaze="
                            << (tile_gaze_ ? 1 : 0) << ")";
          } else {
            BOOST_LOG(info) << "[VIPLE-VR-FOVEA] single encoder tiles: " << tile_w_ << "x" << tile_h_ << " per tile, encodes "
                            << config.width << "x" << config.height << " (full views on top, gaze tiles below; render " << tile_render_w_ << "x"
                            << tile_render_h_ << " per eye, gaze=" << (tile_gaze_ ? 1 : 0) << ")";
          }
        } else if (config.vrTileW > 0) {
          BOOST_LOG(error) << (dual_ ? "[VIPLE-VR-DUAL]" : "[VIPLE-VR-FOVEA]") << " foveation tiles " << config.vrTileW << "x" << config.vrTileH
                           << " do not match the packed size " << config.width << "x" << config.height << "; sending whole pictures";
        }
        width = config.width;
        height = config.height;
        logical_width = config.width;
        logical_height = config.height;
        env_width = config.width;
        env_height = config.height;
        env_logical_width = config.width;
        env_logical_height = config.height;
        fps_ = std::max(config.framerate, 1);
#if defined(_WIN32)
        // §VR-WIN-AV1／§VR-DUAL-AV1：Windows runtime 路徑協商成 AV1（單卡與雙卡皆在協商時確認過實際編碼卡支援）
        av1_ = config.videoFormat == 2;
#endif
      }

      ~display_linux_vr_t() override {
        if (server_) {
          server_->stop();
        }
        // §VR-DUALGPU B5：擷取停了（串流斷線、重建編碼器）不算「第二條擷取連線沒有幀」；下一個 display 收到幀才重新計時
        reset_capture_frames();
        for (DualConn &conn : dual_conn_) {
          close_fds(conn.fds);
        }
      }

      capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *) override {
        // §VR-CAP-RETRY：不管從哪裡返回，都讓還在重試開編碼器的編碼執行緒知道擷取停了
        struct capture_end_notice_t {
          display_linux_vr_t *self;

          ~capture_end_notice_t() {
            ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::unknown), std::memory_order_relaxed);
            self->health_reset("capture-exit");  // §VR-RUNTIME-HEALTH：不留著這一場的旗標
            self->note_capture_ended();
          }
        } capture_end_notice {this};
        ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
        capture_started_.store(true);
        health_start();
#if defined(_WIN32)
        // §VR-GPU-PRIO-AUTO：擷取期間行程的 GPU 優先權，離開時還原
        platf::gpu_prio::capture_scope prio {dual_ ? platf::gpu_prio::path_e::runtime_dual : platf::gpu_prio::path_e::runtime_single,
                                             std::to_string(width) + "x" + std::to_string(height) + "@" + std::to_string(fps_) + (av1_ ? " av1" : "")};
#endif
        if (!server_) {
          server_ = std::make_shared<CaptureServer>();
          CaptureServer::Options options;
          // vr_linux_capture_socket：測試用的 server 聽自己的路徑，不和常駐的 server 搶預設路徑（空＝預設）
          options.socket_path = config::vr.linux_capture_socket;
          // §VR-IPC：Steam 容器裡的遊戲看不到上面的路徑，同一套 VXR1 另外聽 abstract 名稱（runtime 從控制 socket 拿到這個名稱）
          options.abstract_name = ipc_capture_name();
          if (!server_->start(options)) {
#if !defined(_WIN32)
            // §VR-CAP-RETRY：擷取 socket 一次建不起來（例：server 比登入工作階段早起來，/run/user/<uid> 還沒建好）就結束整場
            // 太嚴苛。有限次退避重試；等待切成 50 ms 一片，每片看兩個收場訊號：串流收場（push 回 false，擷取執行緒唯一
            // 看得到的訊號）與 VR 場次結束（ipc_disarm／下一場 ipc_arm 推進的場次世代號，條件變數會立刻叫醒）。
            const uint64_t session_epoch = ipc_session_epoch();
            uint32_t failures = 0;
            bool started = false;
            while (!started && viple_vr::dual_capture_socket_retry_should_continue(++failures)) {
              const uint64_t delay_ms = viple_vr::dual_capture_socket_retry_delay_ms(failures);
              BOOST_LOG(warning) << "[VIPLE-VR-LINUX] capture socket failed: " << server_->last_error() << "; retrying in " << delay_ms
                                 << " ms (attempt " << failures << '/' << viple_vr::kDualCaptureSocketMaxAttempts << ")";
              const char *ended = wait_retry_or_end(session_epoch, delay_ms, &push);
              if (ended != nullptr) {
                BOOST_LOG(warning) << "[VIPLE-VR-LINUX] " << ended << " while retrying the capture socket; giving up";
                return capture_e::ok;
              }
              started = server_->start(options);
            }
            if (!started) {
              BOOST_LOG(error) << "[VIPLE-VR-LINUX] capture socket failed: " << server_->last_error() << " (" << failures
                               << " attempts); ending capture";
              return capture_e::error;
            }
            BOOST_LOG(info) << "[VIPLE-VR-LINUX] capture socket ready after " << failures << " failed attempt(s)";
#else
            BOOST_LOG(error) << "[VIPLE-VR-LINUX] capture socket failed: " << server_->last_error();
            return capture_e::error;
#endif
          }
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] capture listening " << server_->socket_path()
                          << " encode=" << width << "x" << height;
        }

        while (true) {
          health_tick();
#if defined(_WIN32)
          prio.tick();
#endif
          if (dual_) {
            // §VR-DUAL-EYE：來源換卡由編碼端就地處理，這裡不 reinit（reinit 會拆掉擷取 socket）
            dual_tick();
            CaptureServer::Event event;
            if (!server_->wait_event(event, 20ms)) {
              if (!push_pattern_if_idle(push, pull)) {
                return capture_e::ok;
              }
              continue;
            }
            dual_pushed_ = false;
            if (!dual_event(event, push, pull)) {
              return capture_e::ok;
            }
            // 這個事件沒有推出影像（用不到的連線的幀、還在等伴的幀、連線來去）。這類事件一直來的時候 wait_event
            // 不會逾時，上面「沒有來源就照幀率送」那個分支輪不到，串流只剩上層每 100 ms 的重送，新的來源版本也
            // 遲遲送不到編碼端。這裡補一次；有來源在用時它什麼都不做，沒有來源時自己照幀率節流。
            if (!dual_pushed_ && !push_pattern_if_idle(push, pull)) {
              return capture_e::ok;
            }
            continue;
          }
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
          // 沒有協商 dual 的場次只編一張影像：兩眼分開的擷取（左右眼各一條連線、各在自己的卡上）只用得到一條。
          // 右眼那條不匯入，它的幀直接還（擷取端要兩邊都還才會重用 slot）。只有一條連線時這幾行都不會成立。
          if (event.kind == CaptureServer::Kind::Ring && role_of(event.ring) == ConnRole::Right) {
            close_fds(event.fds);
            if (!logged_right_) {
              logged_right_ = true;
              BOOST_LOG(warning) << "[VIPLE-VR-LINUX] a right-eye-only capture connected but this session sends one picture per frame; ignoring it";
            }
            if (event.conn != primary_conn_) {
              continue;
            }
            // 我們正在用的那條連線改送右眼：當成它斷了
            event.kind = CaptureServer::Kind::Disconnected;
          }
          if (event.kind == CaptureServer::Kind::Ring) {
            primary_conn_ = event.conn;
          } else if (event.conn != primary_conn_) {
            if (event.kind == CaptureServer::Kind::Frame) {
              // §REVIEW-1215 R006：帶事件自己的 ring_id，環已換掉時不誤 ack 新環
              server_->release(event.conn, event.ring_id, event.frame.epoch, event.frame.slot);
            }
            continue;
          }
          if (event.kind == CaptureServer::Kind::Disconnected) {
            primary_conn_ = -1;
            BOOST_LOG(info) << "[VIPLE-VR-LINUX] capture disconnected";
            health_reset("no-frame-source");
            ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
            std::lock_guard lock(shared_ring().mu);
            close_fds(shared_ring().fds);
            shared_ring().pending = false;
            shared_ring().slots_live = false;
            ++shared_ring().generation;
            continue;
          }
          if (event.kind == CaptureServer::Kind::Ring) {
            health_reset("new-generation");
            const capture_e status = on_ring(event);
            if (status == capture_e::reinit) {
              return status;
            }
            continue;
          }
          if (event.kind == CaptureServer::Kind::Frame) {
            if (!on_frame(event.conn, event.ring_id, event.frame, push, pull)) {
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
#if defined(_WIN32)
          // §VR-WIN-AV1／§VR-DUAL-AV1：Windows 的 runtime 路徑只在協商時確認過實際編碼卡有 AV1 NVENC 才會建這個 display；
          // 實際那張卡（擷取環的 UUID）沒有 AV1 時由 NvencCuda::open／on_ring／dual_event 擋下
          return true;
#else
          return false;
#endif
        }
        return name.find("h264") != std::string_view::npos || name.find("hevc") != std::string_view::npos || name.find("h265") != std::string_view::npos;
      }

      bool is_event_driven() override {
        return true;
      }

      bool dual() const {
        return dual_;
      }

      // §VR-DUAL-EYE：兩個編碼器，各是單眼尺寸、碼率各半。一開始開在目前來源所在的卡；還沒有來源時
      // 左眼開第 0 張、右眼開第 1 張（只有一張卡就都開在同一張）。之後來源在哪張卡，編碼器就地搬過去。
      // §VR-CAP-RETRY：Linux 上兩眼編碼器開一次失敗不再直接結束串流（上一個場次的 NVENC session 可能還沒拆完），
      // 在 VR 場次中有限次退避重試。等待在編碼執行緒上：串流收場的訊號在 video.cpp，這裡拿不到，
      // 只能靠場次世代號（ipc_disarm／下一場 ipc_arm）與擷取執行緒結束（capture() 返回）叫醒，所以總等待壓在約 1.75 秒。
      // 不在場次中（編碼器探測）照舊只開一次。「在場次中」看擷取有沒有在跑，不能只看 ipc 有沒有 arm：實際的場次裡編碼器比
      // ARM 早開好（12-16 兩台主機的 log：早 0.2～2.4 秒），只看 arm 的話開場這一次從來不會重試。
      // §DUAL-RULES（2026-12-17）：Windows 也重試。重試用完、而且是第二張卡那一個開不起來時，不再讓整場串流停掉：兩個編碼器都開在
      // 第一張卡，並通知編排器結束遊戲、改一張卡重開（重開之後兩眼的畫面本來就都在第一張卡上）。這中間遊戲還照兩張卡畫，
      // 右眼的擷取環在第二張卡，編不了：頭盔停在上一張或等待畫面，直到重開。
      std::unique_ptr<linux_vr_dual_device_t> open_dual_device(const video::config_t &config) {
        if (width <= 0 || height <= 0 || (width % 4) != 0 || (height % 2) != 0) {
          BOOST_LOG(error) << "[VIPLE-VR-DUAL] packed size " << width << "x" << height << " cannot be split into two even-sized eyes";
          return nullptr;
        }
        // 已經知道第二張卡開不起來（這一場稍早試過）：直接都開在第一張卡，不要每次重建都再等一輪重試
        const bool second_gpu_bad = dual_encoder_failure(nullptr);
        // 0＝開始時還沒 arm：等待期間不看場次有沒有收（接著的 arm 會改世代號，不是收場），只看擷取有沒有停
        uint64_t session_epoch = 0;
        if (ipc_armed()) {
#if !defined(_WIN32)
          session_epoch = ipc_session_epoch();
#else
          session_epoch = 1;  // Windows 的 ipc 沒有場次世代號，等待期間直接看 ipc_armed()
#endif
        }
        uint32_t failures = 0;
        for (;;) {
          std::unique_ptr<linux_vr_dual_device_t> device;
          if (forced_open_failures_ < dual_test_.fail_open) {
            ++forced_open_failures_;
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] dual-test.conf fail_open: treating encoder open " << forced_open_failures_ << '/'
                               << dual_test_.fail_open << " as failed";
            open_failed_eye_ = gpu_of_eye(1, g_eyes_swapped.load());  // 假裝的一律算第二張卡那一個，才驗得到改一張卡重開
            open_failed_device_ = -1;
          } else {
            device = open_dual_device_once(config, second_gpu_bad);
          }
          if (device) {
            if (failures > 0) {
              BOOST_LOG(info) << "[VIPLE-VR-DUAL] two encoders ready after " << (failures + 1) << " attempts";
            }
            if (av1_) {
              for (const auto &eye : device->eye) {
                ::vr::dualgpu::dual_av1_failures().mark_ok(eye.device_index);  // §REVIEW-1223 R5-4：連續失敗的次數從頭算
              }
            }
            return device;
          }
          failures++;
          if (session_epoch == 0 && !wait_capture_started()) {
            return nullptr;
          }
          if (!viple_vr::dual_capture_open_retry_should_continue(failures)) {
            // 先保留這次失敗的眼睛與裝置：下面的 open_dual_device_once(config, true) 會重設兩個成員
            const int failed_eye = open_failed_eye_ < 0 ? -1 : gpu_of_eye(open_failed_eye_, g_eyes_swapped.load());  // 第幾張卡，不是哪一眼
            const int failed_device = open_failed_device_;
            if (av1_ && failed_eye == 1 && failed_device >= 0) {
              // §VR-DUAL-AV1：第二張卡的 AV1 編碼器開不起來，記在獨立的雙卡失敗紀錄（不動單卡 av1_support 快取），
              // 讓下次啟動退回 HEVC 雙卡；這一場照 HEVC 既有流程改兩眼都在第一張卡，不讓整場沒畫面
              // §REVIEW-1223 R5-4：不是整次執行都停用，冷卻之後的下一場再試（dual_av1_failure_log_t）
              using av1_log_t = ::vr::dualgpu::dual_av1_failure_log_t;
              const auto verdict = ::vr::dualgpu::dual_av1_failures().mark_failed(failed_device);
              BOOST_LOG(warning) << "[VIPLE-VR-DUAL] AV1 dual encoder open failed on second GPU (device " << failed_device << ", failure "
                                 << verdict.failures << '/' << av1_log_t::k_max_failures << "); "
                                 << (verdict.disabled ? std::string("dual-GPU AV1 stays off until the server restarts") :
                                                        "dual-GPU sessions use HEVC for " + std::to_string(av1_log_t::k_cooldown.count()) + " minutes, then AV1 is tried again")
                                 << ". Trying both eyes on the first GPU";
            }
            BOOST_LOG(error) << "[VIPLE-VR-DUAL] could not open the two encoders after " << failures << " attempts; trying both on the first GPU";
            device = open_dual_device_once(config, true);
            if (!device) {
              BOOST_LOG(error) << "[VIPLE-VR-DUAL] the first GPU cannot open both encoders either; ending this stream";
              return nullptr;
            }
            if (failed_eye != 1) {
              // 開不起來的是第一張卡那一個，現在又好了（編碼器暫時被占用）：不是第二張卡的錯，不記、不重開。
              // 右眼等擷取環來了照常搬去第二張卡（apply_eye）
              BOOST_LOG(warning) << "[VIPLE-VR-DUAL] the encoder on the first GPU works again; keeping two GPUs";
              return device;
            }
            std::lock_guard lock(g_encoder_failure_mu);
            g_encoder_failure = "the encoder on the second GPU could not be opened after " + std::to_string(failures) + " attempts";
            if (forced_open_failures_ > 0) {
              g_encoder_failure += " (development fault injection: dual-test.conf fail_open)";  // 這一句讓相容紀錄不記（failure_injected）
            }
            if (av1_) {
              g_encoder_failure += ::vr::compat::kDualAv1Only;  // 只有 AV1 開不起來：不可以讓這款遊戲之後連 HEVC 雙卡都不用
            }
            return device;
          }
          const uint64_t delay_ms = viple_vr::dual_capture_open_retry_delay_ms(failures);
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] opening the two encoders failed (attempt " << failures << '/' << viple_vr::kDualCaptureOpenMaxAttempts
                             << "); retrying in " << delay_ms << " ms";
          const auto wait_started = std::chrono::steady_clock::now();
          const char *ended = wait_retry_or_end(session_epoch, delay_ms, nullptr);
          if (ended != nullptr) {
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] " << ended << " while retrying the encoders (after "
                               << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wait_started).count()
                               << " ms); giving up";
            return nullptr;
          }
        }
      }

      // capture() 開始跑了沒。真的串流裡，編碼執行緒一拿到 display 就開編碼器，擷取執行緒還在配影像、晚一點才進 capture()；
      // 第一次失敗剛好落在這段空檔時不可以當成編碼器探測而整場停掉，所以沒開始就等一下再看。探測失敗時最多多花這 200 ms
      bool wait_capture_started() {
        for (int i = 0; i < 20 && !capture_started_.load(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return capture_started_.load();
      }

      // §VR-CAP-RETRY：重試之間的等待。等 delay_ms，切成 kRetryWaitSliceMs 一片；回傳收場原因（nullptr＝等滿了，可以再試）。
      // session_epoch＝0 時不看場次（還沒 arm）。
      //   - VR 場次結束：Linux 是 ipc 的場次世代號變了（條件變數，disarm 時立刻叫醒）；Windows 每片看一次 ipc_armed()；
      //   - 擷取執行緒結束：capture() 返回時設的旗標（每片檢查一次）；
      //   - 串流收場：只有擷取執行緒自己看得到（push(nullptr, false) 回 false），所以只在傳了 push 時檢查。
      const char *wait_retry_or_end(uint64_t session_epoch, uint64_t delay_ms, const push_captured_image_cb_t *push) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
        for (;;) {
          if (capture_ended_.load()) {
            return "capture stopped";
          }
          if (push != nullptr && !(*push)(nullptr, false)) {
            return "stream ended";
          }
          const auto now = std::chrono::steady_clock::now();
          if (now >= deadline) {
            return nullptr;
          }
          const auto slice = std::min<std::chrono::steady_clock::duration>(deadline - now, std::chrono::milliseconds(viple_vr::kRetryWaitSliceMs));
          if (session_epoch == 0) {
            std::this_thread::sleep_for(slice);
            continue;
          }
#if !defined(_WIN32)
          if (ipc_wait_session_change(session_epoch, std::chrono::duration_cast<std::chrono::milliseconds>(slice) + std::chrono::milliseconds(1))) {
            return "VR session ended";
          }
#else
          std::this_thread::sleep_for(slice);
          if (!ipc_armed()) {
            return "VR session ended";
          }
#endif
        }
      }

      // capture() 返回（任何原因）時通知還在重試開編碼器的編碼執行緒（它每 50 ms 看一次）
      void note_capture_ended() {
        capture_ended_.store(true);
      }

      // both_on_first：右眼也開在左眼那張卡（第二張卡的編碼器開不起來時的退路）
      std::unique_ptr<linux_vr_dual_device_t> open_dual_device_once(const video::config_t &config, bool both_on_first = false) {
        open_failed_eye_ = -1;
        open_failed_device_ = -1;
        auto device = std::make_unique<linux_vr_dual_device_t>();
        device->test = dual_test_;
        device->ptx = ptx_beside_executable();
        // §VR-DUAL-TILES：每眼 width/2 × height＝tile_w × 2·tile_h（建構時已核對過）
        device->tile_w = tile_w_;
        device->tile_h = tile_h_;
        device->tile_render_w = tile_render_w_;
        device->tile_render_h = tile_render_h_;
        for (int i = 0; i < 2; ++i) {
          device->pic_org[i][0] = std::max(0, (tile_render_w_ - tile_w_) / 2);
          device->pic_org[i][1] = std::max(0, (tile_render_h_ - tile_h_) / 2);
        }
        EncoderRequest &request = device->base;
        request.width = static_cast<uint32_t>(width / 2);
        request.height = static_cast<uint32_t>(height);
        request.fps = static_cast<uint32_t>(std::max(config.framerate, 1));
        request.vr_intra_refresh = config.vrProfile != 0 && config.enableIntraRefresh != 0;
        request.intra_refresh_cnt = static_cast<uint32_t>(std::max(config.vrIntraRefreshFrames, 0));
        request.intra_refresh_period = static_cast<uint32_t>(std::max(config.vrIntraRefreshPeriodFrames, 0));
        request.max_ref_frames = config.vrProfile != 0 ? kVrRefFrames : 0u;  // §VR-RFI
        request.pixel = PixelInput::Nv12;
        request.source_bgr = false;
        // §VR-COLOR-RANGE：照 client 要求的範圍（跟 Windows host 的 VR 一樣看 encoderCscMode 的 bit 0）
        request.full_range = (config.encoderCscMode & 0x1) != 0;
#if defined(_WIN32)
        if (av1_) {
          request.codec = VideoCodec::Av1;  // §VR-DUAL-AV1
        }
#endif
        set_periph_qp(request, config);
        request.tune = ::nvenc::cuda_tune::from_config(config::video.nv);  // §VR-CUDA-TUNE
        const int total_kbps = std::max(config.bitrate, 2);
        const int count = NvencCuda::device_count();
#if defined(_WIN32)
        // §VR-WIN-RUNTIME：左眼先開在 choose_cuda_device() 那張（擷取環回報過就是遊戲那張卡；還沒回報是 runtime 預設的第一張），
        // 不假設 CUDA 的編號順序；擷取連線到了照它的 UUID 就地搬（apply_eye）
        // §VR-WIN-DUAL：剛好兩張卡時右眼先開在另一張，省掉第一條擷取到了才搬家、開頭掉幀（CUDA context 與 NVENC 要在 InitMsg 前建好）
        // §VR-DUAL-AV1：三張以上、左眼又是 av1_on_dual_gpus() 查的那張時，右眼照它挑的第二張開；猜錯照樣就地搬
        const int warm = choose_cuda_device();
        int want[2] = {warm, count == 2 && (warm == 0 || warm == 1) ? 1 - warm : warm};
        if (int d0 = -1, d1 = -1; count > 2 && platf::win_vr::dual_cuda_devices(&d0, &d1, nullptr) && d0 == warm) {
          want[1] = d1;
        }
#else
        int want[2] = {0, count >= 2 ? 1 : 0};
#endif
        {
          std::lock_guard lock(shared_dual().mu);
          for (int i = 0; i < 2; ++i) {
            if (shared_dual().eye[i].last_device >= 0) {
              want[i] = shared_dual().eye[i].last_device;
            }
          }
        }
        if (both_on_first) {
          want[0] = want[1] = want[gpu_of_eye(0, g_eyes_swapped.load())];  // 兩眼都開在第一張卡
        }
        for (int i = 0; i < 2; ++i) {
          device->eye[i].kbps = static_cast<uint32_t>(nvenc::dual_eye_kbps(total_kbps, i == 0));
        }
        const bool offload_want = !both_on_first && dual_test_.offload.enabled && config.vrEncodeOffload &&
                                  config.dynamicRange == 0 && config.chromaSamplingType == 0;
        device->offload_mv_weak = dual_test_.offload.mv_weak;
        device->offload_fail_after = dual_test_.offload.fail_after;
        if (offload_want) {
          device->offload_requested = true;
          const int strong = want[0];
          int weak_dev = want[1] != strong ? want[1] : -1;
          if (weak_dev < 0 && count >= 2) {
            weak_dev = strong == 0 ? 1 : 0;
          }
          if (count < 2 || weak_dev < 0) {
            BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] encode_offload is on but only " << count << " CUDA device(s) are available; both eyes encode on the strong GPU";
            device->offload_requested = false;
            device->offload_dead = true;
            for (int i = 0; i < 2; ++i) {
              if (!device->open_eye(i, want[i])) {
                open_failed_eye_ = i;
                open_failed_device_ = want[i];
                return nullptr;
              }
            }
          } else {
            device->offload_other_hint = weak_dev;
            std::string why;
            bool ok = device->open_eye(0, strong);
            if (!ok) {
              open_failed_eye_ = 0;
              open_failed_device_ = strong;
              return nullptr;
            }
            if (ok && !device->open_convert_eye(1, strong)) {
              ok = false;
              why = "right converter open failed on device " + std::to_string(strong) + ": " + device->eye[1].enc.last_error();
            }
            if (ok && !device->open_weak_eye(weak_dev)) {
              ok = false;
              why = "second GPU encoder open failed on device " + std::to_string(weak_dev) + ": " + device->weak.last_error();
            }
            if (ok) {
              device->offload_active = true;
              if (!device->setup_offload_staging()) {
                ok = false;
                why = "staging memory allocation failed";
                device->offload_active = false;
              }
            }
            if (!ok) {
              BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] could not start offload (" << why << "); falling back to the strong GPU for both eyes in this session";
              device->offload_active = false;
              device->offload_dead = true;
              device->offload_fallback_count = 1;
              device->free_offload_host();
              device->close_weak();
              device->weak_device_index = -1;
              if (device->eye[1].enc.is_convert_open() || device->eye[1].enc.convert_only()) {
                device->eye[1].enc.close();
              }
              device->eye[1].device_index = -1;
              if (!device->open_eye(1, strong)) {
                open_failed_eye_ = 1;
                open_failed_device_ = strong;
                return nullptr;
              }
            }
          }
        } else {
          if (!both_on_first && dual_test_.offload.enabled && config.vrEncodeOffload) {
            const char *why = config.dynamicRange != 0 ? "10-bit (P010) is not supported by the NV12 offload path" :
                              config.chromaSamplingType != 0 ? "4:4:4 chroma is not supported by the NV12 offload path" :
                                                               "offload conditions are not met";
            BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] falling back to strong-GPU encoding for both eyes: " << why;
            device->offload_requested = true;
            device->offload_dead = true;
            device->offload_fallback_count = 1;
          }
          for (int i = 0; i < 2; ++i) {
            if (!device->open_eye(i, want[i])) {
              open_failed_eye_ = i;
              open_failed_device_ = want[i];
              return nullptr;
            }
          }
        }
        g_intra.store(device->eye[0].enc.params().enable_intra_refresh && device->right_encoder().params().enable_intra_refresh);
        if (!dual_test_.dump.empty()) {
          std::error_code ec;
          std::filesystem::create_directories(dual_test_.dump, ec);
          // 每個編碼裝置一組檔（啟動時探測編碼器也會開裝置，尺寸不同，不能混在一起）
          static std::atomic<int> dump_index {0};
          const std::string stem = dual_test_.dump + "/dual-" + std::to_string(++dump_index);
          device->dump_bin.open(stem + ".bin", std::ios::binary | std::ios::trunc);
          device->dump_csv.open(stem + ".csv", std::ios::trunc);
          if (device->dump_csv.is_open()) {
            device->dump_csv << "frame,tick,total,left,right,idr,pic_l,pic_r,pattern,want_intra,conv_l,conv_r,conv_both,enc_l,enc_r,enc_both,pair_skew,submit_to_done,ready_to_done,gpu_l,gpu_r,mode\n";
          }
        }
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] two encoders ready: " << request.width << "x" << request.height << " per eye, "
                        << device->eye[0].kbps << "+" << device->eye[1].kbps << " kbps, devices "
                        << device->eye[0].device_index << "/" << device->right_device_index() << " of " << count;
        return device;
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
        request.max_ref_frames = config.vrProfile != 0 ? kVrRefFrames : 0u;  // §VR-RFI
        request.pixel = PixelInput::Nv12;
        request.source_bgr = false;
        // §VR-COLOR-RANGE：照 client 要求的範圍（跟 Windows host 的 VR 一樣看 encoderCscMode 的 bit 0）
        request.full_range = (config.encoderCscMode & 0x1) != 0;
#if defined(_WIN32)
        if (av1_) {
          request.codec = VideoCodec::Av1;  // §VR-WIN-AV1
        }
#endif
        set_periph_qp(request, config);
        request.tune = ::nvenc::cuda_tune::from_config(config::video.nv);  // §VR-CUDA-TUNE
        const std::string ptx = ptx_beside_executable();
        if (!device->enc.open(request, ptx)) {
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] nvenc open failed: " << device->enc.last_error();
          return nullptr;
        }
        if (tile_w_ > 0) {
          // §VR-SINGLE-TILES。編碼尺寸已經是分塊的版面、client 也照分塊顯示，沒辦法退回整張：當作編碼器開不起來
          if (!device->enc.set_packed_tiles(static_cast<uint32_t>(tile_w_), static_cast<uint32_t>(tile_h_), static_cast<uint32_t>(tile_render_w_), static_cast<uint32_t>(tile_render_h_))) {
            BOOST_LOG(error) << "[VIPLE-VR-FOVEA] single encoder tiles unavailable on device " << device->enc.cuda_device() << ": " << device->enc.last_error();
            return nullptr;
          }
          device->tile_w = tile_w_;
          device->tile_h = tile_h_;
          device->tile_render_w = tile_render_w_;
          device->tile_render_h = tile_render_h_;
        }
        device->device_index = device->enc.cuda_device();
        g_open_device.store(device->device_index);
        g_intra.store(device->enc.params().enable_intra_refresh);
        BOOST_LOG(info) << "[VIPLE-VR-LINUX] encoder ready device=" << device->device_index
                        << " " << width << "x" << height
                        << " intra=" << (device->enc.params().enable_intra_refresh ? 1 : 0)
                        << " refs=" << device->enc.params().max_num_ref_frames << " rfi=" << (device->enc.params().ref_pic_invalidation ? 1 : 0);
        return device;
      }

    private:
      /// §VR-FOVEA-QP：只有真的照分塊的版面編時才加粗上半張（建構時尺寸對不上會改送整張，那時上半張不是周邊）
      void set_periph_qp(EncoderRequest &request, const video::config_t &config) const {
        if (tile_w_ > 0) {
          request.periph_qp_delta = config.vrPeriphQpDelta;
          request.periph_rows = config.vrPeriphRows;
        }
      }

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

#if defined(_WIN32)
        // §VR-WIN-RUNTIME：擷取環所在的卡 CUDA 認不得（UUID 對不到任何 CUDA 裝置）就不匯入：照舊匯入會落在已開的那張卡上，
        // 兩張 NVIDIA 時那很可能是另一張卡（匯入失敗，或讀到別張卡的記憶體）。送等待畫面，等下一個擷取環
        if (size_ok && ring.ok && uuid_device < 0) {
          close_fds(event.fds);
          std::lock_guard lock(shared_ring().mu);
          close_fds(shared_ring().fds);
          shared_ring().pending = false;
          shared_ring().size_ok = false;
          shared_ring().slots_live = false;
          ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
          ++shared_ring().generation;
          BOOST_LOG(warning) << "[VIPLE-VR-WINRT] capture ring is on a GPU that CUDA cannot find (device UUID not matched); not importing, sending the waiting picture";
          return capture_e::ok;
        }
        // §VR-WIN-AV1：協商時看的是 runtime 預設交給遊戲的那張卡；擷取環實際在另一張、而那張的 NVENC 沒有 AV1 時，
        // 這一場的格式已經定了、中途換不了：不匯入（也不 reinit 到一張開不起 AV1 的卡），送等待畫面並記錯誤
        if (size_ok && ring.ok && av1_ && uuid_device >= 0) {
          std::string why;
          if (NvencCuda::av1_support(uuid_device, &why) == 0) {
            close_fds(event.fds);
            std::lock_guard lock(shared_ring().mu);
            close_fds(shared_ring().fds);
            shared_ring().pending = false;
            shared_ring().size_ok = false;
            shared_ring().slots_live = false;
            ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
            ++shared_ring().generation;
            BOOST_LOG(error) << "[VIPLE-VR-WINRT] capture ring is on CUDA device " << uuid_device
                             << " whose NVENC has no AV1, but this session negotiated AV1; not importing, sending the waiting picture";
            return capture_e::ok;
          }
        }
#endif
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
            note_capture_eye_uuid(0, ring.msg.device_uuid);
            for (int i = 0; i < kSlots; ++i) {
              shared_ring().fds[i] = event.fds[i];
              event.fds[i] = kNoOsHandle;
              shared_ring().sizes[i] = ring.msg.alloc_size[i];
            }
            shared_ring().width = ring.msg.width;
            shared_ring().height = ring.msg.height;
            shared_ring().vk_format = ring.msg.vk_format;
            shared_ring().split = ring.split;
            shared_ring().pending = true;
            // §VR-HUD：擷取環照遊戲用到的範圍建，就是實際的渲染解析度（單卡是兩眼並排，取一眼）
            ::vr::hud::live::capture_eye_wh.store(::vr::hud::live::pack(ring.split.stereo ? ring.split.left_w : ring.msg.width, ring.msg.height), std::memory_order_relaxed);
            shared_ring().size_ok = true;
          } else {
            close_fds(event.fds);
            shared_ring().pending = false;
            shared_ring().size_ok = false;
            shared_ring().slots_live = false;
            ::video::vr_capture_state.store(static_cast<uint8_t>(::vr::rate_guard::capture_state_e::pattern), std::memory_order_relaxed);
            if (!logged_size_) {
              logged_size_ = true;
              BOOST_LOG(warning) << "[VIPLE-VR-LINUX] ring rejected; sending a moving test bar";
            }
          }
          ++shared_ring().generation;
        }
        return capture_e::ok;
      }

      bool on_frame(int conn, uint32_t ring_id, const FrameMsg &frame, const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull) {
        bool size_ok = false;
        uint64_t ring_generation = 0;
        {
          std::lock_guard lock(shared_ring().mu);
          size_ok = shared_ring().size_ok;
          ring_generation = shared_ring().generation;
        }
        if (!size_ok) {
          // §REVIEW-1215 R006：單眼路徑的 ack 全部帶 ring_id
          server_->release(conn, ring_id, frame.epoch, frame.slot);
        }

        std::shared_ptr<img_t> img;
        if (!pull(img) || !img) {
          if (size_ok) {
            server_->release(conn, ring_id, frame.epoch, frame.slot);
          }
          return false;
        }
        auto *vr = dynamic_cast<linux_vr_img_t *>(img.get());
        if (vr == nullptr) {
          if (size_ok) {
            server_->release(conn, ring_id, frame.epoch, frame.slot);
          }
          return push(std::move(img), false);
        }
        vr->release_all();
        vr->reset_dual();
        vr->server = server_;
        if (size_ok) {
          vr->conn = conn;
          vr->ring = ring_id;
          vr->generation = ring_generation;
          vr->epoch = frame.epoch;
          vr->slot = frame.slot;
          vr->hold = true;
          if (tile_w_ > 0) {
            // §VR-SINGLE-TILES：這一張的注視點位置在擷取時就定（要在 reset_dual() 之後，它會把 have_tile_org 清掉）
            tile_origin(vr->tile_org);
            vr->have_tile_org = true;
          }
        }
        video::vr_frame_meta_t meta;
        meta.valid = false;
        meta.frame_id = frame.tick;
        meta.present_qpc = frame.display_time_ns != 0 ? runtime_ns_to_vr_ticks(frame.display_time_ns) : platf::vr_clock_ticks();
        float pos[3] {};
        float rot[4] {0.0f, 0.0f, 0.0f, 1.0f};
        uint32_t sample_id = 0;
        uint32_t late_code = 0;
        // 只認 in-tree OpenXR runtime 依 tick 蓋章的姿態（遊戲這一幀真的用的那顆）。對不到就維持 valid=false，
        // 不拿最新的追蹤樣本頂替：那不是這一幀的算圖姿態，會讓 client 的重投影與向量扣旋轉都算錯。
        // 帕魯走 present layer，沒有戳記，行為跟之前一樣。
        if (read_stamped_pose(frame.tick, pos, rot, sample_id, late_code)) {
          meta.valid = true;
          meta.echoSampleId = sample_id;
          std::memcpy(meta.pos, pos, sizeof(pos));
          std::memcpy(meta.rot, rot, sizeof(rot));
          meta.flags = VIPLE_VR_FF_POSE_VALID | VIPLE_VR_FF_ECHO_MATCHED;
          // §VR-DUAL-AUTO：這一回聲樣本被主機發布的時刻（runtime ns；Linux 是 CLOCK_MONOTONIC
          // ns、Windows 是 QPC 換來的 ns，與 SteamVR 路徑的同一條時間軸）。查不到就不列入延遲
          int64_t echo_pub_ns = 0;
          if (tracking_published_ns(sample_id, echo_pub_ns)) {
            meta.echo_published_ns = echo_pub_ns;
          }
        }
        meta.host_phase = note_host_phase(late_code);
        img->vr = meta;
        img->frame_timestamp = std::chrono::steady_clock::now();
        img->width = width;
        img->height = height;
        const bool pushed = push(std::move(img), true);
        if (pushed && size_ok) {
          note_capture_pushed();
          health_image(::vr::runtime_health::eye_wait_ns(frame.t_submit_ns, frame.t_ready_ns), -1, frame.tick);
          rscale_image(frame.tick, frame.display_time_ns, frame.t_submit_ns, ::vr::runtime_health::eye_wait_ns(frame.t_submit_ns, frame.t_ready_ns), -1);
        }
        return pushed;
      }

      // ── §VR-RUNTIME-HEALTH：擷取健康（判定在 vr/vr_runtime_health.h；以下只在擷取執行緒呼叫）──────────────────

      /// §VR-LATCH-ONTIME：這一張從不從格線上開始（runtime 隨戳記交來的 late code）；順便計數給 10 秒一行的 log
      ::vr::host_phase::phase_e note_host_phase(uint32_t late_code) {
        const auto phase = phase_gate_.on_image(late_code);
        grid_known_ += late_code != 0 ? 1 : 0;
        grid_off_ += ::vr::host_phase::from_code(late_code) == ::vr::host_phase::phase_e::off_grid ? 1 : 0;
        return phase;
      }

      static int64_t health_now_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      }

      const char *health_path() const {
        return !dual_ ? "single" : dual_mode_name(dual_mode_);
      }

      // capture() 進來時呼叫一次。只有真的在擷取才發布：編碼器探測也會建 display，但不進 capture()
      void health_start() {
        health_configure();
        health_log_at_ = std::chrono::steady_clock::now();
      }

      /// §VR-RT-PACE：現在的更新率（整數 Hz）：runtime 最近一次回報已套用的值，沒有換過就是開場的值。
      /// 0＝剛送出新的要求、runtime 還沒照做：沿用上一個值，不要在切換的那一格來回跳
      int live_fps() {
        if (const uint32_t mhz = platf::linux_vr::pace_live_mhz(); mhz != 0) {
          live_fps_ = static_cast<int>((mhz + 500u) / 1000u);
        }
        return live_fps_ > 0 ? live_fps_ : fps_;
      }

      void health_configure() {
        const bool on = config::vr.capture_late;
        const auto mode = config::vr.capture_overload == config::vr_t::overload_e::cadence ? ::vr::capture::overload_mode_e::cadence : ::vr::capture::overload_mode_e::late;
        health_fps_ = live_fps();
        health_.configure(on, health_fps_, mode, health_now_ns());
        BOOST_LOG(info) << "[VIPLE-VR-CAP] runtime health: late=" << (on ? "on" : "off") << " fps=" << health_fps_
                        << " marginMs=" << health_.margin_ns() / ::vr::capture::k_ns_per_ms << " over the recent average"
                        << " overloadMode=" << ::vr::capture::overload_mode_name(mode);
      }

      void health_apply(const ::vr::runtime_health::monitor_t::step_t &step, const char *why) {
        if (step.action.publish) {
          ::vr::bridge::set_capture_health(step.snap);
        }
        if (step.action.log_overload) {
          const auto to_ms = [](int64_t ns) {
            return static_cast<double>(ns / 10'000) / 100.0;
          };
          BOOST_LOG(info) << "[VIPLE-VR-CAP] overload " << (step.snap.overload ? "on" : "off") << " path=runtime/" << health_path()
                          << " latePermille=" << step.snap.late_permille << " fps=" << step.snap.pushed_fps
                          << " abandonOvl=" << (step.snap.abandon_overload ? 1 : 0) << " baseMs=" << to_ms(health_.base_ns())
                          << " waitMaxMs=" << to_ms(health_.window_wait_max_ns())
                          << " why=" << (why != nullptr ? why : step.snap.overload ? "late-frames" : "recovered");
        }
      }

      /// §VR-RSCALE-RT：一張（一對）影像。雙顯卡以較慢那張為準；雙顯卡的 layer 不填 displayTime，改用送出擷取複製的時刻
      void rscale_image(uint64_t tick, int64_t display_time_ns, int64_t submit_ns, int64_t left_wait_ns, int64_t right_wait_ns) {
        const auto worst = ::vr::runtime_health::worst_eye(left_wait_ns, right_wait_ns);
        rscale_.on_image(tick, display_time_ns > 0 ? display_time_ns : submit_ns, worst.wait_ns, worst.eye, ::vr::capture::k_ns_per_s / std::max(live_fps(), 1));
      }

      /// 每圈都跑：每 100 ms 把累計交給自動調整（沒有影像也要收窗）
      void rscale_tick() {
        const int64_t now = health_now_ns();
        if (now - rscale_fed_ns_ >= 100 * ::vr::capture::k_ns_per_ms) {
          rscale_fed_ns_ = now;
          ::vr::rscale::feed_runtime(now, rscale_);
        }
      }

      void health_reset(const char *why) {
        rscale_.restart();
        health_apply(health_.reset(health_now_ns()), why);
      }

      void health_image(int64_t left_wait_ns, int64_t right_wait_ns, uint64_t tick) {
        if (const auto worst = ::vr::runtime_health::worst_eye(left_wait_ns, right_wait_ns); worst.wait_ns > 0) {
          ::vr::gpu_prio::inbox().note(::vr::gpu_prio::lane_e::game, static_cast<double>(worst.wait_ns) * live_fps() / ::vr::capture::k_ns_per_s);  // §VR-GPU-PRIO-AUTO
        }
        health_apply(health_.on_image(left_wait_ns, right_wait_ns, tick, health_now_ns()), nullptr);
      }

      void health_lost(uint64_t count, uint64_t tick) {
        if (count > 0) {
          health_apply(health_.on_lost(count, tick, health_now_ns()), nullptr);
        }
      }

      /// 配對時等不到另一隻眼的累計（dropped_reset 是來源更換時清掉的，不算）
      uint64_t pair_lost() const {
        const EyePairer::Stats &st = pairer_.stats();
        return st.dropped_no_partner + st.dropped_timeout + st.dropped_overflow;
      }

      // 每圈都跑：沒有影像時推進視窗；每 10 秒印一行現況（這段期間有影像或有退回的才印）
      void health_tick() {
        if (const int fps = live_fps(); fps != health_fps_) {
          // 晚到的門檻與視窗都是照週期算的：換了更新率就重來
          health_configure();
          health_reset("refresh-rate");
        }
        rscale_tick();
        health_apply(health_.on_idle(health_now_ns()), nullptr);
        const auto now = std::chrono::steady_clock::now();
        if (now - health_log_at_ < 10s) {
          return;
        }
        health_log_at_ = now;
        const auto sum = health_.take_summary();
        const uint32_t grid_off = std::exchange(grid_off_, 0u);
        const uint32_t grid_known = std::exchange(grid_known_, 0u);
        if (sum.images == 0 && sum.lost == 0) {
          return;
        }
        const auto snap = health_.snapshot();
        const auto to_ms = [](int64_t ns) {
          return static_cast<double>(ns / 10'000) / 100.0;
        };
        BOOST_LOG(info) << "[VIPLE-VR-CAP] runtime 10s: path=" << health_path() << " images=" << sum.images << " late=" << sum.late
                        << " lost=" << sum.lost << " noTime=" << sum.no_time << " waitMs avg/max=" << to_ms(sum.wait_avg_ns) << '/' << to_ms(sum.wait_max_ns)
                        << " baseMs=" << to_ms(health_.base_ns()) << " slowerEye L/R=" << sum.worst[0] << '/' << sum.worst[1]
                        << " latePermille=" << snap.late_permille << " overload=" << (snap.overload ? 1 : 0)
                        << " latchHold=" << (snap.latch_hold ? 1 : 0) << " predictHold=" << (snap.predict_hold ? 1 : 0)
                        << " offGrid=" << grid_off << '/' << grid_known
                        << " fg=" << ::vr::platform::foreground_kind();  // §VR-ARRIVAL-JITTER：前景是不是遊戲（只記分類）
      }

      // ── §VR-DUAL-EYE：擷取端 ──────────────────────────────────────────────────────────────────────

      struct DualConn {
        bool have = false;  ///< 有一個通過檢查的擷取環
        ParsedInit ring;
        os_handle_t fds[3] = {kNoOsHandle, kNoOsHandle, kNoOsHandle};  ///< 原始的 fd，留著；每次發布來源時 dup 給編碼端
        int cuda_device = -1;
        uint32_t ring_id = 0;  ///< 這個環在 CaptureServer 的流水號（還 slot 時帶著，環換掉之後的 ack 不會送錯對象）
      };

      void dual_forget(int conn) {
        DualConn &c = dual_conn_[conn];
        close_fds(c.fds);
        c = DualConn {};
      }

      // 一條連線的環作廢了（斷線、或同一個編號來了新的環）：還在等伴的幀全部丟掉。
      // 屬於作廢那條連線的不 ack：它的 slot 已經不存在，而同一個編號可能已經是新的連線、epoch 又常常一樣
      // （擷取端每次啟動都從 1 開始），ack 會落到新連線還沒讀的 slot 上。另一條還活著的連線照常 ack。
      void dual_drop_pending(int dead_conn) {
        std::vector<EyePairer::Dropped> drops;
        pairer_.clear(drops);
        for (const EyePairer::Dropped &drop : drops) {
          const int conn = dual_src_[drop.eye];
          if (conn >= 0 && conn != dead_conn) {
            server_->release(conn, dual_conn_[conn].ring_id, drop.frame.epoch, drop.frame.slot);
          }
        }
      }

      void dual_release(const std::vector<EyePairer::Dropped> &drops) {
        for (const EyePairer::Dropped &drop : drops) {
          const int conn = dual_src_[drop.eye];
          if (conn >= 0) {
            server_->release(conn, dual_conn_[conn].ring_id, drop.frame.epoch, drop.frame.slot);
          }
        }
      }

      // 每圈都跑：等太久的幀退回、只有一隻眼時的等待到期、編碼裝置重建後重發來源、定期印配對統計。
      void dual_tick() {
        const auto now = std::chrono::steady_clock::now();
        if (dual_mode_ == DualMode::Pair) {
          std::vector<EyePairer::Dropped> drops;
          const uint64_t lost = pair_lost();
          pairer_.expire(now, kPairMaxWait, drops);
          dual_release(drops);
          health_lost(pair_lost() - lost, drops.empty() ? 0 : drops.back().frame.tick);
        }
        bool republish = false;
        {
          std::lock_guard lock(shared_dual().mu);
          republish = shared_dual().republish;
          shared_dual().republish = false;
        }
        if (republish || dual_tracker_.deadline_reached(now)) {
          dual_replan(republish);
        }
        if (now - pair_log_at_ >= 10s) {
          pair_log_at_ = now;
          const EyePairer::Stats &st = pairer_.stats();
          const uint64_t dropped = st.dropped_no_partner + st.dropped_timeout + st.dropped_reset + st.dropped_overflow;
          if (st.pairs != pair_logged_pairs_ || dropped != pair_logged_dropped_) {
            pair_logged_pairs_ = st.pairs;
            pair_logged_dropped_ = dropped;
            BOOST_LOG(info) << "[VIPLE-VR-DUAL] pairing: pairs=" << st.pairs
                            << " dropped no_partner=" << st.dropped_no_partner
                            << " timeout=" << st.dropped_timeout
                            << " reset=" << st.dropped_reset
                            << " overflow=" << st.dropped_overflow
                            << " other_conn=" << dual_stray_
                            << " | render pose ok=" << stamp_ok_ << " after_wait=" << stamp_wait_ok_
                            << " missing: not_yet=" << stamp_miss_ahead_ << " gone=" << stamp_miss_behind_ << " none=" << stamp_miss_none_;
          }
        }
      }

      // 這個環能不能用（跟單一編碼器那條路同一組檢查，編碼尺寸換成單眼）
      bool dual_ring_ok(const ParsedInit &ring) const {
        if (!ring.ok || ring.msg.width == 0 || ring.msg.height == 0 || ring.msg.width > NvencCuda::kMaxCaptureEdge || ring.msg.height > NvencCuda::kMaxCaptureEdge) {
          return false;
        }
        const uint64_t need = static_cast<uint64_t>(ring.msg.width) * ring.msg.height * 4u;
        for (int i = 0; i < kSlots; ++i) {
          if (ring.msg.alloc_size[i] < need) {
            return false;
          }
        }
        return true;
      }

      bool dual_event(CaptureServer::Event &event, const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull) {
        const int conn = event.conn;
        if (conn < 0 || conn >= kMaxConns) {
          close_ring_fds(event);
          return true;
        }
        if (event.kind == CaptureServer::Kind::Disconnected) {
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] capture conn=" << conn << " disconnected";
          dual_drop_pending(conn);
          dual_forget(conn);
          dual_replan(false);
          return true;
        }
        if (event.kind == CaptureServer::Kind::Ring) {
          // 同一個編號的新環：之前的作廢。之前那個環如果正在用，就算新的環看起來一模一樣（同一個編號、
          // 同一個角色、同一個 epoch：擷取端重開時它的 Disconnected 可能已被這個 Ring 清掉）也一定要重發來源，
          // 否則編碼端會繼續讀已經作廢的那一份記憶體。
          const bool replaced = dual_conn_[conn].have;
          dual_drop_pending(conn);
          dual_forget(conn);
          DualConn &c = dual_conn_[conn];
          const ParsedInit &ring = event.ring;
          if (!dual_ring_ok(ring)) {
            close_fds(event.fds);
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] capture conn=" << conn << " ring " << ring.msg.width << "x" << ring.msg.height << " rejected";
          } else if (dual_test_.ignore_right && role_of(ring) == ConnRole::Right) {
            close_fds(event.fds);
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] capture conn=" << conn << " (right eye) ignored by dual-test.conf";
          } else {
            std::string error;
            c.cuda_device = NvencCuda::find_device_by_uuid(ring.msg.device_uuid, nullptr, 0, &error);
            if (c.cuda_device < 0) {
              close_fds(event.fds);
              BOOST_LOG(warning) << "[VIPLE-VR-DUAL] capture conn=" << conn << " is on a GPU that CUDA cannot find (" << error << "); ignored";
            } else {
#if defined(_WIN32)
              if (av1_) {
                std::string av1_why;
                if (NvencCuda::av1_support(c.cuda_device, &av1_why) == 0) {
                  close_fds(event.fds);
                  ::vr::dualgpu::dual_av1_failures().mark_unsupported(c.cuda_device);
                  const bool is_second = role_of(ring) != ConnRole::Sbs && gpu_of_eye(role_of(ring) == ConnRole::Right ? 1 : 0, ring.eyes_swapped) == 1;
                  if (is_second) {
                    // §VR-DUAL-AV1：猜錯第二張卡時不可讓它那隻眼一直空著；通知編排器改用第一張卡單卡重開
                    std::lock_guard lock(g_encoder_failure_mu);
                    if (g_encoder_failure.empty()) {
                      g_encoder_failure = "second GPU (CUDA device " + std::to_string(c.cuda_device) + ") has no AV1 NVENC for dual-GPU AV1" + std::string(::vr::compat::kDualAv1Only);
                    }
                  }
                  BOOST_LOG(::error) << "[VIPLE-VR-DUAL] capture conn=" << conn << " is on CUDA device " << c.cuda_device
                                   << " whose NVENC has no AV1, but this session negotiated dual AV1; marked dual-AV1 failure and not importing"
                                   << (is_second ? " (switching to single GPU)" : "");
                  dual_replan(replaced);
                  return true;
                }
              }
#endif
              c.have = true;
              c.ring = ring;
              c.ring_id = event.ring_id;
              for (int i = 0; i < kSlots; ++i) {
                c.fds[i] = event.fds[i];
                event.fds[i] = kNoOsHandle;
              }
              const ConnRole role = role_of(ring);
              // §VR-HUD：一卡一眼每條連線是一眼一張（並排的那種取一眼）；左眼或並排的那條就代表渲染解析度
              if (role == ConnRole::Left || role == ConnRole::Sbs) {
                ::vr::hud::live::capture_eye_wh.store(::vr::hud::live::pack(role == ConnRole::Sbs && ring.split.stereo ? ring.split.left_w : ring.msg.width, ring.msg.height),
                                                      std::memory_order_relaxed);
              }
              BOOST_LOG(info) << "[VIPLE-VR-DUAL] capture conn=" << conn
                              << " role=" << (role == ConnRole::Sbs ? "sbs" : role == ConnRole::Left ? "left" : "right")
                              << " " << ring.msg.width << "x" << ring.msg.height
                              << " epoch=" << ring.msg.epoch << " pid=" << ring.msg.pid
                              << " device=" << c.cuda_device;
            }
          }
          dual_replan(replaced);
          return true;
        }
        // Frame
        const FrameMsg &frame = event.frame;
        const DualConn &c = dual_conn_[conn];
        const auto now = std::chrono::steady_clock::now();
        // event.ring_id 跟我們記著的不同＝這一幀屬於已經作廢的環（事件取出之後環才換掉）：不用，下面還的時候 server 也不會送 ack
        const bool current = c.have && event.ring_id == c.ring_id;
        if (dual_mode_ == DualMode::Pair && current && (conn == dual_src_[0] || conn == dual_src_[1]) && frame.epoch == c.ring.msg.epoch) {
          const int eye = conn == dual_src_[0] ? 0 : 1;
          note_capture_frame(gpu_of_eye(eye, c.ring.eyes_swapped));  // 記的是第幾張卡。§VR-DUALGPU B5：第二條擷取連線多久沒幀（編排器的後備判斷）
          EyeFrame mine;
          mine.tick = frame.tick;
          mine.epoch = frame.epoch;
          mine.slot = frame.slot;
          mine.t_submit_ns = frame.t_submit_ns;
          mine.t_ready_ns = frame.t_ready_ns;
          mine.display_time_ns = frame.display_time_ns;
          mine.arrived = now;
          EyeFrame left, right;
          std::vector<EyePairer::Dropped> drops;
          const uint64_t lost = pair_lost();
          const bool paired = pairer_.on_frame(eye, mine, left, right, drops);
          dual_release(drops);
          health_lost(pair_lost() - lost, drops.empty() ? 0 : drops.back().frame.tick);
          if (!paired) {
            return true;
          }
          return dual_push(left, &right, push, pull);
        }
        if ((dual_mode_ == DualMode::Sbs || dual_mode_ == DualMode::Mono) && current && conn == dual_src_[0] && frame.epoch == c.ring.msg.epoch) {
          EyeFrame only;
          only.tick = frame.tick;
          only.epoch = frame.epoch;
          only.slot = frame.slot;
          only.t_submit_ns = frame.t_submit_ns;
          only.t_ready_ns = frame.t_ready_ns;
          only.display_time_ns = frame.display_time_ns;
          only.arrived = now;
          return dual_push(only, nullptr, push, pull);
        }
        // 目前用不到的連線（還在等另一隻眼、被忽略的環）：直接還，不佔擷取端的 slot。
        ++dual_stray_;
        server_->release(conn, event.ring_id, frame.epoch, frame.slot);
        return true;
      }

      // 依現在連著的擷取決定來源，有變才發布一版給編碼端。force＝編碼裝置重建了，內容沒變也要重發。
      void dual_replan(bool force) {
        const auto now = std::chrono::steady_clock::now();
        int sbs = -1;
        int left = -1;
        int right = -1;
        for (int i = 0; i < kMaxConns; ++i) {
          if (!dual_conn_[i].have) {
            continue;
          }
          switch (role_of(dual_conn_[i].ring)) {
            case ConnRole::Sbs:
              sbs = i;
              break;
            case ConnRole::Left:
              left = i;
              break;
            case ConnRole::Right:
              right = i;
              break;
            default:
              break;
          }
        }
        DualModeInputs inputs;
        inputs.sbs = sbs;
        inputs.left = left;
        inputs.right = right;
        inputs.now = now;
        if (left >= 0 && right >= 0) {
          const InitMsg &l = dual_conn_[left].ring.msg;
          const InitMsg &r = dual_conn_[right].ring.msg;
          // 同一個程式、同樣大小的兩隻眼才配對。不是的話不知道 tick 對不對得上，只用左眼。
          inputs.pair_compatible = (l.pid == r.pid && l.width == r.width && l.height == r.height);
        }
        const DualModeDecision decision = dual_tracker_.decide(inputs);
        if (decision.mismatch && !logged_mismatch_) {
          logged_mismatch_ = true;
          const InitMsg &l = dual_conn_[left].ring.msg;
          const InitMsg &r = dual_conn_[right].ring.msg;
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] left and right captures do not belong together (pid " << l.pid << "/" << r.pid
                             << ", " << l.width << "x" << l.height << " vs " << r.width << "x" << r.height << "); showing the left eye to both";
        }
        // §VR-DUAL-REBUILD-LOG：兩眼同時斷開時先 Hold（vr_dual_mode.h）。恢復時比對斷開前後的 InitMsg，
        // 分出「layer 計畫內重建擷取環」「同尺寸重連」「換了程式」；寬限內沒回來才是真的掉了擷取。
        // 從來沒有配對過（last_pair_shape_.pid == 0，例如單卡並排 Sbs 場次）就不設 both_gap_open_、也不印這兩行。
        if (decision.log_both_hold && last_pair_shape_.pid != 0) {
          both_gap_open_ = true;
          gap_before_ = last_pair_shape_;
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] both eyes reconnecting: holding last frame (up to "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(kLoneEyeGrace).count() << " ms; last pair "
                          << gap_before_.width << "x" << gap_before_.height << " fmt=" << gap_before_.vk_format << " pid=" << gap_before_.pid << ")";
        }
        if (decision.mode == DualMode::Pair) {
          const InitMsg &l = dual_conn_[decision.src[0]].ring.msg;
          const viple_vr::EyeShape now_shape {l.pid, l.width, l.height, l.vk_format};
          if (both_gap_open_ && decision.log_both_resumed) {
            const viple_vr::BothEyesGap gap = viple_vr::classify_both_eyes_gap(gap_before_, now_shape);
            BOOST_LOG(info) << "[VIPLE-VR-DUAL] both eyes reconnecting: resumed after " << decision.resumed_ms << " ms ("
                            << viple_vr::both_eyes_gap_name(gap) << ": " << gap_before_.width << "x" << gap_before_.height << " fmt="
                            << gap_before_.vk_format << " -> " << now_shape.width << "x" << now_shape.height << " fmt=" << now_shape.vk_format
                            << (gap == viple_vr::BothEyesGap::NewProcess ? " pid " + std::to_string(gap_before_.pid) + " -> " + std::to_string(now_shape.pid) : std::string())
                            << ")";
          }
          last_pair_shape_ = now_shape;
          both_gap_open_ = false;
        } else if (both_gap_open_ && decision.mode != DualMode::Hold) {
          // 寬限內兩眼沒有一起回來：Pattern＝真的掉了擷取（client 看到等待畫面）；Mono／Sbs＝只回來一隻眼或換成並排
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] both eyes reconnecting: no pair within "
                             << std::chrono::duration_cast<std::chrono::milliseconds>(kLoneEyeGrace).count() << " ms (capture lost; now "
                             << dual_mode_name(decision.mode) << ")";
          both_gap_open_ = false;
        }
        const DualMode mode = decision.mode;
        const int (&src)[2] = decision.src;
        dual_mode_ = mode;
        {
          // §VR-RATE-AUTO：雙顯卡／runtime 路徑目前是否真的有遊戲畫面可送，發布給 stream.cpp 的自動降速防護
          const auto cap_state = mode == DualMode::Pattern ? ::vr::rate_guard::capture_state_e::pattern :
                                 mode == DualMode::Hold    ? ::vr::rate_guard::capture_state_e::hold :
                                                             ::vr::rate_guard::capture_state_e::live;
          ::video::vr_capture_state.store(static_cast<uint8_t>(cap_state), std::memory_order_relaxed);
        }
        char signature[160];
        std::snprintf(signature, sizeof(signature), "%s:%d/%u:%d/%u", dual_mode_name(mode), src[0], src[0] >= 0 ? dual_conn_[src[0]].ring.msg.epoch : 0u, src[1], src[1] >= 0 ? dual_conn_[src[1]].ring.msg.epoch : 0u);
        if (!force && dual_signature_ == signature) {
          return;
        }
        {
          // 來源要換了：還在等伴的幀退回（用舊的來源連線編號）
          std::vector<EyePairer::Dropped> drops;
          pairer_.clear(drops);
          dual_release(drops);
        }
        dual_signature_ = signature;
        health_reset(mode == DualMode::Pattern || mode == DualMode::Hold ? "no-frame-source" : "new-generation");
        dual_src_[0] = src[0];
        dual_src_[1] = src[1];

        if (mode == DualMode::Pair) {
          // 記的是第幾張卡，不是哪一眼（§DUAL-SWAP-EYES 時相反）
          const bool swapped = dual_conn_[src[0]].ring.eyes_swapped;
          note_capture_eye_uuid(gpu_of_eye(0, swapped), dual_conn_[src[0]].ring.msg.device_uuid);
          note_capture_eye_uuid(gpu_of_eye(1, swapped), dual_conn_[src[1]].ring.msg.device_uuid);
          g_eyes_swapped.store(swapped);
        }
        SharedDual &shared = shared_dual();
        std::lock_guard lock(shared.mu);
        ++shared.plan;
        dual_plan_ = shared.plan;
        shared.mode = mode;
        shared.applied_ok = false;
        for (int eye = 0; eye < 2; ++eye) {
          DualEyeSource &out = shared.eye[eye];
          close_fds(out.fds);
          const int keep_device = out.cuda_device >= 0 ? out.cuda_device : out.last_device;
          out = DualEyeSource {};
          out.last_device = keep_device;
          if (src[eye] < 0) {
            // 沒有來源（Pattern、Hold）：編碼器留在原地，不必搬。keep_device 留給之後重建的編碼裝置當預設
            out.cuda_device = -1;
            continue;
          }
          const DualConn &c = dual_conn_[src[eye]];
          for (int i = 0; i < kSlots; ++i) {
            out.fds[i] = dup_os_handle(c.fds[i]);
            out.sizes[i] = c.ring.msg.alloc_size[i];
          }
          out.tex_w = c.ring.msg.width;
          out.tex_h = c.ring.msg.height;
          out.vk_format = c.ring.msg.vk_format;
          out.cuda_device = c.cuda_device;
          out.last_device = c.cuda_device;
          if (mode == DualMode::Sbs && c.ring.split.stereo) {
            out.rect_x = eye == 0 ? c.ring.split.left_x : c.ring.split.right_x;
            out.rect_w = eye == 0 ? c.ring.split.left_w : c.ring.split.right_w;
          }
        }
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] source plan=" << dual_plan_ << " -> " << dual_mode_name(mode)
                        << " left=conn " << src[0] << " right=conn " << src[1];
      }

      // §VR-STAMP-EARLY（2026-12-15）：讀這一對的算圖姿態。對不到時，runtime 若還沒寫到這一幀（最新戳記比它舊），最多等
      // kStampWait 再讀：layer 擷取的兩眼常比遊戲呼叫 xrEndFrame 早到（讀取畫面、xrizer 在下一次 WaitGetPoses 才結束這一幀），
      // 以前直接送 POSE_FALLBACK，頭盔把那一張擺到原點（開場讀取畫面的羊一閃到別處）。runtime 現在 release 時就先蓋章，
      // 這裡的等待只是保險。用 yield 輪詢：MinGW 的 sleep_for 至少 15.6 ms。對不到的原因分三類計數（10 秒一行的 pairing log）。
      static constexpr auto kStampWait = std::chrono::microseconds(3000);
      bool read_pair_stamp(uint64_t tick, float pos[3], float rot[4], uint32_t &sample_id, uint32_t &late_code) {
        if (read_stamped_pose(tick, pos, rot, sample_id, late_code)) {
          ++stamp_ok_;
          return true;
        }
        uint64_t latest = latest_stamp_tick();
        // latest == tick：runtime 正在寫這一筆（seqlock 奇數）時讀到一半，也再讀一次
        if (latest != 0 && latest <= tick && tick - latest <= 4) {
          const auto until = std::chrono::steady_clock::now() + kStampWait;
          while (std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
            if (read_stamped_pose(tick, pos, rot, sample_id, late_code)) {
              ++stamp_wait_ok_;
              return true;
            }
          }
          latest = latest_stamp_tick();
        }
        uint64_t &counter = latest == 0 ? stamp_miss_none_ : (latest <= tick ? stamp_miss_ahead_ : stamp_miss_behind_);
        ++counter;
        if (stamp_miss_logs_ < 40) {
          ++stamp_miss_logs_;
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] no render pose for tick " << tick << " (latest stamp tick " << latest
                          << (latest == 0 ? ": none yet" : latest < tick ? ": not written yet" : latest == tick ? ": being written" : ": already overwritten") << ")";
        }
        return false;
      }

      // 把配好的一對（或兩隻眼共用的一張）交給編碼端。pull 不到影像時把 slot 還回去。
      bool dual_push(const EyeFrame &first, const EyeFrame *second, const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull) {
        const int conn0 = dual_src_[0];
        const int conn1 = dual_src_[1];
        const uint32_t ring0 = dual_conn_[conn0].ring_id;
        const uint32_t ring1 = dual_conn_[conn1].ring_id;
        auto give_back = [&]() {
          server_->release(conn0, ring0, first.epoch, first.slot);
          if (second != nullptr) {
            server_->release(conn1, ring1, second->epoch, second->slot);
          }
        };
        std::shared_ptr<img_t> img;
        if (!pull(img) || !img) {
          give_back();
          return false;
        }
        auto *vr = dynamic_cast<linux_vr_img_t *>(img.get());
        if (vr == nullptr) {
          give_back();
          return push(std::move(img), false);
        }
        vr->release_all();
        vr->reset_dual();
        vr->server = server_;
        vr->dual = true;
        vr->plan = dual_plan_;
        vr->tick = first.tick;
        vr->holds[0] = {conn0, ring0, first.epoch, first.slot, true};
        if (second != nullptr) {
          vr->holds[1] = {conn1, ring1, second->epoch, second->slot, true};
          vr->eye_hold[0] = 0;
          vr->eye_hold[1] = 1;
          vr->shared_hold = false;
          vr->t_submit_ns = std::min(first.t_submit_ns, second->t_submit_ns);
          vr->t_ready_ns = std::max(first.t_ready_ns, second->t_ready_ns);
          vr->pair_skew_ms = std::abs(std::chrono::duration<double, std::milli>(first.arrived - second->arrived).count());
        } else {
          vr->eye_hold[0] = vr->eye_hold[1] = 0;
          vr->shared_hold = true;
          vr->t_submit_ns = first.t_submit_ns;
          vr->t_ready_ns = first.t_ready_ns;
        }
        video::vr_frame_meta_t meta;
        meta.valid = false;
        meta.frame_id = first.tick;
        meta.present_qpc = first.display_time_ns != 0 ? runtime_ns_to_vr_ticks(first.display_time_ns) : platf::vr_clock_ticks();
        float pos[3] {};
        float rot[4] {0.0f, 0.0f, 0.0f, 1.0f};
        uint32_t sample_id = 0;
        uint32_t late_code = 0;
        if (read_pair_stamp(first.tick, pos, rot, sample_id, late_code)) {
          meta.valid = true;
          meta.echoSampleId = sample_id;
          std::memcpy(meta.pos, pos, sizeof(pos));
          std::memcpy(meta.rot, rot, sizeof(rot));
          meta.flags = VIPLE_VR_FF_POSE_VALID | VIPLE_VR_FF_ECHO_MATCHED;
          // §VR-DUAL-AUTO：一卡一眼同一格（single 的 on_frame 同一條）：回聲樣本的發布時刻，
          // 查不到就不列入延遲統計
          int64_t echo_pub_ns = 0;
          if (tracking_published_ns(sample_id, echo_pub_ns)) {
            meta.echo_published_ns = echo_pub_ns;
          }
        }
        if (tile_w_ > 0) {
          tile_origin(vr->tile_org);
          vr->have_tile_org = true;
        }
        meta.host_phase = note_host_phase(late_code);
        img->vr = meta;
        img->frame_timestamp = std::chrono::steady_clock::now();
        img->width = width;
        img->height = height;
        dual_pushed_ = true;
        const bool pushed = push(std::move(img), true);
        if (pushed) {
          note_capture_pushed();
          health_image(::vr::runtime_health::eye_wait_ns(first.t_submit_ns, first.t_ready_ns), second != nullptr ? ::vr::runtime_health::eye_wait_ns(second->t_submit_ns, second->t_ready_ns) : -1, first.tick);
          rscale_image(first.tick, first.display_time_ns, second != nullptr ? std::min(first.t_submit_ns, second->t_submit_ns) : first.t_submit_ns, ::vr::runtime_health::eye_wait_ns(first.t_submit_ns, first.t_ready_ns),
                       second != nullptr ? ::vr::runtime_health::eye_wait_ns(second->t_submit_ns, second->t_ready_ns) : -1);
        }
        return pushed;
      }

      // §VR-DUAL-TILES、§VR-SINGLE-TILES：這一幀注視點那塊的左上角（兩眼各自，算圖座標）。規則同 Windows driver 的 tile_origin_locked
      // （vr/vr_dual_tiles.h 的 gaze_follow_t）：視線有效且移動超過死區才跟、眨眼留原位、中斷超過 0.5 秒回正前方；
      // 沒協商眼動就固定正前方。每 10 秒印一行。
      void tile_origin(int org[2][2]) {
#if defined(_WIN32)
        // §VR-WIN-RUNTIME：下面的門檻（250 ms、3 秒、gaze_follow_t）都以 ns 計；Windows 的視線到達時刻也是存成 ns（vr_bridge_win.cpp）
        const int64_t now = vr_ticks_to_runtime_ns(platf::vr_clock_ticks());
#else
        const int64_t now = platf::vr_clock_ticks();
#endif
        bool valid = false;
        float tx = 0.0f, ty = 0.0f;
        if (dual_test_.synthetic_gaze) {
          // 測試開關：每 3 秒換一個視線方向（大約 ±17° 水平、±11° 垂直的八個點），驗注視點那塊跟著移與死區
          const int64_t step = now / 3'000'000'000LL;
          const float ang = static_cast<float>(step % 8) * 0.785398f;
          tx = 0.3f * std::cos(ang);
          ty = 0.2f * std::sin(ang);
          valid = true;
          ++gaze_valid_;
        } else if (tile_gaze_) {
          gaze_sample_t gz;
          // 樣本要新（server 收到不超過 250 ms）：頭盔停送時不拿最後一筆一直用
          if (latest_gaze(gz) && now - gz.arrival_ns < 250'000'000LL &&
              ::vr::dual_tiles::gaze_usable(gz.present, gz.conf, gz.age_ms, gz.yaw, gz.pitch)) {
            tx = std::tan(gz.yaw);
            ty = std::tan(gz.pitch);
            valid = true;
          }
          ++(valid ? gaze_valid_ : gaze_stale_);
        }
        float use_tx = 0.0f, use_ty = 0.0f;
        gaze_follow_.update(valid, tx, ty, now, &use_tx, &use_ty);
        for (int e = 0; e < 2; ++e) {
          const ::vr::dual_tiles::origin_t o = ::vr::dual_tiles::gaze_origin(use_tx, use_ty, fov_tan_[e], tile_render_w_, tile_render_h_, tile_w_, tile_h_);
          org[e][0] = o.x;
          org[e][1] = o.y;
          if (o.clamped && valid) {
            ++gaze_clamped_;
          }
        }
        const auto wall = std::chrono::steady_clock::now();
        if (wall - gaze_log_at_ >= 10s) {
          gaze_log_at_ = wall;
          BOOST_LOG(info) << "[VIPLE-VR-GAZE] " << (dual_ ? "dual tiles" : "single encoder tiles") << ": originL=(" << org[0][0] << "," << org[0][1]
                          << ") originR=(" << org[1][0] << "," << org[1][1]
                          << ") of " << tile_render_w_ << "x" << tile_render_h_ << " tile " << tile_w_ << "x" << tile_h_
                          << " gaze=" << (tile_gaze_ ? 1 : 0) << " valid=" << gaze_valid_ << " stale=" << gaze_stale_
                          << " moves=" << gaze_follow_.take_moves() << " clamped=" << gaze_clamped_;
          gaze_valid_ = gaze_stale_ = gaze_clamped_ = 0;
        }
      }

      // 還沒有相符的擷取環時，照協商幀率送等待畫面（純黑）。有環之後不再插幀。
      bool push_pattern_if_idle(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull) {
        if (!push(nullptr, false)) {
          return false;
        }
        bool live = false;
        if (dual_) {
          SharedDual &shared = shared_dual();
          std::lock_guard lock(shared.mu);
          // Hold 也算不 live：照幀率推沒有 slot 的影像，編碼端重送最後一張，串流不會停
          live = shared.applied_plan == shared.plan && shared.applied_ok;
        } else {
          std::lock_guard lock(shared_ring().mu);
          live = shared_ring().slots_live;
        }
        if (live) {
          return true;
        }
        const auto now = std::chrono::steady_clock::now();
        const auto interval = std::chrono::microseconds(1000000 / std::max(live_fps(), 1));
        if (last_pattern_.time_since_epoch().count() != 0 && now - last_pattern_ < interval) {
          return true;
        }
        std::shared_ptr<img_t> img;
        if (!pull(img) || !img) {
          return false;
        }
        if (auto *vr = dynamic_cast<linux_vr_img_t *>(img.get())) {
          vr->release_all();
          vr->reset_dual();
          vr->server = server_;
          vr->hold = false;
          // §VR-DUAL-EYE：沒有 slot 的影像也帶著來源版本，編碼端靠它換到新來源
          vr->dual = dual_;
          vr->plan = dual_plan_;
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
      int primary_conn_ = -1;  ///< 單一編碼器那條路正在用的擷取連線
      bool logged_right_ = false;
      // §VR-DUAL-EYE
      bool dual_ = false;
      DualTest dual_test_;
      int forced_open_failures_ = 0;  ///< §VR-CAP-RETRY：dual-test.conf fail_open 已經假裝失敗幾次
      int open_failed_eye_ = -1;  ///< §DUAL-RULES：最近一次開兩眼編碼器是哪一眼失敗（只有編碼執行緒用）
      int open_failed_device_ = -1;  ///< §VR-DUAL-AV1：最近一次開兩眼編碼器失敗的 CUDA 裝置編號
      std::atomic<bool> capture_ended_ {false};  ///< §VR-CAP-RETRY：capture() 已經返回
      std::atomic<bool> capture_started_ {false};  ///< §DUAL-RULES：capture() 跑過＝這是真的串流，不是編碼器探測
      DualConn dual_conn_[kMaxConns];
      DualMode dual_mode_ = DualMode::Pattern;
      int dual_src_[2] = {-1, -1};  ///< 左、右眼的來源連線（Sbs、Mono 時兩個相同）
      uint64_t dual_plan_ = 0;
      std::string dual_signature_;
      EyePairer pairer_;
      DualModeTracker dual_tracker_;
      // §VR-DUAL-REBUILD-LOG：最後一次配對成功時左眼的形狀、兩眼同時斷開那一刻的形狀
      viple_vr::EyeShape last_pair_shape_ {};
      viple_vr::EyeShape gap_before_ {};
      bool both_gap_open_ = false;
      bool logged_mismatch_ = false;
      uint64_t dual_stray_ = 0;
      bool dual_pushed_ = false;  ///< 剛處理的那個事件有沒有推出影像
      std::chrono::steady_clock::time_point pair_log_at_ {};
      uint64_t pair_logged_pairs_ = 0;
      uint64_t pair_logged_dropped_ = 0;
      // §VR-STAMP-EARLY：這一對的算圖姿態讀取結果（只在擷取事件執行緒用）
      uint64_t stamp_ok_ = 0, stamp_wait_ok_ = 0, stamp_miss_ahead_ = 0, stamp_miss_behind_ = 0, stamp_miss_none_ = 0;
      uint32_t stamp_miss_logs_ = 0;
      bool logged_size_ = false;
      // §VR-DUAL-TILES、§VR-SINGLE-TILES（協商出分塊才有值）
      int tile_w_ = 0;
      int tile_h_ = 0;
      int tile_render_w_ = 0;
      int tile_render_h_ = 0;
      bool tile_gaze_ = false;
      float fov_tan_[2][4] = {};
      ::vr::dual_tiles::gaze_follow_t gaze_follow_ {2000};  ///< 死區 2°（同 Windows 分塊，vr_orchestrator 給 driver 的值）
      uint64_t gaze_valid_ = 0;
      uint64_t gaze_stale_ = 0;
      uint64_t gaze_clamped_ = 0;
      std::chrono::steady_clock::time_point gaze_log_at_ {};
      ::vr::runtime_health::monitor_t health_;  ///< §VR-RUNTIME-HEALTH（只在擷取執行緒用）
      std::chrono::steady_clock::time_point health_log_at_ {};
      // §VR-LATCH-ONTIME（只在擷取執行緒用）
      ::vr::host_phase::image_gate_t phase_gate_;
      uint32_t grid_known_ = 0;  ///< 上一行 10 秒 log 之後，帶著 late code 的影像
      uint32_t grid_off_ = 0;  ///< 其中沒趕上格線的
      ::vr::rscale::sampler_t rscale_;  ///< §VR-RSCALE-RT：只給擷取執行緒用
      int64_t rscale_fed_ns_ = 0;
      int fps_ = 60;
      int live_fps_ = 0;  ///< live_fps() 最近一次的值；0＝這一場沒有換過（擷取執行緒）
      int health_fps_ = 0;  ///< health_ 目前照哪個更新率算（擷取執行緒）
      bool av1_ = false;  ///< §VR-WIN-AV1／§VR-DUAL-AV1：是否出 AV1（只有 Windows runtime 路徑會是 true）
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

  bool dual_encoder_failure(std::string *why) {
    std::lock_guard lock(g_encoder_failure_mu);
    if (g_encoder_failure.empty()) {
      return false;
    }
    if (why) {
      *why = g_encoder_failure;
    }
    return true;
  }

  void reset_dual_encoder_failure() {
    std::lock_guard lock(g_encoder_failure_mu);
    g_encoder_failure.clear();
  }

  bool is_linux_vr_display(const display_t &disp) {
    return dynamic_cast<const display_linux_vr_t *>(&disp) != nullptr;
  }

  std::unique_ptr<encode_device_t> try_make_encode_device(display_t &disp, const video::config_t &config) {
    auto *vr = dynamic_cast<display_linux_vr_t *>(&disp);
    if (vr == nullptr) {
      return nullptr;
    }
    if (vr->dual()) {
      return vr->open_dual_device(config);
    }
    return vr->open_device(config);
  }

  std::unique_ptr<video::encode_session_t> adopt_session(std::unique_ptr<encode_device_t> &device) {
    if (auto *dual = dynamic_cast<linux_vr_dual_device_t *>(device.get())) {
      device.release();
      return std::make_unique<linux_vr_dual_session_t>(std::unique_ptr<linux_vr_dual_device_t>(dual));
    }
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
    if (auto *dual = dynamic_cast<linux_vr_dual_session_t *>(&session)) {
      return dual->encode_one(frame_nr, packets, channel_data, frame_timestamp, vr_meta);
    }
    auto *ours = dynamic_cast<linux_vr_session_t *>(&session);
    if (ours == nullptr) {
      return 1;
    }
    return ours->encode_one(frame_nr, packets, channel_data, frame_timestamp, vr_meta);
  }

  int reconfigure_bitrate_if_ours(video::encode_session_t &session, int bitrate_kbps) {
    if (auto *dual = dynamic_cast<linux_vr_dual_session_t *>(&session)) {
      return dual->reconfigure_bitrate(bitrate_kbps) ? 0 : -1;
    }
    auto *ours = dynamic_cast<linux_vr_session_t *>(&session);
    if (ours == nullptr) {
      return 1;
    }
    return ours->reconfigure_bitrate(bitrate_kbps) ? 0 : -1;
  }

  bool encoder_supports_intra_refresh() {
    return g_intra.load();
  }

  bool dual_test_assume_tiles() {
    return read_dual_test().assume_dual_tiles;
  }

  bool dual_test_encode_offload() {
    return read_dual_test().offload.enabled;
  }

  std::string dual_test_layer_extra() {
    std::string out;
    for (const char c : read_dual_test().layer_extra) {
      out += c == ';' ? '\n' : c;
    }
    if (!out.empty() && out.back() != '\n') {
      out += '\n';
    }
    return out;
  }
}  // namespace platf::linux_vr

#if defined(__linux__)
namespace platf {
  // §REVIEW-1224 P9-4：VR 編碼器探測快取的鍵（宣告與格式在 common.h）。VR 一律由 NvencCuda 編碼，開在 choose_cuda_device()
  // 那張卡；驅動版本與其他顯示卡由 probe_identity.h 一起放進去，任何一項變了就重新探測
  bool vr_probe_adapter_identity(uint32_t, int32_t, std::string &adapter, std::string &gpus) {
    const int device = linux_vr::choose_cuda_device();
    char pci[64] {};
    if (!linux_vr::NvencCuda::device_pci_bus_id(device, pci, sizeof(pci))) {
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] encoder probe cache unavailable: CUDA device " << device << " has no PCI address";
      return false;
    }
    adapter = "cuda" + std::to_string(device) + "@" + pci;
    auto id = probe_identity::for_backend("vr", static_cast<int>(mem_type_e::cuda), adapter);
    if (id.id.empty()) {
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] encoder probe cache unavailable: " << id.why;
      return false;
    }
    gpus = std::move(id.id);
    return true;
  }
}  // namespace platf
#endif
