// §VR-XR-PORT（2026-12-08）viple_vr_recv_win —— Windows 上 server 端的測試替身（對應 Linux 的 viple_vr_recv，但不編碼）。
//
// 做 server 在一場 VR 期間對 runtime 做的事，讓 viple_openxr.dll 不用真的 server 也能整條驗：
//   - 控制通道：建 named pipe viplestream-vr-<工作階段>（../common/viple_vr_ipc_win32.h），收 Hello、回 Session
//     （每眼尺寸、更新率、擷取 pipe 名稱）並把 tracking／stamp／haptic 三個共享區複製進 runtime 行程
//     （tracking 只給 FILE_MAP_READ，對應 Linux 的唯讀 seal）。
//   - tracking：每 5 ms 寫一次固定的頭部姿態（pos 0.1,1.55,-0.2、繞 Y 轉 30 度、速度 0）與協商結果；測試程式讀回比對。
//     --track-script ctl：另外寫兩手（左 grip (-0.25,1.0,-0.3) 不轉、右 grip (0.3,1.1,-0.35) 繞 Y -20 度，速度 0）與按鍵，
//     按鍵每秒換一組（write_ctl_state 的 S0..S3），讓 OpenVR／OpenXR 測試程式核對手把姿態、左右對應與輸入。
//   - 擷取通道：建 pipe viplestream-vr-<工作階段>-cap（VXR1，../runtime/viple_xr_proto.h）。收 InitMsg 與三個 OPAQUE_WIN32
//     記憶體 handle（runtime 送的是它行程裡的值，這裡用 PROCESS_DUP_HANDLE 複製過來），用純 Vulkan 匯入成跟 runtime
//     一樣參數的影像；每則 FrameMsg 回 AckMsg。每 --verify-every 幀把那一格讀回（compute shader 取樣 → buffer），
//     從測試圖樣的條碼解出幀號與眼別，逐位元組比對整張（../probe/viple_xr_test_pattern.h），也可以存成 PPM。
//   - 每秒印一行：這一秒收到幾幀、累計核對結果、stamp 裡最新的 tick。
// 不需要 CUDA／NVENC。session 結束（runtime 斷線）後繼續等下一條連線（OpenComposite 會砍掉 session 再重建）。
//
// §VR-DUALGPU-WIN（2026-12-08，W4）異色瞳 layer（../dualgpu，VkLayer_viple_dualgpu.dll）：
//   - --layer-mode dual：Session 的 layer_mode 給 Dual（沒有 LayerProfile），layer 照環境變數 VIPLE_MIRROR_*（開發用法）；
//     預設 off＝layer 一律直通。--layer-capture 另外帶 kSessionLayerCapture：分眼成立時 runtime 不自己擷取，由 layer 擷取。
//   - 擷取連線可以同時有好幾條（每條一個執行緒）。vxr1x2：layer 每眼一條 VXR1 連線，InitMsg.reserved 是
//     version 1｜source PresentLayer｜layout SeparateEyes｜bit16 眼別（同 server 的 vr_linux_capture.h pack_reserved）；
//     那一張只有一眼，整張照那一眼核對，同一個 tick 兩眼的條碼幀號也要相同（pair）。
//     兩條連線的 device_uuid 可以是同一張卡（開發用的「同一張卡開兩個裝置」）或不同卡：每個 uuid 一個 VkDevice。
//     匯入參數照擷取端：source PresentLayer＝layer 的擷取環（usage TRANSFER_DST｜SAMPLED），否則是 runtime 的（多 COLOR_ATTACHMENT）。
//
// 用法：viple_vr_recv_win [--eye WxH] [--hz N] [--seconds N] [--out DIR] [--verify-every N] [--dump N] [--ignore-alpha] [--track-script hmd|ctl|ctlview]
//                         [--layer-mode off|dual] [--layer-capture] [--layer-profile FILE] [--expect-x2]
// 結束碼：0＝有核對過的幀而且全部相符（--expect-x2：還要兩眼都核對過、pair 全部相符）。
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/viple_vr_ipc.h"
#include "../probe/viple_xr_test_pattern.h"
#include "../runtime/viple_xr_platform.h"
#include "../runtime/viple_xr_proto.h"
#include "../runtime/viple_xr_track.h"

namespace ipc = viple_vr_ipc;
namespace plat = viple_xr::plat;
using viple_xr::kSlots;

namespace {

  const uint32_t kReadbackSpv[] =
#include "readback_comp.inc"
    ;

  std::mutex g_log_m;

  void logf(const char *fmt, ...) {
    std::lock_guard lk(g_log_m);
    fputs("[VIPLE-VR-RECV] ", stdout);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
  }

  struct Opts {
    uint32_t eye_w = 2160, eye_h = 2160;
    double hz = 90.0;
    int seconds = 30;
    std::string out = ".";
    uint32_t verify_every = 45;
    uint32_t dump = 2;  // 每條連線最多存幾幀（PPM）
    bool ignore_alpha = false;
    bool track_ctl = false;  // --track-script ctl：也寫兩手的姿態與按鍵
    bool track_view = false;  // --track-script ctlview：按鍵同 ctl，但兩手放在頭前方的視野裡（看遊戲畫面上的手把用）
    uint32_t layer_mode = 0;  // viple_vr_ipc::LayerMode（--layer-mode）
    std::string layer_profile;  // --layer-profile <檔案>：KEY=VALUE 每行一個，像 server 一樣下發給 layer（不用環境變數）
    bool has_layer_profile = false;
    bool layer_capture = false;  // --layer-capture
    bool expect_x2 = false;  // --expect-x2
  } O;

  std::atomic<bool> g_stop {false};
  uint32_t g_session_id = 0;

  // ---------------------------------------------------------------- 共享區與 tracking

  ipc::PlatformHandle g_region[ipc::kRegionCount] {};
  void *g_view[ipc::kRegionCount] {};

  void set_pose(viple_xr::TrackPose &p, float x, float y, float z, double yaw_deg) {
    p.pos[0] = x, p.pos[1] = y, p.pos[2] = z;
    p.rot[0] = 0, p.rot[1] = (float) std::sin(yaw_deg * M_PI / 360.0), p.rot[2] = 0, p.rot[3] = (float) std::cos(yaw_deg * M_PI / 360.0);
    for (int i = 0; i < 3; i++) p.lin_vel[i] = p.ang_vel[i] = 0;
  }

