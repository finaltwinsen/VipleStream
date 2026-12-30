/**
 * @file src/platform/linux/linux_vr_pose.cpp
 * @brief PalVRPoseV1 seqlock。版面與 palvr_shared.h 的 168 bytes 對齊，不引入那份 Windows 標頭。
 *
 * OpenXR（+X 右、+Y 上、+Z 後）→ 帕魯相機（+X 前、+Y 右、+Z 上），與 palvr.c submit 路徑相同：
 *   pos.x=-oz, pos.y=ox, pos.z=oy
 *   quat.x=rz, quat.y=-rx, quat.z=-ry, quat.w=rw
 */
#include "src/platform/linux/linux_vr_pose.h"

#include "src/config.h"
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/platform/linux/vr_linux_log.h"
#include "src/platform/common.h"
#include "src/vr/vr_clock.h"
#include "src/vr/vr_dual_tiles.h"
#include "src/vr/vr_runtime_lead.h"
#include "tools/linux_vr/runtime/viple_xr_pace.h"
#include "tools/linux_vr/runtime/viple_xr_track.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#if !defined(_WIN32)
  #include <cerrno>
  #include <fcntl.h>
  #include <sys/mman.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

// §VR-WIN-RUNTIME（異色瞳 Windows M1）：這份在 Windows 也編，只走 §VR-IPC 的三個共享區（ipc_region，vr_win_ipc.cpp 建）。
// 路徑式的檔案（不經 Steam 的開發腳本、舊 runtime）與帕魯的 /dev/shm 在 Windows 不建（map_file／map_pose 一律回失敗）。
// 這裡的時間一律是 runtime 的時鐘（ns）；Windows 的呼叫端（vr_bridge_win.cpp）先把 QPC tick 換成 ns 才交進來。
namespace platf::linux_vr {
  namespace {
    constexpr uint32_t kPoseMagic = 0x31525650u;
    constexpr uint32_t kFlagValid = 1u;
    constexpr uint32_t kFlagQuat = 2u;
    constexpr char kPosePath[] = "/dev/shm/viple-palvr-pose";
    constexpr char kRawPath[] = "/dev/shm/viple-openxr-head";
    constexpr uint32_t kRawMagic = 0x31484F56u;    // 'VOH1'
    constexpr size_t kMapBytes = 4096;

    struct RawHead {
      uint32_t magic;
      uint32_t seq;
      float pos[3];
      float rot[4];
      uint32_t sample_id;
      uint32_t pad;
    };
    using Stamp = viple_xr::StampShm;
    constexpr uint32_t kStampMagic = viple_xr::kStampMagic2;
    RawHead *g_raw = nullptr;
    Stamp *g_stamp = nullptr;
    bool g_raw_failed = false;
    bool g_stamp_failed = false;
    viple_xr::TrackShm *g_track = nullptr;
    bool g_track_failed = false;
    viple_xr::HapticShm *g_haptic = nullptr;
    bool g_haptic_failed = false;
    std::mutex g_track_mu;  // 追蹤樣本（control 執行緒）與協商結果、開關（編排執行緒）都寫同一個 seqlock
    // §VR-DUAL-AUTO：主機端最近發布過的樣本編號與發布時刻（g_track_mu 保護；同 SteamVR
    // bridge 的 recent 範圍）。共享區只有最新一筆，擷取端算延遲時要按 sample_id 回查，
    // 1～2 個週期前的姿態幾乎一定已被覆寫，所以在主機端另留這一份。
    struct recent_pub_t {
      uint32_t sample_id = 0;
      int64_t published_ns = 0;
    };
    inline constexpr std::size_t k_recent_pub = 2048;
    std::array<recent_pub_t, k_recent_pub> g_recent_pub {};
    uint64_t g_recent_pub_head = 0;  // 寫入的總筆數；第 n 筆在 recent_pub[n % k_recent_pub]
    std::atomic<bool> g_cfg_wanted {false};
    uint32_t g_cfg_gen = 0;
    // §VR-HEAD-SMOOTH：場次開始時讀一次設定（持有 g_track_mu 讀寫；每筆樣本的熱路徑不看 config）
    bool g_head_smooth = true;
    int g_head_accel_gain = 70;

    // 擷取 socket 所在的目錄：vr_linux_capture_socket 有設就用它的目錄，否則 $XDG_RUNTIME_DIR/viple-vr。
    // runtime 用自己環境的 $XDG_RUNTIME_DIR/viple-vr 找同一個目錄（跟它找 capture.sock 的規則一樣）。
    std::string shm_dir() {
      const std::string &sock = config::vr.linux_capture_socket;
      if (!sock.empty()) {
        const auto slash = sock.rfind('/');
        if (slash != std::string::npos && slash > 0) {
          return sock.substr(0, slash);
        }
      }
      const char *xdg = std::getenv("XDG_RUNTIME_DIR");
      if (xdg != nullptr && xdg[0] != '\0') {
        return std::string(xdg) + "/viple-vr";
      }
#if !defined(_WIN32)
      // §REVIEW-1215 R033：沒有 XDG_RUNTIME_DIR 時比照 §REVIEW-1213 M9，每個 uid 一個目錄（runtime 與擷取 socket 同一條規則）。
      return "/tmp/viple-vr-" + std::to_string((unsigned long) ::getuid());
#else
      return "/tmp/viple-vr";
#endif
    }

