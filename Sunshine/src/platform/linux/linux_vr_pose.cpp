/**
 * @file src/platform/linux/linux_vr_pose.cpp
 * @brief PalVRPoseV1 seqlock。版面與 palvr_shared.h 的 168 bytes 對齊，不引入那份 Windows 標頭。
 *
 * OpenXR（+X 右、+Y 上、+Z 後）→ 帕魯相機（+X 前、+Y 右、+Z 上），與 palvr.c submit 路徑相同：
 *   pos.x=-oz, pos.y=ox, pos.z=oy
 *   quat.x=rz, quat.y=-rx, quat.z=-ry, quat.w=rw
 */
#include "src/platform/linux/linux_vr_pose.h"

#include "src/platform/linux/vr_linux_log.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace platf::linux_vr {
  namespace {
    constexpr uint32_t kPoseMagic = 0x31525650u;
    constexpr uint32_t kFlagValid = 1u;
    constexpr uint32_t kFlagQuat = 2u;
    constexpr char kPosePath[] = "/dev/shm/viple-palvr-pose";
    constexpr char kRawPath[] = "/dev/shm/viple-openxr-head";
    constexpr char kStampPath[] = "/dev/shm/viple-openxr-stamp";
    constexpr uint32_t kRawMagic = 0x31484F56u;    // 'VOH1'
    constexpr uint32_t kStampMagic = 0x31534F56u;  // 'VOS1'
    constexpr size_t kMapBytes = 4096;

    struct RawHead {
      uint32_t magic;
      uint32_t seq;
      float pos[3];
      float rot[4];
      uint32_t sample_id;
      uint32_t pad;
    };
    struct Stamp {
      uint32_t magic;
      uint32_t seq;
      uint32_t sample_id;
      uint32_t pad;
      uint64_t tick;
      float pos[3];
      float rot[4];
    };
    RawHead *g_raw = nullptr;
    Stamp *g_stamp = nullptr;
    bool g_raw_failed = false;

    template <typename T>
    T *map_file(const char *path, T *&slot, bool &failed) {
      if (slot != nullptr) {
        return slot;
      }
      if (failed) {
        return nullptr;
      }
      int fd = ::open(path, O_RDWR | O_CREAT, 0600);
      if (fd < 0) {
        failed = true;
        return nullptr;
      }
      if (::ftruncate(fd, static_cast<off_t>(kMapBytes)) != 0) {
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
      int fd = ::open(kPosePath, O_RDWR | O_CREAT, 0600);
      if (fd < 0) {
        g_open_failed = true;
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] pose shm open failed";
        return false;
      }
      struct stat st {};
      if (::fstat(fd, &st) != 0) {
        ::close(fd);
        g_open_failed = true;
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] pose shm stat failed";
        return false;
      }
      if (static_cast<size_t>(st.st_size) < kMapBytes) {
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
    }
  }  // namespace

  void set_tracking_open(bool open) {
    g_open.store(open, std::memory_order_release);
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] tracking " << (open ? "open" : "closed");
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

  bool read_stamped_pose(uint64_t tick, float pos[3], float rot[4], uint32_t &sample_id) {
    bool failed = false;
    Stamp *stamp = map_file(kStampPath, g_stamp, failed);
    if (stamp == nullptr || pos == nullptr || rot == nullptr) {
      return false;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
      const uint32_t s1 = std::atomic_ref<uint32_t>(stamp->seq).load(std::memory_order_acquire);
      if (s1 & 1u) {
        continue;
      }
      const uint32_t magic = stamp->magic;
      const uint32_t sid = stamp->sample_id;
      const uint64_t got = stamp->tick;
      float p[3], r[4];
      std::memcpy(p, stamp->pos, sizeof(p));
      std::memcpy(r, stamp->rot, sizeof(r));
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
      return true;
    }
    return false;
  }
}  // namespace platf::linux_vr