  // --track-script ctl 的按鍵：第 n 組（每秒換一組，S0..S3 循環）。測試程式照同一份表核對。
  //   S0：都沒按
  //   S1：右 A＋扳機全按；左搖桿 (0.5,-0.5)
  //   S2：左 X＋Y＋握把全按、扳機 0.5（低於按下門檻）；右 B＋搖桿按下、搖桿 (-1,0)
  //   S3：左選單鍵；右握把 0.75
  void write_ctl_state(viple_xr::TrackShm *t, uint32_t n) {
    using namespace viple_xr;
    for (TrackInput &in : t->input) {
      in = {};
      in.flags = kCtrlActive;
      in.battery = 100;
    }
    TrackInput &L = t->input[0], &R = t->input[1];
    switch (n % 4) {
      case 1:
        R.buttons = kBtnA | kBtnTrigger;
        R.trigger = 65535;
        L.stick_x = 16384, L.stick_y = -16384;
        break;
      case 2:
        L.buttons = kBtnA | kBtnB | kBtnGrip;
        L.grip = 65535;
        L.trigger = 32768;
        R.buttons = kBtnB | kBtnThumbstick;
        R.stick_x = -32767;
        break;
      case 3:
        L.buttons = kBtnMenu;
        R.grip = 49151;
        break;
      default:
        break;
    }
  }

  void track_writer() {
    auto *t = (viple_xr::TrackShm *) g_view[ipc::kRegionTracking];
    uint32_t sample = 0;
    const int64_t t0 = plat::mono_ns();
    if (O.track_ctl) logf("track: 也寫兩手姿態與按鍵（每秒換一組 S0..S3）");
    while (!g_stop.load()) {
      __atomic_fetch_add(&t->seq, 1u, __ATOMIC_RELAXED);
      __atomic_thread_fence(__ATOMIC_RELEASE);
      t->magic = viple_xr::kTrackMagic;
      t->version = viple_xr::kTrackVersion;
      t->session_open = 1;
      t->writes++;
      const int64_t now = plat::mono_ns();
      t->pose_time_ns = now;
      t->arrival_ns = now;
      t->sample_id = ++sample;
      t->flags = viple_xr::kTrkHmd;
      set_pose(t->pose[0], 0.1f, 1.55f, -0.2f, 30.0);
      if (O.track_ctl) {
        t->flags |= viple_xr::kTrkLeft | viple_xr::kTrkRight;
        if (O.track_view) {
          // 頭 (0.1,1.55,-0.2) 繞 Y 轉 30 度：前方 (-sin,0,-cos)、右方 (cos,0,-sin)；手在前 0.45 m、下 0.25 m、左右 0.18 m
          const double a = 30.0 * M_PI / 180.0;
          const float fx = (float) -std::sin(a), fz = (float) -std::cos(a), rx = (float) std::cos(a), rz = (float) -std::sin(a);
          const float cx = 0.1f + 0.45f * fx, cz = -0.2f + 0.45f * fz;
          set_pose(t->pose[1], cx - 0.18f * rx, 1.30f, cz - 0.18f * rz, 30.0);
          set_pose(t->pose[2], cx + 0.18f * rx, 1.30f, cz + 0.18f * rz, 30.0);
        } else {
          set_pose(t->pose[1], -0.25f, 1.0f, -0.3f, 0.0);
          set_pose(t->pose[2], 0.3f, 1.1f, -0.35f, -20.0);
        }
        write_ctl_state(t, (uint32_t) ((now - t0) / 1000000000ll));
      }
      t->cfg_gen = 1;
      t->eye_width = O.eye_w;
      t->eye_height = O.eye_h;
      t->hz = (uint32_t) std::lround(O.hz);
      for (int e = 0; e < 2; e++)
        for (int i = 0; i < 4; i++) t->fov_tan[e][i] = 1.0f;
      t->ipd_m = 0.064f;
      __atomic_thread_fence(__ATOMIC_RELEASE);
      __atomic_fetch_add(&t->seq, 1u, __ATOMIC_RELEASE);
      plat::sleep_ms(5);
    }
  }