    std::string shm_path(const char *name) {
      const std::string dir = shm_dir();
#if !defined(_WIN32)
      ::mkdir(dir.c_str(), 0700);  // 已存在就算了；上層目錄由使用者（或 XDG_RUNTIME_DIR）提供
#endif
      return dir + "/" + name;
    }

#if !defined(_WIN32)
    // §REVIEW-1213 U058#1：/dev/shm 是全員可建檔的 sticky 目錄。以前 open(O_RDWR|O_CREAT, 0600) 會沿用別人先放好的
    // 檔案或符號連結（0600 只在真的新建時生效），接著無條件 ftruncate＋mmap 寫入：連結指到的檔會被截斷覆寫，
    // 別人先建的 0666 檔則讓其他使用者能改／讀頭部姿態。現在：先 O_EXCL 新建；已存在就 O_NOFOLLOW 重開，
    // 必須是自己擁有的一般檔案才用，並把權限收回 0600。對端（遊戲／runtime，同一個使用者）先建檔的情況照常可用。
    // 回傳 fd（失敗 -1）；size_out 是目前檔案大小。
    int open_owned_shm(const char *path, off_t &size_out) {
      int fd = ::open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
      if (fd < 0 && errno == EEXIST) {
        fd = ::open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
      }
      if (fd < 0) {
        return -1;
      }
      struct stat st {};
      if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] refusing shm file not owned by us (or not a regular file): " << path;
        ::close(fd);
        return -1;
      }
      if ((st.st_mode & 0777) != 0600) {
        (void) ::fchmod(fd, 0600);
      }
      size_out = st.st_size;
      return fd;
    }
#endif

    template <typename T>
    T *map_file(const char *path, T *&slot, bool &failed) {
      if (slot != nullptr) {
        return slot;
      }
      if (failed) {
        return nullptr;
      }
#if defined(_WIN32)
      (void) path;
      failed = true;  // Windows 沒有路徑式的共享檔（見檔頭）
      return nullptr;
#else
      off_t cur_size = 0;
      int fd = open_owned_shm(path, cur_size);  // §REVIEW-1213 U058#1
      if (fd < 0) {
        failed = true;
        return nullptr;
      }
      // 只在不夠大時才放大（以前無條件截成 4096，讀取路徑的 read_stamped_pose 也會截斷）
      if (cur_size < static_cast<off_t>(kMapBytes) && ::ftruncate(fd, static_cast<off_t>(kMapBytes)) != 0) {
        ::close(fd);
        failed = true;
        return nullptr;
      }
      void *mapped = ::mmap(nullptr, kMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      ::close(fd);
      if (mapped == MAP_FAILED) {
        failed = true;
        return nullptr;
      }
      slot = static_cast<T *>(mapped);
      return slot;
#endif
    }

    void write_raw_head(const float pos[3], const float rot[4], uint32_t sample_id) {
      if (!map_file(kRawPath, g_raw, g_raw_failed)) {
        return;
      }
      std::atomic_ref<uint32_t> seq(g_raw->seq);
      seq.fetch_add(1, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
      g_raw->magic = kRawMagic;
      std::memcpy(g_raw->pos, pos, sizeof(g_raw->pos));
      std::memcpy(g_raw->rot, rot, sizeof(g_raw->rot));
      g_raw->sample_id = sample_id;
      g_raw->pad = 0;
      std::atomic_thread_fence(std::memory_order_release);
      seq.fetch_add(1, std::memory_order_release);
    }

#pragma pack(push, 8)
    struct PoseV1 {
      uint32_t magic;
      uint32_t version;
      uint32_t struct_size;
      uint32_t flags;
      uint64_t seq;
      double head_pos_m[3];
      double head_quat[4];
      double head_euler_deg[3];
      double tan_left;
      double tan_right;
      double tan_up;
      double tan_down;
      double ipd_m;
      double fov_deg;
      double world_to_meters;
      uint32_t frame_hint;
      uint32_t reserved;
    };
#pragma pack(pop)

    static_assert(sizeof(PoseV1) == 168, "PalVRPoseV1 must stay 168 bytes");
    static_assert(offsetof(PoseV1, ipd_m) == 136, "ipd_m offset");
    static_assert(offsetof(PoseV1, world_to_meters) == 152, "world_to_meters offset");
    static_assert(offsetof(PoseV1, frame_hint) == 160, "frame_hint offset");
    static_assert(sizeof(PoseV1) <= 256, "pose must not overlap the pong region at offset 256");

    std::atomic<bool> g_open {false};
    std::mutex g_mu;
    PoseV1 *g_pose = nullptr;
    uint64_t g_writes = 0;
    bool g_open_failed = false;

    bool finite3(const float v[3]) {
      return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
    }

    bool finite4(const float v[4]) {
      return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) && std::isfinite(v[3]);
    }

    bool map_pose() {
      if (g_pose != nullptr) {
        return true;
      }
      if (g_open_failed) {
        return false;
      }
#if defined(_WIN32)
      g_open_failed = true;  // 帕魯的 /dev/shm 只在 Linux（Windows 的帕魯走 palvr_bridge_win）
      return false;
#else
      off_t cur_size = 0;
      int fd = open_owned_shm(kPosePath, cur_size);  // §REVIEW-1213 U058#1
      if (fd < 0) {
        g_open_failed = true;
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] pose shm open failed";
        return false;
      }
      if (static_cast<size_t>(cur_size) < kMapBytes) {
        if (::ftruncate(fd, static_cast<off_t>(kMapBytes)) != 0) {
          ::close(fd);
          g_open_failed = true;
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] pose shm truncate failed";
          return false;
        }
      }
      void *mapped = ::mmap(nullptr, kMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      ::close(fd);
      if (mapped == MAP_FAILED) {
        g_open_failed = true;
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] pose shm mmap failed";
        return false;
      }
      g_pose = static_cast<PoseV1 *>(mapped);
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] pose shm mapped bytes=" << kMapBytes;
      return true;