  // stamp（runtime 寫）最新一筆的 tick；寫到一半就回上一次的值
  uint64_t read_stamp_tick() {
    static uint64_t last = 0;
    auto *s = (const viple_xr::StampShm *) g_view[ipc::kRegionStamp];
    const uint32_t a = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    if (a & 1u) return last;
    const uint64_t tick = s->tick;
    const uint32_t magic = s->magic;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_ACQUIRE) != a || magic != viple_xr::kStampMagic2) return last;
    last = tick;
    return tick;
  }

  // ---------------------------------------------------------------- 控制通道（server 端）

  void control_thread() {
    std::wstring me;
    ipc::current_user_sid(&me);
    ipc::Listener L;
    std::string err;
    const std::string name = ipc::control_name(g_session_id);
    if (!ipc::listen_pipe(name, me, g_session_id, L, &err)) {
      logf("ERROR control: listen %s: %s", name.c_str(), err.c_str());
      g_stop = true;
      return;
    }
    logf("control: listening on pipe %s", name.c_str());
    std::vector<ipc::Conn> conns;
    uint32_t generation = 0;
    while (!g_stop.load()) {
      // 已連上的 runtime 斷線了沒（runtime 關 instance 不一定關控制連線；行程結束才會斷）
      for (size_t i = conns.size(); i-- > 0;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(conns[i].pipe, nullptr, 0, nullptr, &avail, nullptr)) {
          logf("control: pid %lu disconnected", (unsigned long) conns[i].peer_pid);
          ipc::close_conn(conns[i]);
          conns.erase(conns.begin() + (std::ptrdiff_t) i);
        } else if (avail > 0) {
          // 連線上有訊息：目前只有 layer 會送 LayerReport，解碼後記 log（SplitStats 另外印欄位）
          alignas(8) unsigned char rb[256];
          ipc::PlatformHandle rh[ipc::kMaxHandles];
          int rn = 0;
          const std::ptrdiff_t m = ipc::recv_msg(conns[i], rb, sizeof(rb), rh, ipc::kMaxHandles, &rn, 50);
          for (int k = 0; k < rn; k++) ipc::close_handle(rh[k]);
          ipc::LayerReport lr {};
          if (m > 0 && ipc::decode_layer_report(rb, (size_t) m, lr) == ipc::Decode::Ok) {
            const std::string detail = ipc::field_str(lr.detail, sizeof(lr.detail));
            if (lr.state == (uint32_t) ipc::LayerState::SplitStats) {
              uint32_t sp = 0, og = 0, dpf = 0;
              ipc::split_stats_fields(lr, &sp, &og, &dpf);
              logf("[VIPLE-VR-RECV] layer split-stats split=%u side=%u draws=%u pid=%u detail='%s'", sp, og, dpf, lr.pid, detail.c_str());
            } else {
              logf("[VIPLE-VR-RECV] layer report state=%u reason=%u pid=%u detail='%s'", lr.state, lr.reason, lr.pid, detail.c_str());
            }
          }
        }
      }
      ipc::Conn c;
      if (!ipc::accept_pipe(L, c, 200, &err)) {
        if (GetLastError() != ERROR_TIMEOUT) logf("control: accept: %s", err.c_str());
        continue;
      }
      alignas(8) unsigned char buf[256];
      ipc::PlatformHandle hs[ipc::kMaxHandles];
      int nh = 0;
      const std::ptrdiff_t n = ipc::recv_msg(c, buf, sizeof(buf), hs, ipc::kMaxHandles, &nh, 2000);
      for (int i = 0; i < nh; i++) ipc::close_handle(hs[i]);
      ipc::Hello hello {};
      uint16_t peer_ver = 0;
      const ipc::Decode d = n > 0 ? ipc::decode_hello(buf, (size_t) n, hello, &peer_ver) : ipc::Decode::TooShort;
      ipc::Session s {};
      s.h = ipc::make_header(ipc::MsgType::Session, sizeof(s));
      s.server_pid = plat::process_id();
      ipc::copy_str(s.build, sizeof(s.build), "w2-recv-test");
      if (d == ipc::Decode::VersionMismatch) {
        s.status = (uint32_t) ipc::Status::VersionMismatch;
        ipc::send_msg(c, &s, sizeof(s), nullptr, 0);
        logf("control: pid %lu ipc version %u != ours %u -> rejected", (unsigned long) c.peer_pid, peer_ver, ipc::kVersion);
        ipc::close_conn(c);
        continue;
      }
      if (d != ipc::Decode::Ok) {
        logf("control: bad hello from pid %lu: %s", (unsigned long) c.peer_pid, ipc::decode_name(d));
        ipc::close_conn(c);
        continue;
      }
      s.status = (uint32_t) ipc::Status::Ok;
      s.generation = ++generation;
      s.eye_width = O.eye_w;
      s.eye_height = O.eye_h;
      s.hz_milli = (uint32_t) std::lround(O.hz * 1000.0);
      s.layer_mode = O.layer_mode;
      s.flags = O.layer_capture ? ipc::kSessionLayerCapture : 0u;
      const bool give_profile = O.has_layer_profile && hello.role == (uint32_t) ipc::Role::Layer;
      if (give_profile) s.flags |= ipc::kSessionLayerProfile;
      s.region_bytes = ipc::kRegionBytes;
      ipc::copy_str(s.capture_name, sizeof(s.capture_name), ipc::capture_name(g_session_id).c_str());
      bool sent;
      if (hello.role == (uint32_t) ipc::Role::Runtime) {
        s.region_mask = ipc::kAllRegions;
        // tracking 只給讀（runtime 不能寫 server 的追蹤資料）；stamp、haptic 要讓 runtime 寫
        const uint32_t access[ipc::kRegionCount] = {ipc::kAccessRegionRead, ipc::kAccessRegionReadWrite, ipc::kAccessRegionReadWrite};
        sent = ipc::send_msg(c, &s, sizeof(s), g_region, ipc::kRegionCount, access);
      } else {
        sent = ipc::send_msg(c, &s, sizeof(s), nullptr, 0);
        if (sent && give_profile) {
          // 跟 server 一樣：Session 之後緊接著一則 LayerProfile
          ipc::LayerProfile lp;
          sent = ipc::make_layer_profile(O.layer_profile, lp) && ipc::send_msg(c, &lp, sizeof(lp), nullptr, 0);
          if (sent) logf("control: layer profile sent to pid %lu (%zu bytes)", (unsigned long) c.peer_pid, O.layer_profile.size());
        }
      }
      if (!sent) {
        logf("control: send session to pid %lu failed: %s", (unsigned long) c.peer_pid, ipc::last_error_str().c_str());
        ipc::close_conn(c);
        continue;
      }
      logf("control: role=%u pid=%u appid=%u build='%s' -> session gen=%u eye=%ux%u hz=%.3f regions=0x%x capture=%s", hello.role, hello.pid, hello.steam_appid,
        ipc::field_str(hello.build, sizeof(hello.build)).c_str(), s.generation, s.eye_width, s.eye_height, s.hz_milli / 1000.0, s.region_mask,
        ipc::field_str(s.capture_name, sizeof(s.capture_name)).c_str());
      conns.push_back(c);
    }
    for (ipc::Conn &c : conns) ipc::close_conn(c);
    ipc::close_listener(L);
  }

  // ---------------------------------------------------------------- Vulkan（匯入與讀回）

  VkInstance g_inst = VK_NULL_HANDLE;

  // 一張卡（InitMsg.device_uuid）一個 VkDevice。擷取連線各有自己的執行緒：讀回（cb／fence／queue）用 mu 排隊
  struct Vk {
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkQueue q = VK_NULL_HANDLE;
    uint8_t uuid[16] {};
    std::string name;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    std::mutex mu;
  };

  std::mutex g_devs_m;
  std::vector<std::unique_ptr<Vk>> g_devs;

  uint32_t find_mem(const Vk &V, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(V.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
  }

  bool vk_instance() {
    VkApplicationInfo ai {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "viple_vr_recv_win";
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    const VkResult r = vkCreateInstance(&ici, nullptr, &g_inst);
    if (r != VK_SUCCESS) logf("ERROR vkCreateInstance %d", (int) r);
    return r == VK_SUCCESS;
  }

  // 每個 descriptor pool 放得下幾條連線的環（每條 kSlots 個 set）；同一張卡上同時有兩條（vxr1x2 的同一張卡）再加上重連
  constexpr uint32_t kRingsPerDevice = 8;

  void vk_device_destroy(Vk &V);

  bool vk_device_init(Vk &V) {
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(V.phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qp(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(V.phys, &nq, qp.data());
    V.qf = UINT32_MAX;
    for (uint32_t i = 0; i < nq && V.qf == UINT32_MAX; i++)
      if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) V.qf = i;
    if (V.qf == UINT32_MAX) {
      logf("ERROR vk_device_init: 沒有 compute queue family");
      return false;
    }
    auto fail = [&]() {
      vk_device_destroy(V);  // §REVIEW-1215 R032：任何一步失敗都要回收已建立的 VkDevice／物件，不能只 return false
      return false;
    };
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = V.qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *exts[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME};
    VkDeviceCreateInfo dci {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = exts;
    VkResult r = vkCreateDevice(V.phys, &dci, nullptr, &V.dev);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateDevice %d", (int) r);
      V.dev = VK_NULL_HANDLE;
      return false;
    }
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);
    VkCommandPoolCreateInfo cpi {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = V.qf;
    r = vkCreateCommandPool(V.dev, &cpi, nullptr, &V.pool);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateCommandPool %d", (int) r);
      return fail();
    }
    VkCommandBufferAllocateInfo cai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = V.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    r = vkAllocateCommandBuffers(V.dev, &cai, &V.cb);
    if (r != VK_SUCCESS) {
      logf("ERROR vkAllocateCommandBuffers %d", (int) r);
      return fail();
    }
    VkFenceCreateInfo fci {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    r = vkCreateFence(V.dev, &fci, nullptr, &V.fence);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateFence %d", (int) r);
      return fail();
    }
    VkSamplerCreateInfo sci {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.unnormalizedCoordinates = VK_FALSE;
    r = vkCreateSampler(V.dev, &sci, nullptr, &V.sampler);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateSampler %d", (int) r);
      return fail();
    }
    VkDescriptorSetLayoutBinding b[2] {};
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    b[1].binding = 1;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[1].descriptorCount = 1;
    b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dli {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 2;
    dli.pBindings = b;
    r = vkCreateDescriptorSetLayout(V.dev, &dli, nullptr, &V.dsl);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateDescriptorSetLayout %d", (int) r);
      return fail();
    }
    VkPushConstantRange pcr {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pli {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &V.dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    r = vkCreatePipelineLayout(V.dev, &pli, nullptr, &V.pl);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreatePipelineLayout %d", (int) r);
      return fail();
    }
    VkShaderModuleCreateInfo smi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kReadbackSpv);
    smi.pCode = kReadbackSpv;
    VkShaderModule sm = VK_NULL_HANDLE;
    r = vkCreateShaderModule(V.dev, &smi, nullptr, &sm);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateShaderModule %d", (int) r);
      return fail();
    }
    VkComputePipelineCreateInfo cpci {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = V.pl;
    r = vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &V.pipe);
    vkDestroyShaderModule(V.dev, sm, nullptr);
    if (r != VK_SUCCESS) {
      logf("ERROR compute pipeline %d", (int) r);
      return fail();  // §REVIEW-1215 R032：原本這裡直接 return 洩漏 VkDevice 與所有已建立物件
    }
    VkDescriptorPoolSize ps[2] {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSlots * kRingsPerDevice}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSlots * kRingsPerDevice}};
    VkDescriptorPoolCreateInfo dpi {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.maxSets = kSlots * kRingsPerDevice;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = ps;
    r = vkCreateDescriptorPool(V.dev, &dpi, nullptr, &V.dpool);
    if (r != VK_SUCCESS) {
      logf("ERROR vkCreateDescriptorPool %d", (int) r);
      return fail();
    }
    logf("vulkan: device '%s' queue family %u", V.name.c_str(), V.qf);
    return true;
  }

  // InitMsg 的 device_uuid 對到的實體裝置；同一個 uuid 共用一個 VkDevice。找不到回 nullptr
  Vk *vk_device(const uint8_t uuid[16]) {
    std::lock_guard lk(g_devs_m);
    for (auto &d : g_devs)
      if (!memcmp(d->uuid, uuid, 16)) return d.get();
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(g_inst, &n, pds.data());
    auto V = std::make_unique<Vk>();
    for (VkPhysicalDevice pd : pds) {
      VkPhysicalDeviceIDProperties idp {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &idp;
      vkGetPhysicalDeviceProperties2(pd, &p2);
      if (!memcmp(idp.deviceUUID, uuid, 16)) {
        V->phys = pd;
        V->name = p2.properties.deviceName;
        break;
      }
    }
    if (!V->phys) {
      logf("ERROR 找不到 device_uuid 對得上的 Vulkan 裝置");
      return nullptr;
    }
    memcpy(V->uuid, uuid, 16);
    if (!vk_device_init(*V)) return nullptr;
    g_devs.push_back(std::move(V));
    return g_devs.back().get();
  }

  void vk_device_destroy(Vk &V) {
    if (!V.dev) return;
    vkDeviceWaitIdle(V.dev);
    if (V.dpool) vkDestroyDescriptorPool(V.dev, V.dpool, nullptr);
    if (V.pipe) vkDestroyPipeline(V.dev, V.pipe, nullptr);
    if (V.pl) vkDestroyPipelineLayout(V.dev, V.pl, nullptr);
    if (V.dsl) vkDestroyDescriptorSetLayout(V.dev, V.dsl, nullptr);
    if (V.sampler) vkDestroySampler(V.dev, V.sampler, nullptr);
    if (V.fence) vkDestroyFence(V.dev, V.fence, nullptr);
    if (V.pool) vkDestroyCommandPool(V.dev, V.pool, nullptr);
    vkDestroyDevice(V.dev, nullptr);
    V.dev = VK_NULL_HANDLE;
  }

  // InitMsg.reserved（server 的 vr_linux_capture.h：[7:0] version、[11:8] source、[15:12] layout、bit16 眼別）
  struct Reserved {
    uint32_t version = 0, source = 0, layout = 0;
    int eye = -1;  ///< layout 是 SeparateEyes（1）時的眼別；並排的是 -1
  };

  Reserved parse_reserved(uint32_t r) {
    Reserved x;
    x.version = r & 0xffu;
    if (x.version == 0) return x;  // 0＝既有 OpenXR runtime 的並排
    x.source = (r >> 8) & 0xfu;
    x.layout = (r >> 12) & 0xfu;
    if (x.layout == 1) x.eye = (r & (1u << 16)) ? 1 : 0;
    return x;
  }

  // 一條擷取連線的匯入環：參數跟擷取端建立時完全一樣（OPAQUE 匯入要求影像參數相同）：
  //   runtime（Capture::create_ring）：TRANSFER_DST｜SAMPLED｜COLOR_ATTACHMENT
  //   異色瞳 layer（make_export_image）：TRANSFER_DST｜SAMPLED
  // 兩者都沒有 TRANSFER_SRC，所以讀回用 compute shader 取樣（readback.comp）。
  struct Ring {
    viple_xr::InitMsg init {};
    Reserved rsv;
    Vk *d = nullptr;
    bool ok = false;
    VkImage img[kSlots] {};
    VkDeviceMemory mem[kSlots] {};
    VkImageView view[kSlots] {};
    VkDescriptorSet set[kSlots] {};
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory buf_mem = VK_NULL_HANDLE;
    VkDeviceSize buf_size = 0;
    void *map = nullptr;
  };

  void ring_destroy(Ring &r) {
    if (r.d && r.d->dev) {
      Vk &V = *r.d;
      std::lock_guard lk(V.mu);
      vkQueueWaitIdle(V.q);
      for (int i = 0; i < kSlots; i++) {
        if (r.set[i]) vkFreeDescriptorSets(V.dev, V.dpool, 1, &r.set[i]);
        if (r.view[i]) vkDestroyImageView(V.dev, r.view[i], nullptr);
        if (r.img[i]) vkDestroyImage(V.dev, r.img[i], nullptr);
        if (r.mem[i]) vkFreeMemory(V.dev, r.mem[i], nullptr);
      }
      if (r.map) vkUnmapMemory(V.dev, r.buf_mem);
      if (r.buf) vkDestroyBuffer(V.dev, r.buf, nullptr);
      if (r.buf_mem) vkFreeMemory(V.dev, r.buf_mem, nullptr);
    }
    r = Ring {};
  }

  // hs：已經複製進這個行程的 NT handle。匯入 OPAQUE_WIN32 不會接手 handle 的所有權，呼叫端照樣要關。
  bool ring_import(Ring &r, const viple_xr::InitMsg &m, const ipc::PlatformHandle *hs) {
    r.d = vk_device(m.device_uuid);
    if (!r.d) return false;
    Vk &V = *r.d;
    std::lock_guard lk(V.mu);
    r.init = m;
    r.rsv = parse_reserved(m.reserved);
    const VkFormat fmt = (VkFormat) m.vk_format;
    if (fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_B8G8R8A8_UNORM) {
      logf("ERROR InitMsg vk_format=%u 不是 37／44", m.vk_format);
      return false;
    }
    // §REVIEW-1215 R032：InitMsg 來自同工作階段的使用者程序，尺寸關係不可信任。先前只驗格式與 alloc_size，
    // width=100/eye_width=100 會讓 verify_eye／dump_ppm_part／read_code 讀出 m.width*m.height*4 的映射之外。
    const uint32_t min_eye_w = viple_test::kCodeX + viple_test::kCodeBits * viple_test::kCodeCell;
    const uint32_t min_h = viple_test::kCodeY + viple_test::kCodeCell;
    constexpr uint32_t kMaxWidth = 16384, kMaxHeight = 8192;
    bool dims_ok = m.width > 0 && m.height > 0 && m.width <= kMaxWidth && m.height <= kMaxHeight && m.eye_width > 0 && m.eye_width <= m.width;
    if (r.rsv.eye >= 0) {
      dims_ok = dims_ok && m.eye_width == m.width && m.width >= min_eye_w && m.height >= min_h;
    } else {
      dims_ok = dims_ok && (uint64_t) m.width >= 2ull * m.eye_width && m.eye_width >= min_eye_w && m.height >= min_h;
    }
    if (!dims_ok) {
      logf("ERROR InitMsg 尺寸不合法（width=%u height=%u eye_width=%u reserved=0x%x）：需並排 width>=2*eye_width 或單眼 eye_width==width，且高度/眼寬足夠測試圖樣", m.width, m.height,
        m.eye_width, m.reserved);
      return false;
    }
    const VkImageUsageFlags usage = r.rsv.source == 1 ? (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
                                                      : (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    for (int i = 0; i < kSlots; i++) {
      VkExternalMemoryImageCreateInfo emi {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
      emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
      VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.pNext = &emi;
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = fmt;
      ici.extent = {m.width, m.height, 1};
      ici.mipLevels = 1;
      ici.arrayLayers = 1;
      ici.samples = VK_SAMPLE_COUNT_1_BIT;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = usage;
      ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      VkResult vr = vkCreateImage(V.dev, &ici, nullptr, &r.img[i]);
      if (vr != VK_SUCCESS) {
        logf("ERROR import slot %d: vkCreateImage %d", i, (int) vr);
        return false;
      }
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(V.dev, r.img[i], &req);
      if (m.alloc_size[i] < req.size) {
        logf("ERROR import slot %d: alloc_size %llu < 需要的 %llu", i, (unsigned long long) m.alloc_size[i], (unsigned long long) req.size);
        return false;
      }
      VkMemoryDedicatedAllocateInfo ded {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
      ded.image = r.img[i];
      VkImportMemoryWin32HandleInfoKHR imp {VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
      imp.pNext = &ded;
      imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
      imp.handle = hs[i];
      VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      ai.pNext = &imp;
      ai.allocationSize = m.alloc_size[i];
      ai.memoryTypeIndex = find_mem(V, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      vr = ai.memoryTypeIndex == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkAllocateMemory(V.dev, &ai, nullptr, &r.mem[i]);
      if (vr == VK_SUCCESS) vr = vkBindImageMemory(V.dev, r.img[i], r.mem[i], 0);
      if (vr != VK_SUCCESS) {
        logf("ERROR import slot %d: vkAllocateMemory(import OPAQUE_WIN32)/bind %d", i, (int) vr);
        return false;
      }
      VkImageViewCreateInfo vci {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vci.image = r.img[i];
      vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vci.format = fmt;
      vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      if (vkCreateImageView(V.dev, &vci, nullptr, &r.view[i]) != VK_SUCCESS) return false;
    }
    r.buf_size = (VkDeviceSize) m.width * m.height * 4;
    VkBufferCreateInfo bci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = r.buf_size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (vkCreateBuffer(V.dev, &bci, nullptr, &r.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements breq;
    vkGetBufferMemoryRequirements(V.dev, r.buf, &breq);
    VkMemoryAllocateInfo bai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = find_mem(V, breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (bai.memoryTypeIndex == UINT32_MAX) bai.memoryTypeIndex = find_mem(V, breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (bai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(V.dev, &bai, nullptr, &r.buf_mem) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(V.dev, r.buf, r.buf_mem, 0) != VK_SUCCESS) return false;  // §REVIEW-1215 R032：同類，檢查 Vulkan 回傳值
    if (vkMapMemory(V.dev, r.buf_mem, 0, VK_WHOLE_SIZE, 0, &r.map) != VK_SUCCESS) return false;
    for (int i = 0; i < kSlots; i++) {
      VkDescriptorSetAllocateInfo dai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      dai.descriptorPool = V.dpool;
      dai.descriptorSetCount = 1;
      dai.pSetLayouts = &V.dsl;
      if (vkAllocateDescriptorSets(V.dev, &dai, &r.set[i]) != VK_SUCCESS) return false;
      VkDescriptorImageInfo ii {V.sampler, r.view[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorBufferInfo bi {r.buf, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet w[2] {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      w[0].dstSet = r.set[i];
      w[0].dstBinding = 0;
      w[0].descriptorCount = 1;
      w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      w[0].pImageInfo = &ii;
      w[1].dstSet = r.set[i];
      w[1].dstBinding = 1;
      w[1].descriptorCount = 1;
      w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      w[1].pBufferInfo = &bi;
      vkUpdateDescriptorSets(V.dev, 2, w, 0, nullptr);
    }
    r.ok = true;
    return true;
  }

  void image_barrier(Vk &V, VkImage img, uint32_t src_qf, uint32_t dst_qf, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da,
                     VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = src_qf;
    b.dstQueueFamilyIndex = dst_qf;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(V.cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
  }

  // slot 的內容讀進 r.map（邏輯上的 RGBA）。擷取端寫完時是 GENERAL；從外部（另一個 VkDevice）接手、讀完再交回去。
  bool readback(Ring &r, uint32_t slot) {
    Vk &V = *r.d;
    std::lock_guard lk(V.mu);
    vkResetCommandBuffer(V.cb, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(V.cb, &bi);
    image_barrier(V, r.img[slot], VK_QUEUE_FAMILY_EXTERNAL, V.qf, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(V.cb, VK_PIPELINE_BIND_POINT_COMPUTE, V.pipe);
    vkCmdBindDescriptorSets(V.cb, VK_PIPELINE_BIND_POINT_COMPUTE, V.pl, 0, 1, &r.set[slot], 0, nullptr);
    const uint32_t pc[2] = {r.init.width, r.init.height};
    vkCmdPushConstants(V.cb, V.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
    vkCmdDispatch(V.cb, (r.init.width + 15) / 16, (r.init.height + 15) / 16, 1);
    VkBufferMemoryBarrier bb {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = r.buf;
    bb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(V.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &bb, 0, nullptr);
    image_barrier(V, r.img[slot], V.qf, VK_QUEUE_FAMILY_EXTERNAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, 0,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(V.cb);
    vkResetFences(V.dev, 1, &V.fence);
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &V.cb;
    VkResult vr = vkQueueSubmit(V.q, 1, &si, V.fence);
    if (vr == VK_SUCCESS) vr = vkWaitForFences(V.dev, 1, &V.fence, VK_TRUE, 2000000000ull);
    if (vr != VK_SUCCESS) {
      logf("ERROR readback slot %u: %d", slot, (int) vr);
      return false;
    }
    VkMappedMemoryRange mr {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = r.buf_mem;
    mr.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(V.dev, 1, &mr);
    return true;
  }

  // ---------------------------------------------------------------- 核對與存檔

  struct Verify {
    uint32_t frame[2] {}, eye[2] {};
    uint64_t bad_bytes = 0, bytes = 0;
    int first_bad_x = -1, first_bad_y = -1, first_bad_eye = -1;
  };

  // 一眼（eye）在 rgba 裡 [x0, x0+eye_w) 那一段：先讀條碼拿到幀號與眼別，再照 viple_xr_test_pattern.h 算應有的值逐位元組比。
  // 結果放在 v 的第 slot 格（並排時 slot＝eye；單眼的擷取只有第 0 格）
  void verify_eye(Verify &v, uint32_t slot, uint32_t eye, const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t x0, uint32_t eye_w) {
    if (!rgba || x0 > w || eye_w > w - x0) {  // §REVIEW-1215 R032：送出前再檢查區域在影像範圍內
      v.bad_bytes++;
      if (v.first_bad_eye < 0) v.first_bad_eye = (int) eye;
      return;
    }
    const size_t pitch = (size_t) w * 4;
    const uint8_t *base = rgba + (size_t) x0 * 4;
    uint64_t code = 0;
    if (!viple_test::read_code(base, pitch, w - x0, h, &code)) {
      v.bad_bytes++;
      if (v.first_bad_eye < 0) v.first_bad_eye = (int) eye;
      return;
    }
    v.frame[slot] = (uint32_t) code;
    v.eye[slot] = (uint32_t) (code >> 32) & 15u;
    const uint32_t cmp = O.ignore_alpha ? 3 : 4;
    for (uint32_t y = 0; y < h; y++) {
      const uint8_t *row = base + (size_t) y * pitch;
      for (uint32_t x = 0; x < eye_w; x++) {
        uint8_t want[4];
        viple_test::pixel(eye, v.frame[slot], x, y, eye_w, h, want);
        for (uint32_t k = 0; k < cmp; k++) {
          if (row[(size_t) x * 4 + k] != want[k]) {
            if (v.first_bad_eye < 0) v.first_bad_eye = (int) eye, v.first_bad_x = (int) x, v.first_bad_y = (int) y;
            v.bad_bytes++;
          }
        }
        v.bytes += cmp;
      }
    }
    if (v.eye[slot] != eye) v.bad_bytes++;  // 這一段要是這一眼的圖
  }

  // 整張（左右並排）逐位元組比對
  Verify verify(const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t eye_w) {
    Verify v;
    for (uint32_t e = 0; e < 2; e++) verify_eye(v, e, e, rgba, w, h, e * eye_w, eye_w);
    return v;
  }

  // 單眼的擷取（vxr1x2）：整張都是 eye 那一眼
  Verify verify_single(const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t eye) {
    Verify v;
    verify_eye(v, 0, eye, rgba, w, h, 0, w);
    return v;
  }

  void dump_ppm_part(const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t x0, uint32_t eye_w, const std::string &path) {
    if (!rgba || x0 > w || eye_w > w - x0) {  // §REVIEW-1215 R032：避免傾印越界讀到的記憶體
      logf("dump: refused out-of-bounds region x0=%u eye_w=%u width=%u (%s)", x0, eye_w, w, path.c_str());
      return;
    }
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) {
      logf("dump: cannot write %s", path.c_str());
      return;
    }
    fprintf(f, "P6\n%u %u\n255\n", eye_w, h);
    std::vector<uint8_t> row((size_t) eye_w * 3);
    for (uint32_t y = 0; y < h; y++) {
      const uint8_t *src = rgba + (size_t) y * w * 4 + (size_t) x0 * 4;
      for (uint32_t x = 0; x < eye_w; x++) memcpy(&row[(size_t) x * 3], src + (size_t) x * 4, 3);
      fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    logf("dump: %s", path.c_str());
  }

  // ---------------------------------------------------------------- 擷取通道（server 端）

  // 每條擷取連線一個執行緒：計數一律用 atomic
  struct Totals {
    std::atomic<uint64_t> frames {0}, verified {0}, matched {0}, mismatched {0}, tick_vs_code {0};
    std::atomic<uint64_t> eye_verified[2] {}, eye_matched[2] {};  // vxr1x2：各眼
    std::atomic<uint64_t> pair_checked {0}, pair_mismatch {0};  // vxr1x2：同一個 tick 兩眼的幀號
    std::atomic<uint32_t> conns {0}, inits {0}, x2_inits {0};
  } T;

  // vxr1x2 的配對：每眼最近核對過的 tick → 條碼幀號（同一個 tick 兩眼都核對到時比幀號）
  std::mutex g_pair_m;
  std::map<uint64_t, uint32_t> g_pair[2];

  void pair_note(int eye, uint64_t tick, uint32_t frame) {
    std::lock_guard lk(g_pair_m);
    auto &mine = g_pair[eye], &other = g_pair[eye ^ 1];
    auto it = other.find(tick);
    if (it != other.end()) {
      T.pair_checked++;
      if (it->second != frame) {
        T.pair_mismatch++;
        logf("verify pair tick=%llu: eye%d frame=%u, eye%d frame=%u -> PAIR-MISMATCH", (unsigned long long) tick, eye, frame, eye ^ 1, it->second);
      }
      other.erase(it);
      return;
    }
    mine[tick] = frame;
    while (mine.size() > 256) mine.erase(mine.begin());
  }

  void serve(ipc::Conn c, uint32_t conn_no) {
    logf("capture: connection #%u from pid %lu", conn_no, (unsigned long) c.peer_pid);
    Ring ring;
    uint64_t frames = 0, first_tick = 0, last_tick = 0;
    uint32_t dumps = 0, sec_frames = 0, sec_no = 0;
    int64_t sec_start = plat::mono_ns();
    int64_t first_frame_ns = 0, last_frame_ns = 0;
    for (;;) {
      const int64_t now = plat::mono_ns();
      if (now - sec_start >= 1000000000ll) {
        sec_no++;
        logf("t=%us conn=#%u frames/s=%u total=%llu verified=%llu match=%llu mismatch=%llu stamp_tick=%llu", sec_no, conn_no, sec_frames,
          (unsigned long long) T.frames, (unsigned long long) T.verified, (unsigned long long) T.matched, (unsigned long long) T.mismatched,
          (unsigned long long) read_stamp_tick());
        sec_frames = 0;
        sec_start += 1000000000ll;
        if (now - sec_start >= 1000000000ll) sec_start = now;
      }
      if (g_stop.load()) break;
      alignas(8) unsigned char buf[256];
      ipc::PlatformHandle hs[ipc::kMaxHandles];
      int nh = 0;
      const std::ptrdiff_t n = ipc::recv_msg(c, buf, sizeof(buf), hs, ipc::kMaxHandles, &nh, 100);
      if (n < 0) {
        if (GetLastError() == ERROR_TIMEOUT) continue;
        logf("capture: recv error: %s", ipc::last_error_str().c_str());
        break;
      }
      if (n == 0) {
        logf("capture: connection #%u closed by the runtime", conn_no);
        break;
      }
      if (n == (std::ptrdiff_t) sizeof(viple_xr::InitMsg)) {
        viple_xr::InitMsg m;
        memcpy(&m, buf, sizeof(m));
        if (m.magic != viple_xr::kProtoMagic || nh != kSlots) {
          logf("capture: bad InitMsg magic=%08x handles=%d", m.magic, nh);
        } else {
          T.inits++;
          ring_destroy(ring);
          const bool ok = ring_import(ring, m, hs);
          const Reserved rs = parse_reserved(m.reserved);
          if (rs.eye >= 0) T.x2_inits++;
          char uu[40];
          for (int i = 0; i < 16; i++) snprintf(uu + i * 2, 3, "%02x", m.device_uuid[i]);
          logf("capture: InitMsg epoch=%u ring=%ux%u eye_w=%u vk_format=%u pid=%u alloc=%llu,%llu,%llu reserved=0x%x (version=%u source=%u layout=%u eye=%d) uuid=%s device='%s' -> import %s",
            m.epoch, m.width, m.height, m.eye_width, m.vk_format, m.pid, (unsigned long long) m.alloc_size[0], (unsigned long long) m.alloc_size[1],
            (unsigned long long) m.alloc_size[2], m.reserved, rs.version, rs.source, rs.layout, rs.eye, uu, ring.d ? ring.d->name.c_str() : "?", ok ? "OK" : "FAILED");
          if (!ok) ring_destroy(ring);
        }
        for (int i = 0; i < nh; i++) ipc::close_handle(hs[i]);
        continue;
      }
      for (int i = 0; i < nh; i++) ipc::close_handle(hs[i]);
      if (n != (std::ptrdiff_t) sizeof(viple_xr::FrameMsg)) {
        logf("capture: unexpected message of %lld bytes", (long long) n);
        continue;
      }
      viple_xr::FrameMsg fm;
      memcpy(&fm, buf, sizeof(fm));
      const bool usable = ring.ok && fm.epoch == ring.init.epoch && fm.slot < (uint32_t) kSlots;
      frames++;
      sec_frames++;
      T.frames++;
      if (frames == 1) first_tick = fm.tick, first_frame_ns = now;
      last_tick = fm.tick;
      last_frame_ns = now;
      const bool want = usable && O.verify_every && (frames - 1) % O.verify_every == 0;
      const bool rb = want && readback(ring, fm.slot);
      // 讀完（或不讀）就還 slot；核對在 CPU 上做，不擋擷取端
      viple_xr::AckMsg ack {fm.epoch, fm.slot};
      if (!ipc::send_msg(c, &ack, sizeof(ack), nullptr, 0)) {
        const DWORD e = GetLastError();
        if (e == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED) logf("capture: connection #%u closed by the runtime (while acking)", conn_no);
        else logf("capture: send ack failed: %s", ipc::win32_error_str(e).c_str());
        break;
      }
      if (!rb) continue;
      const uint8_t *px = (const uint8_t *) ring.map;
      const int single = ring.rsv.eye;
      const std::string dump_prefix = O.out + "/conn" + std::to_string(conn_no) + "_tick" + std::to_string((unsigned long long) fm.tick);
      if (single >= 0) {
        const Verify v = verify_single(px, ring.init.width, ring.init.height, (uint32_t) single);
        T.verified++;
        T.eye_verified[single]++;
        const bool match = v.bad_bytes == 0;
        if (match) T.matched++, T.eye_matched[single]++;
        else T.mismatched++;
        if (v.frame[0] != fm.tick) T.tick_vs_code++;
        logf("verify conn=#%u eye%d tick=%llu slot=%u: frame=%u eye=%u bad=%llu/%llu bytes%s -> %s", conn_no, single, (unsigned long long) fm.tick, fm.slot, v.frame[0],
          v.eye[0], (unsigned long long) v.bad_bytes, (unsigned long long) v.bytes,
          v.first_bad_eye >= 0 ? (" first-bad @" + std::to_string(v.first_bad_x) + "," + std::to_string(v.first_bad_y)).c_str() : "", match ? "MATCH" : "MISMATCH");
        pair_note(single, fm.tick, v.frame[0]);
        if (dumps < O.dump) {
          dumps++;
          dump_ppm_part(px, ring.init.width, ring.init.height, 0, ring.init.width, dump_prefix + "_eye" + std::to_string(single) + ".ppm");
        }
        continue;
      }
      const Verify v = verify(px, ring.init.width, ring.init.height, ring.init.eye_width);
      T.verified++;
      const bool match = v.bad_bytes == 0 && v.frame[0] == v.frame[1];
      if (match) T.matched++;
      else T.mismatched++;
      if (v.frame[0] != fm.tick) T.tick_vs_code++;
      logf("verify conn=#%u tick=%llu slot=%u: L(frame=%u eye=%u) R(frame=%u eye=%u) bad=%llu/%llu bytes%s -> %s", conn_no, (unsigned long long) fm.tick, fm.slot,
        v.frame[0], v.eye[0], v.frame[1], v.eye[1], (unsigned long long) v.bad_bytes, (unsigned long long) v.bytes,
        v.first_bad_eye >= 0 ? (" first-bad eye" + std::to_string(v.first_bad_eye) + "@" + std::to_string(v.first_bad_x) + "," + std::to_string(v.first_bad_y)).c_str() : "",
        match ? "MATCH" : "MISMATCH");
      if (dumps < O.dump) {
        dumps++;
        for (uint32_t e = 0; e < 2; e++)
          dump_ppm_part(px, ring.init.width, ring.init.height, e * ring.init.eye_width, ring.init.eye_width, dump_prefix + "_eye" + std::to_string(e) + ".ppm");
      }
    }
    ring_destroy(ring);
    const double secs = (double) (last_frame_ns - first_frame_ns) / 1e9;
    logf("capture: connection #%u summary frames=%llu ticks=%llu..%llu over %.2fs (%.2f fps)", conn_no, (unsigned long long) frames, (unsigned long long) first_tick,
      (unsigned long long) last_tick, secs, secs > 0 ? (double) (frames - 1) / secs : 0.0);
    ipc::close_conn(c);
  }

  void capture_thread() {
    std::wstring me;
    ipc::current_user_sid(&me);
    ipc::Listener L;
    std::string err;
    const std::string name = ipc::capture_name(g_session_id);
    if (!ipc::listen_pipe(name, me, g_session_id, L, &err)) {
      logf("ERROR capture: listen %s: %s", name.c_str(), err.c_str());
      g_stop = true;
      return;
    }
    logf("capture: listening on pipe %s", name.c_str());
    // 每條連線一個執行緒（vxr1x2 的兩條同時在送）；結束時全部等完
    std::vector<std::thread> workers;
    while (!g_stop.load()) {
      ipc::Conn c;
      if (!ipc::accept_pipe(L, c, 200, &err)) {
        if (GetLastError() != ERROR_TIMEOUT) logf("capture: accept: %s", err.c_str());
        continue;
      }
      const uint32_t no = ++T.conns;
      workers.emplace_back(serve, c, no);
    }
    for (std::thread &t : workers) t.join();
    ipc::close_listener(L);
  }

  bool parse(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
      const std::string a = argv[i];
      const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
      if (a == "--eye" && v && sscanf(v, "%ux%u", &O.eye_w, &O.eye_h) == 2) i++;
      else if (a == "--hz" && v) O.hz = atof(argv[++i]);
      else if (a == "--seconds" && v) O.seconds = atoi(argv[++i]);
      else if (a == "--out" && v) O.out = argv[++i];
      else if (a == "--verify-every" && v) O.verify_every = (uint32_t) atoi(argv[++i]);
      else if (a == "--dump" && v) O.dump = (uint32_t) atoi(argv[++i]);
      else if (a == "--ignore-alpha") O.ignore_alpha = true;
      else if (a == "--track-script" && v && (std::string(v) == "hmd" || std::string(v) == "ctl" || std::string(v) == "ctlview")) {
        const std::string sc = argv[++i];
        O.track_ctl = sc != "hmd";
        O.track_view = sc == "ctlview";
      }
      else if (a == "--layer-mode" && v && (std::string(v) == "off" || std::string(v) == "dual"))
        O.layer_mode = (uint32_t) (std::string(argv[++i]) == "dual" ? ipc::LayerMode::Dual : ipc::LayerMode::Off);
      else if (a == "--layer-capture") O.layer_capture = true;
      else if (a == "--layer-profile" && v) {
        FILE *pf = fopen(argv[++i], "rb");
        if (!pf) return false;
        char buf[4096];
        const size_t n = fread(buf, 1, sizeof(buf), pf);
        fclose(pf);
        O.layer_profile.assign(buf, n);
        O.layer_profile.erase(std::remove(O.layer_profile.begin(), O.layer_profile.end(), '\r'), O.layer_profile.end());
        O.has_layer_profile = O.layer_profile.size() <= ipc::kLayerProfileMax;
        if (!O.has_layer_profile) return false;
      }
      else if (a == "--expect-x2") O.expect_x2 = true;
      else return false;
    }
    if (O.layer_capture) O.layer_mode = (uint32_t) ipc::LayerMode::Dual;
    return O.eye_w >= 64 && O.eye_h >= 64 && O.hz >= 10 && O.hz <= 240;
  }

}  // namespace

int main(int argc, char **argv) {
  if (!parse(argc, argv)) {
    fprintf(stderr, "usage: viple_vr_recv_win [--eye WxH] [--hz N] [--seconds N] [--out DIR] [--verify-every N] [--dump N] [--ignore-alpha] [--track-script hmd|ctl|ctlview]"
                    " [--layer-mode off|dual] [--layer-capture] [--layer-profile FILE] [--expect-x2]\n");
    return 2;
  }
  g_session_id = ipc::current_session_id();
  for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
    std::string err;
    g_region[i] = ipc::region_create(ipc::kRegionBytes, &g_view[i], &err);
    if (!g_region[i]) {
      logf("ERROR region %u: %s", i, err.c_str());
      return 1;
    }
  }
  if (!vk_instance()) return 1;
  logf("session=%u eye=%ux%u hz=%.3f seconds=%d verify_every=%u out=%s layer_mode=%u layer_capture=%d", g_session_id, O.eye_w, O.eye_h, O.hz, O.seconds,
    O.verify_every, O.out.c_str(), O.layer_mode, O.layer_capture ? 1 : 0);
  std::thread tw(track_writer), tc(control_thread), tx(capture_thread);
  const int64_t end = plat::mono_ns() + (int64_t) O.seconds * 1000000000ll;
  while (!g_stop.load() && plat::mono_ns() < end) plat::sleep_ms(100);
  g_stop = true;
  tx.join();
  tc.join();
  tw.join();
  logf("SUMMARY connections=%u inits=%u frames=%llu verified=%llu match=%llu mismatch=%llu frame_code_vs_tick_differs=%llu last_stamp_tick=%llu", (unsigned) T.conns,
    (unsigned) T.inits, (unsigned long long) T.frames, (unsigned long long) T.verified, (unsigned long long) T.matched, (unsigned long long) T.mismatched,
    (unsigned long long) T.tick_vs_code, (unsigned long long) read_stamp_tick());
  const bool x2_seen = T.x2_inits > 0;
  if (x2_seen || O.expect_x2)
    logf("SUMMARY-X2 inits=%u eye0 verified=%llu match=%llu eye1 verified=%llu match=%llu pairs=%llu pair_mismatch=%llu devices=%zu", (unsigned) T.x2_inits,
      (unsigned long long) T.eye_verified[0], (unsigned long long) T.eye_matched[0], (unsigned long long) T.eye_verified[1], (unsigned long long) T.eye_matched[1],
      (unsigned long long) T.pair_checked, (unsigned long long) T.pair_mismatch, g_devs.size());
  for (auto &d : g_devs) vk_device_destroy(*d);
  vkDestroyInstance(g_inst, nullptr);
  for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
    ipc::region_unmap(g_view[i]);
    ipc::close_handle(g_region[i]);
  }
  bool ok = T.verified > 0 && T.mismatched == 0;
  if (O.expect_x2) ok = ok && T.eye_verified[0] > 0 && T.eye_verified[1] > 0 && T.pair_checked > 0 && T.pair_mismatch == 0;
  return ok ? 0 : 1;
}