#endif
    }
  }  // namespace

  namespace {
    viple_xr::TrackShm *map_track() {
#if defined(_WIN32)
      return nullptr;  // 只有 §VR-IPC 的共享區（見檔頭）
#endif
      if (g_track == nullptr && !g_track_failed) {
        if (map_file(shm_path("tracking").c_str(), g_track, g_track_failed) != nullptr) {
          // 檔案跨 server 行程沿用。上一個行程若在寫到一半時被收掉，seq 會停在奇數；不修的話這個行程每次寫完
          // 都落在奇數，runtime 永遠讀不到。這裡是唯一的寫入者（呼叫端持有 g_track_mu），接手時補成偶數。
          std::atomic_ref<uint32_t> seq(g_track->seq);
          const bool torn = (seq.load(std::memory_order_relaxed) & 1u) != 0;
          if (torn) {
            seq.fetch_add(1, std::memory_order_release);
          }
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] tracking shm: " << shm_path("tracking") << (torn ? " (repaired odd seqlock left by a previous writer)" : "");
        } else {
          BOOST_LOG(error) << "[VIPLE-VR-LINUX] tracking shm open failed: " << shm_path("tracking");
        }
      }
      return g_track;
    }

    // §VR-IPC：Steam 容器裡的 runtime 讀的 memfd（建不出來是 nullptr）
    viple_xr::TrackShm *ipc_track() {
      return static_cast<viple_xr::TrackShm *>(ipc_region(viple_vr_ipc::kRegionTracking));
    }

    // §VR-RT-PACE：給 runtime 的虛擬 vsync 指令。持有 g_track_mu；每次寫追蹤都一起寫（兩份共享區才不會留著上一場的）
    viple_xr::PaceCmd g_pace {};

    // §ASYM-VRS-GAZE：最新一筆視線（本機給 display 用，也寫進 TrackShm 讓 runtime 匯出給 layer）
    std::mutex g_gaze_mu;
    gaze_sample_t g_gaze;  // 持有 g_gaze_mu

    gaze_sample_t gaze_snapshot() {
      std::lock_guard lk(g_gaze_mu);
      return g_gaze;
    }

    // 視線樣本能不能用：跟影像注視點那塊同一條規則
    bool gaze_tan(const gaze_sample_t &g, float &tx, float &ty) {
      if (g.arrival_ns <= 0 || !::vr::dual_tiles::gaze_usable(g.present, g.conf, g.age_ms, g.yaw, g.pitch)) return false;
      tx = std::tan(g.yaw);
      ty = std::tan(g.pitch);
      return std::isfinite(tx) && std::isfinite(ty);
    }

    // 呼叫端持有 g_track_mu；s.writes 已經更新到這一筆
    void write_gaze_fields(viple_xr::TrackShm &s, const gaze_sample_t &g) {
      float tx = 0.0f, ty = 0.0f;
      const bool valid = gaze_tan(g, tx, ty);
      s.gaze.tx[0] = s.gaze.tx[1] = valid ? tx : 0.0f;
      s.gaze.ty[0] = s.gaze.ty[1] = valid ? ty : 0.0f;
      s.gaze.flags = valid ? viple_xr::kGazeValid : 0u;
      s.gaze.pad = 0;
      s.gaze.arrival_ns = g.arrival_ns;
      s.gaze.writes = s.writes;
    }

    // 呼叫端持有 g_track_mu
    template<typename F>
    void track_write(viple_xr::TrackShm *t, F &&fill) {
      std::atomic_ref<uint32_t> seq(t->seq);
      seq.fetch_add(1, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
      t->magic = viple_xr::kTrackMagic;
      t->version = viple_xr::kTrackVersion;
      fill(*t);
      t->pace = g_pace;
      t->pace.writes = t->writes;  // 對得上＝是認得這一段的 server 寫的（舊 server 接手之後只有 writes 會往前）
      std::atomic_thread_fence(std::memory_order_release);
      seq.fetch_add(1, std::memory_order_release);
    }

    // 兩份都寫：路徑式的檔（不經 Steam 的開發腳本、舊 runtime）與 §VR-IPC 的 memfd。呼叫端持有 g_track_mu。
    // 任一份寫成就回 true。
    template<typename F>
    bool track_write_all(F &&fill) {
      bool any = false;
      if (auto *t = map_track()) {
        track_write(t, fill);
        any = true;
      }
      if (auto *m = ipc_track()) {
        track_write(m, fill);
        any = true;
      }
      return any;
    }

    // ── 震動：runtime 寫環、這條執行緒讀 ──
    std::mutex g_haptic_mu;
    haptic_fn g_haptic_fn;
    std::thread g_haptic_thread;
    std::atomic<bool> g_haptic_run {false};

    void haptic_main() {
      using namespace std::chrono;
      // 兩個環：路徑式的檔（舊 runtime）與 §VR-IPC 的 memfd（容器裡的 runtime）。同一時間通常只有一個在動。
      viple_xr::HapticShm *rings[2] = {
        map_file(shm_path("haptic").c_str(), g_haptic, g_haptic_failed),
        static_cast<viple_xr::HapticShm *>(ipc_region(viple_vr_ipc::kRegionHaptic)),
      };
      if (rings[0] == nullptr && rings[1] == nullptr) {
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] haptic shm open failed";
        return;
      }
      uint64_t tails[2] {};
      for (int r = 0; r < 2; ++r) {
        if (rings[r] != nullptr) {
          tails[r] = std::atomic_ref<uint64_t>(rings[r]->head).load(std::memory_order_acquire);  // 上一場留下的不補送
        }
      }
      uint64_t sent = 0, dropped = 0;
      steady_clock::time_point window[2] {steady_clock::now(), steady_clock::now()};
      uint32_t in_window[2] {};
      int idle_ring = 0;
      while (g_haptic_run.load(std::memory_order_acquire)) {
        int r = -1;
        for (int k = 0; k < 2; ++k) {
          const int c = (idle_ring + k) % 2;
          if (rings[c] != nullptr && std::atomic_ref<uint64_t>(rings[c]->head).load(std::memory_order_acquire) != tails[c]) {
            r = c;
            break;
          }
        }
        if (r < 0) {
          // §REVIEW-1224 P9-6：這裡也跑在 Windows（異色瞳／單顯卡 OpenXR），MinGW 的 sleep_for 至少睡 15.6 ms，震動平均晚 7.8 ms
          platf::short_sleep(2ms);
          continue;
        }
        idle_ring = r ^ 1;
        viple_xr::HapticShm *ring = rings[r];
        uint64_t &tail = tails[r];
        const uint64_t h = std::atomic_ref<uint64_t>(ring->head).load(std::memory_order_acquire);
        if (h - tail > viple_xr::kHapticSlots) {
          dropped += h - tail - viple_xr::kHapticSlots;
          tail = h - viple_xr::kHapticSlots;
        }
        for (; tail != h; ++tail) {
          const viple_xr::HapticEvt e = ring->evt[tail % viple_xr::kHapticSlots];
          if (ring->magic != viple_xr::kHapticMagic || (e.device != 1 && e.device != 2)) {
            ++dropped;
            continue;
          }
          if (!std::isfinite(e.frequency_hz) || !std::isfinite(e.amplitude)) {
            ++dropped;
            continue;
          }
          const int hand = (int) e.device - 1;
          const auto now = steady_clock::now();
          if (now - window[hand] >= 1s) {
            window[hand] = now;
            in_window[hand] = 0;
          }
          if (++in_window[hand] > 200) {
            ++dropped;
            continue;
          }
          haptic_fn fn;
          {
            std::lock_guard lk(g_haptic_mu);
            fn = g_haptic_fn;
          }
          if (fn) {
            fn(e.device, std::min<uint32_t>(e.duration_us, 2'000'000u), std::clamp(e.frequency_hz, 0.0f, 1000.0f), std::clamp(e.amplitude, 0.0f, 1.0f), e.time_ns);
            if (++sent == 1 || (sent % 256) == 0) {
              BOOST_LOG(info) << "[VIPLE-VR-LINUX] haptic n=" << sent << " dropped=" << dropped << " dev=" << e.device << " us=" << e.duration_us << " hz=" << e.frequency_hz
                              << " amp=" << e.amplitude;
            }
          } else {
            ++dropped;
          }
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] haptic reader stop sent=" << sent << " dropped=" << dropped;
    }
    // §DUAL-CTRL-LAG-1214：姿態時刻往前挪 lead＋手過 ctrl_predictor_t（見 src/vr/vr_runtime_lead.h）。持有 g_track_mu
    ::vr::runtime_lead::publisher_t g_lead_pub;
    int64_t g_lead_log_ns = 0;  // 持有 g_track_mu

    /// 現在（runtime 的時鐘，見檔頭）
    int64_t runtime_now_ns() {
      return ::vr::clk::ticks_to_ns(platf::vr_clock_ticks(), platf::vr_clock_frequency());
    }

    bool read_ack_from(Stamp *stamp, viple_xr::PaceAck &out) {
      if (stamp == nullptr) {
        return false;
      }
      viple_xr::PaceAck &a = stamp->pace;
      for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t s1 = std::atomic_ref<uint32_t>(a.seq).load(std::memory_order_acquire);
        if (s1 & 1u) {
          continue;
        }
        std::memcpy(&out, &a, sizeof(out));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (std::atomic_ref<uint32_t>(a.seq).load(std::memory_order_acquire) == s1) {
          return true;
        }
      }
      return false;
    }

    /// runtime 對這一場（epoch）的回報。§VR-IPC 的共享區先，再路徑式的檔；都不是這一場的就回 epoch＝0
    viple_xr::PaceAck read_pace_ack(uint32_t epoch) {
      viple_xr::PaceAck a {};
      if (read_ack_from(static_cast<Stamp *>(ipc_region(viple_vr_ipc::kRegionStamp)), a) && a.epoch == epoch) {
        return a;
      }
      {
        // 自己的對映：g_stamp 由編碼執行緒建立，這裡從別的執行緒進來
        static std::mutex mu;
        static Stamp *file = nullptr;
        static bool failed = false;
        std::lock_guard lk(mu);
        if (read_ack_from(file != nullptr || failed ? file : map_file(shm_path("stamp").c_str(), file, failed), a) && a.epoch == epoch) {
          return a;
        }
      }
      return {};
    }

    viple_xr::PaceCmd pace_snapshot() {
      std::lock_guard lk(g_track_mu);
      return g_pace;
    }

    /// 改指令並馬上寫出去（不等下一筆追蹤）。場次沒開時不寫
    template<typename F>
    bool pace_update(F &&change) {
      std::lock_guard lk(g_track_mu);
      if (!tracking_is_open() || !change(g_pace)) {
        return false;
      }
      return track_write_all([](viple_xr::TrackShm &) {
      });
    }
  }  // namespace

  void pace_ppm(int32_t ppm) {
    pace_update([ppm](viple_xr::PaceCmd &c) {
      viple_xr::pace_set_ppm(c, ppm);
      return true;
    });
  }

  void pace_step(int32_t base_ppm, int32_t burst_ppm, uint32_t burst_us) {
    pace_update([=](viple_xr::PaceCmd &c) {
      viple_xr::pace_set_step(c, base_ppm, burst_ppm, burst_us, runtime_now_ns());
      return true;
    });
  }

  int32_t pace_ppm_now() {
    return viple_xr::pace_ppm_at(pace_snapshot(), runtime_now_ns());
  }

  bool pace_request_refresh(uint32_t mhz) {
    return pace_update([mhz](viple_xr::PaceCmd &c) {
      return viple_xr::pace_set_refresh(c, mhz);
    });
  }

  bool pace_runtime_ready() {
    if (!tracking_is_open()) {
      return false;
    }
    const auto c = pace_snapshot();
    return viple_xr::pace_ready(c, read_pace_ack(c.epoch));
  }

  bool pace_set_stride(uint32_t stride) {
    if (!tracking_is_open()) {
      return false;
    }
    const uint32_t want = std::min(stride, 2u);
    if (pace_snapshot().stride == want) {
      return true;  // 值沒變就不必重寫共享區（pace_open 清成 0 之後這裡會對不上，自動補寫）
    }
    return pace_update([want](viple_xr::PaceCmd &c) {
      viple_xr::pace_set_stride(c, want);
      return true;
    });
  }

  uint32_t pace_requested_mhz() {
    return tracking_is_open() ? pace_snapshot().hz_mhz : 0u;
  }

  uint32_t pace_live_mhz() {
    if (!tracking_is_open()) {
      return 0;
    }
    const auto c = pace_snapshot();
    return viple_xr::pace_live_mhz(c, read_pace_ack(c.epoch));
  }

  void set_tracking_open(bool open) {
    g_open.store(open, std::memory_order_release);
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] tracking " << (open ? "open" : "closed");
    {
      std::lock_guard lk(g_gaze_mu);
      g_gaze = gaze_sample_t {};  // 新的一場／結束：上一場的視線不沿用
    }
    {
      std::lock_guard lk(g_track_mu);
      if (open) {
        g_lead_pub.reset();  // 新的一場：加速度、扳機狀態不沿用
        g_lead_log_ns = 0;
        g_recent_pub = {};  // §VR-DUAL-AUTO：上一場發布過的樣本不留（sample_id 跨場次對不上也不查）
        g_recent_pub_head = 0;
        // §VR-HEAD-SMOOTH：場次開始讀一次；場次中途改設定要到下一場才生效
        g_head_smooth = config::vr.head_smooth;
        g_head_accel_gain = std::clamp(config::vr.head_accel_gain, 0, 100);
        viple_xr::pace_open(g_pace, static_cast<uint64_t>(runtime_now_ns()));  // §VR-RT-PACE：上一場的更新率與修正不沿用（stride 一併清成 0）
      } else {
        g_pace.stride = 0;  // §VR-HALF-STRIDE：場次結束歸零，不把上一場的每兩格放行留給下一場
      }
      track_write_all([open](viple_xr::TrackShm &s) {
        s.session_open = open ? 1u : 0u;
        // §VR-HEAD-SMOOTH：關閉／換場時跟其他欄位一樣清乾淨，不把上一場的加速度留給 runtime
        s.head_acc = viple_xr::HeadAcc {};
        s.head_ang_acc = viple_xr::HeadAngAcc {};
        s.gaze = viple_xr::TrackGaze {};
        if (open) {
          // 新的一場：上一場的姿態與按鍵不沿用（runtime 另外看 arrival_ns 是否過期）
          s.arrival_ns = 0;
          s.flags = 0;
          std::memset(s.input, 0, sizeof(s.input));
        }
      });
    }
    g_cfg_wanted.store(open, std::memory_order_release);
    if (open) {
      if (!g_haptic_run.exchange(true)) {
        g_haptic_thread = std::thread(haptic_main);
      }
    } else if (g_haptic_run.exchange(false)) {
      if (g_haptic_thread.joinable()) {
        g_haptic_thread.join();
      }
    }
  }

  void publish_tracking_sample(const full_sample_t &sample) {
    if (!tracking_is_open() || sample.pose == nullptr || sample.input == nullptr) {
      return;
    }
    viple_xr::TrackPose pose[3];
    viple_xr::TrackInput input[2];
    std::memcpy(pose, sample.pose, sizeof(pose));
    std::memcpy(input, sample.input, sizeof(input));
    for (const auto &p : pose) {
      if (!finite3(p.pos) || !finite4(p.rot) || !finite3(p.lin_vel) || !finite3(p.ang_vel)) {
        return;  // NaN 不進 runtime
      }
    }
    const gaze_sample_t gaze = gaze_snapshot();
    std::lock_guard lk(g_track_mu);
    static uint64_t writes = 0;  // 持有 g_track_mu
    // §DUAL-CTRL-LAG-1214：runtime 的 xrWaitFrame 只往前預測一個週期，畫面卻要約 50 ms 後才在頭盔顯示（雙卡實測手比畫面晚
    // 47～52 ms）。把姿態時刻挪前 lead，runtime 照「要的時刻 − 姿態時刻」外插時頭與兩手就一起多預測 lead；手另外過
    // ctrl_predictor_t（加速度修正、扳機按著的手不預測），和 SteamVR 路徑的 §VR-CTRL-PREDICT 一致。lead＝0（SteamVR 場次）不動
    const uint32_t lead_us = ::vr::runtime_lead::lead_us();
    const int64_t period_ns = ::vr::runtime_lead::period_ns();
    const int64_t pose_time_ns = g_lead_pub.process(pose, input, sample.flags, sample.pose_time_ns, sample.arrival_ns, lead_us, period_ns, sample.space_epoch);
    if (lead_us != 0 && sample.arrival_ns - g_lead_log_ns >= 10'000'000'000ll) {
      if (g_lead_log_ns != 0) {
        const auto st = g_lead_pub.take_stats();
        BOOST_LOG(info) << "[VIPLE-VR-RT-LEAD] 10s: leadUs=" << lead_us << " extrapMs avg=" << (st.samples ? st.e_sum_s / (double) st.samples * 1e3 : 0.0)
                        << " ctrlLagMaxMs=" << st.ctrl_lag_max_s * 1e3 << " accMax=" << st.acc_max << " heldSamples=" << st.held << "/" << st.samples
                        << " headAccMax=" << st.head_acc_max << " headAngAccMax=" << st.head_ang_acc_max << " (§DUAL-CTRL-LAG-1214)";
      } else {
        (void) g_lead_pub.take_stats();
      }
      g_lead_log_ns = sample.arrival_ns;
    }
    const bool wrote = track_write_all([&](viple_xr::TrackShm &s) {
      s.writes++;
      // §VR-HEAD-SMOOTH：加速度寫進 runtime 讀的尾端欄位。其他寫 TrackShm 的路徑（協商結果、pace 指令、開關場次）
      // 不會動 s.writes，所以 head_acc.writes 只在這裡跟著 s.writes 更新就會對得上；場次開關清成 0 時與舊 writes
      // 對不上，runtime 不採用殘值。
      const auto &hacc = g_lead_pub.head_acc();
      for (int i = 0; i < 3; ++i) {
        s.head_acc.lin[i] = hacc.lin[i];
      }
      s.head_acc.gain = g_head_smooth ? static_cast<float>(g_head_accel_gain) / 100.0f : 0.0f;
      s.head_acc.flags = g_head_smooth ? viple_xr::kHeadSmooth : 0u;
      s.head_acc.pad = 0;
      s.head_acc.writes = s.writes;
      const auto &hang = g_lead_pub.head_ang_acc();
      for (int i = 0; i < 3; ++i) {
        s.head_ang_acc.ang[i] = hang.lin[i];
      }
      s.head_ang_acc.flags = g_head_smooth ? viple_xr::kHeadSmooth : 0u;
      s.head_ang_acc.writes = s.writes;
      s.pose_time_ns = pose_time_ns;
      s.arrival_ns = sample.arrival_ns;
      s.sample_id = sample.sample_id;
      s.predict_ns = sample.predict_ns;
      s.space_epoch = sample.space_epoch;
      s.flags = sample.flags;
      std::memcpy(s.pose, pose, sizeof(pose));
      std::memcpy(s.input, input, sizeof(input));
      write_gaze_fields(s, gaze);
    });
    if (!wrote) {
      return;
    }
    // §VR-DUAL-AUTO：寫進共享區成功的這一刻就是發布時刻（runtime 時鐘），記進最近環供擷取端回查
    g_recent_pub[g_recent_pub_head % k_recent_pub] = recent_pub_t {sample.sample_id, runtime_now_ns()};
    ++g_recent_pub_head;
    ++writes;
    if (writes == 1 || (writes % 4096) == 0) {
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] tracking write n=" << writes << " flags=0x" << std::hex << (int) sample.flags << std::dec << " lbtn=0x" << std::hex << input[0].buttons
                      << " rbtn=0x" << input[1].buttons << std::dec << " rpos=" << pose[2].pos[0] << "," << pose[2].pos[1] << "," << pose[2].pos[2];
    }
  }

  bool tracking_published_ns(uint32_t sample_id, int64_t &published_ns) {
    if (sample_id == 0) {
      return false;
    }
    // 持 g_track_mu 回查：寫入端在同一把鎖下寫進環（每筆追蹤的臨界區很短），
    // 擷取端每張找一次、找到的都在最近幾筆（由新到舊掃，命中即停）
    std::lock_guard lk(g_track_mu);
    const int64_t now = runtime_now_ns();
    const uint64_t count = std::min<uint64_t>(g_recent_pub_head, k_recent_pub);
    for (uint64_t i = 1; i <= count; ++i) {
      const recent_pub_t &e = g_recent_pub[(g_recent_pub_head - i) % k_recent_pub];
      if (e.published_ns <= 0) {
        continue;
      }
      if (now - e.published_ns > 2'000'000'000LL) {
        break;  // 環由新到舊、時刻單調：再舊的都超過 2 秒（同 SteamVR bridge 的範圍）
      }
      if (e.sample_id == sample_id) {
        published_ns = e.published_ns;
        return true;
      }
    }
    return false;
  }

  bool session_config_wanted() {
    return g_cfg_wanted.load(std::memory_order_acquire);
  }

  void publish_gaze(const gaze_sample_t &gaze) {
    {
      std::lock_guard lk(g_gaze_mu);
      g_gaze = gaze;
    }
    if (!tracking_is_open()) return;
    std::lock_guard lk(g_track_mu);
    track_write_all([&](viple_xr::TrackShm &s) {
      write_gaze_fields(s, gaze);
    });
  }

  bool latest_gaze(gaze_sample_t &out) {
    std::lock_guard lk(g_gaze_mu);
    out = g_gaze;
    return g_gaze.arrival_ns != 0;
  }

  void publish_session_config(const session_cfg_t &cfg) {
    std::lock_guard lk(g_track_mu);
    if (++g_cfg_gen == 0) {
      ++g_cfg_gen;
    }
    const uint32_t gen = g_cfg_gen;
    const bool wrote = track_write_all([&](viple_xr::TrackShm &s) {
      s.eye_width = cfg.eye_width;
      s.eye_height = cfg.eye_height;
      s.hz = cfg.hz;
      std::memcpy(s.fov_tan, cfg.fov_tan, sizeof(s.fov_tan));
      s.ipd_m = cfg.ipd_m;
      s.play_area_cm = ((uint32_t) cfg.play_w_cm << 16) | (uint32_t) cfg.play_d_cm;
      s.cfg_gen = gen;
    });
    // §REVIEW-1215 R007：兩份共享區都寫不進去時不可清掉 wanted，否則整場不再重試協商結果。
    if (!wrote) {
      BOOST_LOG(warning) << "[VIPLE-VR-LINUX] session config not written (no shared region); will retry";
      return;
    }
    g_cfg_wanted.store(false, std::memory_order_release);
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] session config -> runtime: eye=" << cfg.eye_width << "x" << cfg.eye_height << " hz=" << cfg.hz << " fovTanL=[" << cfg.fov_tan[0][0] << ","
                    << cfg.fov_tan[0][1] << "," << cfg.fov_tan[0][2] << "," << cfg.fov_tan[0][3] << "] fovTanR=[" << cfg.fov_tan[1][0] << "," << cfg.fov_tan[1][1] << ","
                    << cfg.fov_tan[1][2] << "," << cfg.fov_tan[1][3] << "] ipd_m=" << cfg.ipd_m;
  }

  void set_haptic_handler(haptic_fn fn) {
    std::lock_guard lk(g_haptic_mu);
    g_haptic_fn = std::move(fn);
  }

  bool tracking_is_open() {
    return g_open.load(std::memory_order_acquire);
  }

  void publish_openxr_pose(const float pos[3], const float rot[4], uint32_t frame_hint) {
    if (!tracking_is_open() || pos == nullptr || rot == nullptr) {
      return;
    }
    if (!finite3(pos) || !finite4(rot)) {
      return;
    }
    write_raw_head(pos, rot, frame_hint);

    const double px = -static_cast<double>(pos[2]);
    const double py = static_cast<double>(pos[0]);
    const double pz = static_cast<double>(pos[1]);
    const double qx = static_cast<double>(rot[2]);
    const double qy = -static_cast<double>(rot[0]);
    const double qz = -static_cast<double>(rot[1]);
    const double qw = static_cast<double>(rot[3]);
    if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) || !std::isfinite(qx) || !std::isfinite(qy) || !std::isfinite(qz) || !std::isfinite(qw)) {
      return;
    }

    // 帕魯相機 +X 前、+Y 右、+Z 上。用轉過的四元數轉 +X，取出 yaw／pitch。roll 留給四元數。
    const double fx = 1.0 - 2.0 * (qy * qy + qz * qz);
    const double fy = 2.0 * (qw * qz + qx * qy);
    const double fz = 2.0 * (-qw * qy + qx * qz);
    const double yaw = std::atan2(fy, fx) * (180.0 / 3.14159265358979323846);
    const double pitch = std::atan2(fz, std::hypot(fx, fy)) * (180.0 / 3.14159265358979323846);

    std::lock_guard lock(g_mu);
    if (!map_pose()) {
      return;
    }
    std::atomic_ref<uint64_t> seq(g_pose->seq);
    seq.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    g_pose->magic = kPoseMagic;
    g_pose->version = 1;
    g_pose->struct_size = static_cast<uint32_t>(sizeof(PoseV1));
    g_pose->flags = kFlagValid | kFlagQuat;
    g_pose->head_pos_m[0] = px;
    g_pose->head_pos_m[1] = py;
    g_pose->head_pos_m[2] = pz;
    g_pose->head_quat[0] = qx;
    g_pose->head_quat[1] = qy;
    g_pose->head_quat[2] = qz;
    g_pose->head_quat[3] = qw;
    g_pose->head_euler_deg[0] = pitch;
    g_pose->head_euler_deg[1] = yaw;
    g_pose->head_euler_deg[2] = 0.0;
    g_pose->tan_left = 0;
    g_pose->tan_right = 0;
    g_pose->tan_up = 0;
    g_pose->tan_down = 0;
    g_pose->ipd_m = 0.063;
    g_pose->fov_deg = 0;
    g_pose->world_to_meters = 100.0;
    g_pose->frame_hint = frame_hint;
    g_pose->reserved = 0;

    std::atomic_thread_fence(std::memory_order_release);
    seq.fetch_add(1, std::memory_order_release);
    ++g_writes;
    if (g_writes == 1 || (g_writes % 512) == 0) {
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] pose write n=" << g_writes << " hint=" << frame_hint << " yaw_deg=" << yaw;
    }
  }

  namespace {
    bool read_stamp_from(Stamp *stamp, uint64_t tick, float pos[3], float rot[4], uint32_t &sample_id, uint32_t &late_code);
  }

  bool read_stamped_pose(uint64_t tick, float pos[3], float rot[4], uint32_t &sample_id, uint32_t &late_code) {
    if (pos == nullptr || rot == nullptr) {
      return false;
    }
    // §VR-IPC 的 memfd 先（Steam 容器裡的 runtime 寫這份），再路徑式的檔（不經 Steam 的開發腳本）
    if (read_stamp_from(static_cast<Stamp *>(ipc_region(viple_vr_ipc::kRegionStamp)), tick, pos, rot, sample_id, late_code)) {
      return true;
    }
    return read_stamp_from(g_stamp != nullptr ? g_stamp : map_file(shm_path("stamp").c_str(), g_stamp, g_stamp_failed), tick, pos, rot, sample_id, late_code);
  }

  uint64_t latest_stamp_tick() {
    Stamp *st = static_cast<Stamp *>(ipc_region(viple_vr_ipc::kRegionStamp));
    if (st == nullptr) {
      st = g_stamp != nullptr ? g_stamp : map_file(shm_path("stamp").c_str(), g_stamp, g_stamp_failed);
    }
    if (st == nullptr) {
      return 0;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
      const uint32_t s1 = std::atomic_ref<uint32_t>(st->seq).load(std::memory_order_acquire);
      if (s1 & 1u) {
        continue;
      }
      const uint64_t t = st->tick;
      std::atomic_thread_fence(std::memory_order_acquire);
      if (std::atomic_ref<uint32_t>(st->seq).load(std::memory_order_acquire) == s1) {
        return t;
      }
    }
    return 0;
  }

  namespace {
    bool read_stamp_from(Stamp *stamp, uint64_t tick, float pos[3], float rot[4], uint32_t &sample_id, uint32_t &late_code) {
    if (stamp == nullptr) {
      return false;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
      const uint32_t s1 = std::atomic_ref<uint32_t>(stamp->seq).load(std::memory_order_acquire);
      if (s1 & 1u) {
        continue;
      }
      const uint32_t magic = stamp->magic;
      uint32_t sid = stamp->sample_id;
      uint32_t late = stamp->late_code;
      uint64_t got = stamp->tick;
      float p[3], r[4];
      std::memcpy(p, stamp->pos, sizeof(p));
      std::memcpy(r, stamp->rot, sizeof(r));
      if (got != tick && stamp->hist_n == viple_xr::kStampHist) {
        // 最新那一筆已經是別的幀（讀得晚，或兩張卡各自擷取的幀晚到）：找最近幾幀留下的那一份
        const viple_xr::StampEntry &he = stamp->hist[tick % viple_xr::kStampHist];
        got = he.tick;
        sid = he.sample_id;
        late = he.late_code;
        std::memcpy(p, he.pos, sizeof(p));
        std::memcpy(r, he.rot, sizeof(r));
      }
      std::atomic_thread_fence(std::memory_order_acquire);
      const uint32_t s2 = std::atomic_ref<uint32_t>(stamp->seq).load(std::memory_order_acquire);
      if (s1 != s2 || magic != kStampMagic || got != tick) {
        continue;
      }
      if (!std::isfinite(r[0]) || !std::isfinite(r[1]) || !std::isfinite(r[2]) || !std::isfinite(r[3])) {
        return false;
      }
      std::memcpy(pos, p, sizeof(p));
      std::memcpy(rot, r, sizeof(r));
      sample_id = sid;
      late_code = late;
      return true;
    }
    return false;
    }
  }  // namespace
}  // namespace platf::linux_vr
