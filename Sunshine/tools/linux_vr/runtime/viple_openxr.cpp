// §LINUX-VR libviple_openxr.so —— 只給「Proton 裡的 UEVR」用的最小 OpenXR runtime（docs/specs/linux_vr_backend_v2.md §3）。
//
// 它不是合成器：不開視窗、不碰顯示器。做五件事——
//   1. 幀時序（xrWaitFrame 依設定的更新率放行）
//   2. 姿態（xrLocateViews／xrLocateSpace）：讀 server 寫進 $XDG_RUNTIME_DIR/viple-vr/tracking 的整筆 0x5506
//      （頭與兩手的姿態、速度），外插到呼叫端要的時刻；視角與眼距用這一場協商到的值（每眼四個 tan，不對稱）
//   3. 視圖大小（遊戲照這個尺寸算圖）
//   4. swapchain：在遊戲的 VkDevice 上建影像交給遊戲畫；xrEndFrame 把兩眼複製到可匯出的擷取環，交給 viplestream-server 編碼
//   5. 動作系統：/interaction_profiles/oculus/touch_controller（沒有建議這一組的程式退到 khr/simple_controller）——
//      grip／aim 姿態與速度、扳機、握把、搖桿、A／X、B／Y、選單鍵；震動寫進 viple-vr/haptic，由 server 送回 client
//
// 呼叫面涵蓋 UEVR 經 wineopenxr（2026-11-29 用 Monado 當對照錄到的清單）與 xrizer v0.6（OpenVR 遊戲）用到的函式。
// wineopenxr 把遊戲的 XR_KHR_D3D11_enable 換成 XR_KHR_vulkan_enable，並強制要求 XR_KHR_convert_timespec_time。
//
// 場次參數與共享區（§VR-IPC，../common/viple_vr_ipc.h）：xrCreateInstance（沒連上的話 xrGetSystem 再試）先連 server 的
// abstract 控制 socket "viplestream-vr-<uid>"，拿每眼尺寸、更新率、雙卡 layer 模式與 tracking／stamp／haptic 三個 memfd——
// Steam 開的遊戲在 pressure-vessel 容器裡，看不到下面那個目錄。連不上（server 不在場次、舊版 server）才退回路徑式。
// 版本不符時 xrCreateInstance／xrGetSystem 回 XR_ERROR_RUNTIME_FAILURE（log 有 [VIPLE-XR-IPC] ERROR）。
//
// 設定檔（選用、開發用的退路）：$XDG_RUNTIME_DIR/viple-vr/runtime.conf，每行 key=value。連上控制 socket 時
// width、height、hz、layer_capture 以 server 給的為準，其餘照讀：
//   width、height（每眼像素）、hz、fov_deg（水平＝垂直的全視角；沒有場次時才用）、ipd_mm（同前）、gpu_index、
//   yaw_deg（測試用：沒有頭盔資料時頭部左右擺動的幅度）、input_log（1＝每秒印一次兩手的姿態與按鍵）、
//   layer_capture（1＝不自己擷取：每眼一張卡時由雙卡 Vulkan layer 在各自的卡上擷取；這裡只管姿態、時序與蓋章，
//   蓋章的 tick 改用 eye_state 的 frame_tick，layer 送出的幀也帶同一個值）
//   stall_log（1＝停頓診斷：遊戲交完一幀後超過 20／60／200／500／900 ms 沒有交下一幀時，印出交幀的那條執行緒停在哪個
//   系統呼叫、哪個模組，以及行程裡還在跑的執行緒；「hitch」行（兩次 xrEndFrame 相隔超過 1.6 個週期）不必開這個就有）
//   wait_capture_fence（1＝§VR-CAP-WAIT：xrWaitFrame 等第 k−2 幀的擷取 fence 完成才放行，最多等三個週期，連續逾時 3 次
//   先停一段時間再試；只作用在 runtime 自己擷取的場次，一卡一眼由 layer 擷取時沒有 fence 可等。預設 0＝完全照原本）
//
// §VR-XR-PORT（2026-12-08，異色瞳 Windows 化 W2）同一份原始碼也建 Windows 的 viple_openxr.dll（build_win.sh）：
//   - 平台相依的部分（時鐘、睡眠、路徑式退路的目錄與共享檔、log 輸出、停頓診斷、匯出修飾）在 viple_xr_platform*.h；
//     控制通道在 viple_xr_ipc_client.h、擷取通道在 viple_xr_capture_link.h，Windows 走 named pipe。Linux 的行為不變。
//   - Windows 多一個 XR_KHR_D3D11_enable：只接 DXVK 的 D3D11 裝置（EVAL：Windows 的異色瞳只走 DXVK＋OpenComposite）。
//     從裝置 QueryInterface DXVK 的 IDXGIVkInteropDevice 拿 VkDevice／VkQueue；swapchain 影像是在遊戲的裝置上建的
//     ID3D11Texture2D，經 IDXGIVkInteropSurface 拿到 VkImage 交給擷取與 eye_state。runtime 自己送指令（擷取、
//     vkDeviceWaitIdle）時先 FlushRenderingCommands 再 LockSubmissionQueue；影像的 layout 每幀查一次。
//     不是 DXVK（原生 D3D11）→ xrCreateSession 回 XR_ERROR_GRAPHICS_DEVICE_INVALID。
//   - 時間換算：Linux 是 XR_KHR_convert_timespec_time，Windows 是 XR_KHR_win32_convert_performance_counter_time
//     （XrTime＝QueryPerformanceCounter 換成 ns，跟 server 寫進 tracking 的時鐘相同）。
//   - 路徑式退路的目錄：Windows 是 %LOCALAPPDATA%\VipleStream\viple-vr（runtime.conf、eye_state、tracking…）。

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #define VK_USE_PLATFORM_WIN32_KHR
  #define XR_USE_PLATFORM_WIN32
  #define XR_USE_GRAPHICS_API_D3D11
  #include <windows.h>
  #include <d3d11.h>
  #include <dxgi1_2.h>
#else
  #define XR_USE_TIMESPEC
  #include <cerrno>
  #include <signal.h>
  #include <sys/types.h>
#endif
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_reflection.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "viple_xr_platform.h"
#include "../common/viple_swap_eyes.h"  // §DUAL-SWAP-EYES：兩邊都確定才對調的純邏輯（layer 共用）
#include "viple_eye_state.h"
#include "viple_xr_log.h"
#include "viple_xr_capture.h"
#include "viple_xr_ipc_client.h"
#include "viple_xr_pace.h"
#include "viple_xr_track.h"
#include "viple_xr_head.h"
#include "../dualgpu/viple_layer_vrs_map.h"  // §ASYM-VRS-GAZE：tan→NDC 的純函式（和 layer 共用）
#if defined(_WIN32)
  #include "viple_xr_dxvk_interop.h"
#endif

namespace {

  namespace plat = viple_xr::plat;

  // ---------------------------------------------------------------- 基礎

  void logf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    // 不直接寫 stderr：這個函式會在遊戲交幀的執行緒上被呼叫，寫檔被擋就是整個遊戲停住（見 viple_xr_log.h）
    char line[1100];
    snprintf(line, sizeof(line), "[VIPLE-XR-RT] %s", buf);
    viple_xr::log_line(line);
  }

  int64_t mono_ns() {
    return plat::mono_ns();
  }

  // ---------------------------------------------------------------- 停頓診斷（stall_log = 1）
  // 遊戲交完一幀（xrEndFrame 返回）之後遲遲沒有交下一幀時，另一條執行緒去看「上次交幀的那條執行緒」現在停在哪：
  // 核心看到的狀態（R 在跑／S 睡著／D 等 I/O）、卡在哪個系統呼叫與它的檔案描述元、程式位置落在哪個模組，
  // 以及行程裡這時還有哪些執行緒在跑。只讀自己行程的 /proc，不送訊號、不碰遊戲的執行緒。
  // （讀 /proc 的 wd_thread／wd_running 在 viple_xr_platform_posix.h；Windows 版只報執行緒名稱與 CPU 時間）
  std::atomic<int64_t> g_wd_last_end {0};
  std::atomic<uint64_t> g_wd_frame {0};
  std::atomic<int> g_wd_tid {0}, g_wd_wait_tid {0};
  std::atomic<bool> g_wd_active {false}, g_wd_started {false};

  void wd_loop() {
    uint64_t seen_frame = 0;
    int stage = 0;
    static const int64_t kStage[] = {20000000ll, 60000000ll, 200000000ll, 500000000ll, 900000000ll};
    for (;;) {
      plat::sleep_ms(3);
      if (!g_wd_active.load(std::memory_order_relaxed)) continue;
      const uint64_t fr = g_wd_frame.load(std::memory_order_relaxed);
      const int64_t last = g_wd_last_end.load(std::memory_order_relaxed);
      if (fr < 200 || last == 0) continue;
      if (fr != seen_frame) {
        seen_frame = fr;
        stage = 0;
      }
      const int64_t gap = mono_ns() - last;
      if (stage >= 5 || gap < kStage[stage]) continue;
      stage++;
      const int tid = g_wd_tid.load(), wtid = g_wd_wait_tid.load();
      logf("stall frame=%llu +%.0fms end:%s", (unsigned long long) fr, (double) gap / 1e6, plat::wd_thread(tid).c_str());
      if (wtid && wtid != tid) logf("stall frame=%llu +%.0fms wait:%s", (unsigned long long) fr, (double) gap / 1e6, plat::wd_thread(wtid).c_str());
      if (stage >= 2 && plat::main_tid()) logf("stall frame=%llu +%.0fms main:%s", (unsigned long long) fr, (double) gap / 1e6, plat::wd_thread(plat::main_tid()).c_str());
      logf("stall frame=%llu running=[%s]", (unsigned long long) fr, plat::wd_running().c_str());
    }
  }

  void sleep_until_ns(int64_t t) {
    plat::sleep_until_ns(t);
  }

  struct Config {
    uint32_t width = 1920, height = 1920;
    double hz = 90.0;
    double fov_deg = 100.0;
    double ipd_mm = 64.0;
    uint32_t gpu_index = 0;
    double yaw_deg = 0.0;
    bool input_log = false;
    bool layer_capture = false;
    bool stall_log = false;
    bool wait_capture_strict = false;  // 開發用：runtime.conf 的 wait_capture_fence=2
    bool wait_capture_fence = false;  // §VR-CAP-WAIT：xrWaitFrame 等第 k−2 幀的擷取 fence（預設關）
    // §VR-IPC：server 下發的（ipc=false 時都沒有意義）
    bool ipc = false;
    uint32_t ipc_generation = 0;
    uint32_t layer_mode = 0;  // viple_vr_ipc::LayerMode
    bool layer_capture_wanted = false;  // server 要 layer 擷取；實際的 layer_capture 在 xrCreateSession 看 layer 在不在再定
    std::string capture_name;  // server 的 abstract 擷取名稱
  };

  Config load_config() {
    Config c;
    std::string path = plat::runtime_path("runtime.conf");
    FILE *f = fopen(path.c_str(), "r");
    if (!f) {
      return c;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
      char key[64];
      double v;
      if (sscanf(line, " %63[a-z_] = %lf", key, &v) != 2) {
        continue;
      }
      std::string k = key;
      if (k == "width" && v >= 64 && v <= 8192) c.width = (uint32_t) v;
      else if (k == "height" && v >= 64 && v <= 8192) c.height = (uint32_t) v;
      else if (k == "hz" && v >= 10 && v <= 240) c.hz = v;
      else if (k == "fov_deg" && v >= 30 && v <= 170) c.fov_deg = v;
      else if (k == "ipd_mm" && v >= 40 && v <= 90) c.ipd_mm = v;
      else if (k == "gpu_index" && v >= 0 && v <= 7) c.gpu_index = (uint32_t) v;
      else if (k == "yaw_deg" && v >= 0 && v <= 90) c.yaw_deg = v;
      else if (k == "input_log") c.input_log = v != 0;
      else if (k == "layer_capture") c.layer_capture = v != 0;
      else if (k == "stall_log") c.stall_log = v != 0;
      else if (k == "wait_capture_fence") {
        c.wait_capture_fence = v != 0;
        c.wait_capture_strict = v == 2;  // 開發用：等前一幀（單卡擷取），server 送的開關不影響它
      }
    }
    fclose(f);
    return c;
  }

  // ---------------------------------------------------------------- §VR-IPC：server 下發的參數

  // 連上控制 socket 之後，用 server 給的值蓋掉 runtime.conf 的尺寸、更新率、layer 擷取
  void apply_ipc(Config &c) {
    if (!viple_xr::ipc_connected()) return;
    const viple_vr_ipc::Session s = viple_xr::ipc_session();
    c.ipc = true;
    c.ipc_generation = s.generation;
    if (s.eye_width >= 64 && s.eye_width <= 8192 && s.eye_height >= 64 && s.eye_height <= 8192) {
      c.width = s.eye_width;
      c.height = s.eye_height;
    }
    if (s.hz_milli >= 10000 && s.hz_milli <= 240000) c.hz = s.hz_milli / 1000.0;
    c.layer_mode = s.layer_mode;
    c.layer_capture_wanted = s.layer_mode == (uint32_t) viple_vr_ipc::LayerMode::Dual && (s.flags & viple_vr_ipc::kSessionLayerCapture);
    c.layer_capture = false;  // xrCreateSession 再定
    if (s.flags & viple_vr_ipc::kSessionWaitCapture) c.wait_capture_fence = true;  // §VR-CAP-WAIT
    c.capture_name = viple_vr_ipc::field_str(s.capture_name, sizeof(s.capture_name));
  }

  // 雙卡 layer 經 viple_vr_layer_report() 回報的狀態（viple_vr_ipc::LayerState）
  std::atomic<uint32_t> g_layer_state {0};

  // §DUAL-SWAP-EYES：xrCreateSession 決定這一場要不要對調左右眼（值見 ../common/viple_swap_eyes.h）。
  // 決定完用匯出函式 viple_vr_swap_eyes_state() 公布給同一個行程裡的 layer（送標籤前來問），場次結束清回 unknown
  std::atomic<uint32_t> g_swap_eyes_state {(uint32_t) vswap::decision_e::unknown};


#if !defined(_WIN32)
  std::string xdg_viple_dir() {
    return plat::runtime_dir();
  }
#endif

  // 只認得路徑式 capture.sock 的雙卡 layer（容器裡連不到 server）：一卡一眼的場次在那個路徑開轉接。冪等。
  // Windows 沒有容器、也沒有路徑式擷取 socket，不需要轉接。
  void maybe_start_relay(const Config &c) {
#if defined(_WIN32)
    (void) c;
#else
    if (c.ipc && c.layer_mode == (uint32_t) viple_vr_ipc::LayerMode::Dual && !c.capture_name.empty()) {
      viple_xr::capture_relay().start(xdg_viple_dir() + "/capture.sock", c.capture_name);
    }
#endif
  }

  // 給 layer 讀的查詢點（viple_vr_layer_info()）。§REVIEW-1215 R032：發布改成「寫一份新的不可變快照，
  // 再用 release/acquire 原子指標公布」，已公布的快照永不覆寫也不釋放（發布次數很少，整個行程壽命內有效）。
  // 這樣 layer 拿到指標後讀多個欄位不會讀到撕裂的中間狀態，跨 DLL 也沒有資料競爭。
  std::mutex g_layer_info_m;
  const viple_vr_ipc::LayerInfo g_layer_info_empty {};
  std::vector<std::unique_ptr<viple_vr_ipc::LayerInfo>> g_layer_info_owner;
  std::atomic<const viple_vr_ipc::LayerInfo *> g_layer_info_pub {nullptr};

  void publish_layer_info(const Config &c, void *eye_state) {
    auto snap = std::make_unique<viple_vr_ipc::LayerInfo>();
    viple_vr_ipc::LayerInfo &li = *snap;
    li.struct_size = sizeof(li);
    li.info_version = viple_vr_ipc::kLayerInfoVersion;
    li.ipc_version = viple_vr_ipc::kVersion;
    li.transport = (uint32_t) (c.ipc ? viple_vr_ipc::Transport::Ipc : viple_vr_ipc::Transport::Path);
    li.generation = c.ipc_generation;
    li.layer_mode = c.ipc ? c.layer_mode : (uint32_t) (c.layer_capture ? viple_vr_ipc::LayerMode::Dual : viple_vr_ipc::LayerMode::Off);
    li.flags = (c.ipc ? c.layer_capture_wanted : c.layer_capture) ? viple_vr_ipc::kSessionLayerCapture : 0u;
    li.eye_width = c.width;
    li.eye_height = c.height;
    li.hz_milli = (uint32_t) (c.hz * 1000.0 + 0.5);
    li.steam_appid = viple_xr::ipc_env_appid();
    li.eye_state = eye_state;
    viple_vr_ipc::copy_str(li.capture_name, sizeof(li.capture_name), c.capture_name.c_str());
#if defined(_WIN32)
    viple_vr_ipc::copy_str(li.capture_path, sizeof(li.capture_path), "");  // Windows 沒有路徑式擷取 socket（擷取只走 pipe）
#else
    viple_vr_ipc::copy_str(li.capture_path, sizeof(li.capture_path), (xdg_viple_dir() + "/capture.sock").c_str());
#endif
    const viple_vr_ipc::LayerInfo *p = snap.get();
    std::lock_guard lk(g_layer_info_m);
    g_layer_info_owner.push_back(std::move(snap));
    g_layer_info_pub.store(p, std::memory_order_release);
  }

  // ---------------------------------------------------------------- 姿態運算

  XrQuaternionf qmul(const XrQuaternionf &a, const XrQuaternionf &b) {
    return {
      a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
      a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
      a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
      a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
  }

  XrVector3f qrot(const XrQuaternionf &q, const XrVector3f &v) {
    const XrQuaternionf p {v.x, v.y, v.z, 0};
    const XrQuaternionf qi {-q.x, -q.y, -q.z, q.w};
    const XrQuaternionf r = qmul(qmul(q, p), qi);
    return {r.x, r.y, r.z};
  }

  // a ∘ b：先套 b（子）再套 a（父）
  XrPosef pmul(const XrPosef &a, const XrPosef &b) {
    const XrVector3f t = qrot(a.orientation, b.position);
    return {qmul(a.orientation, b.orientation), {a.position.x + t.x, a.position.y + t.y, a.position.z + t.z}};
  }

  XrPosef pinv(const XrPosef &p) {
    const XrQuaternionf qi {-p.orientation.x, -p.orientation.y, -p.orientation.z, p.orientation.w};
    const XrVector3f t = qrot(qi, p.position);
    return {qi, {-t.x, -t.y, -t.z}};
  }

  const XrPosef kIdentity {{0, 0, 0, 1}, {0, 0, 0}};

  XrVector3f vadd(const XrVector3f &a, const XrVector3f &b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
  }
  XrVector3f vsub(const XrVector3f &a, const XrVector3f &b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
  }
  XrVector3f vcross(const XrVector3f &a, const XrVector3f &b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  }
  XrQuaternionf qconj(const XrQuaternionf &q) {
    return {-q.x, -q.y, -q.z, q.w};
  }
  XrQuaternionf qnorm(const XrQuaternionf &q) {
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(n > 1e-6f)) return {0, 0, 0, 1};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
  }
  // 旋轉向量（軸×弧度）→ 四元數
  XrQuaternionf qexp(const XrVector3f &w) {
    const float a = std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z);
    if (a < 1e-7f) return {w.x * 0.5f, w.y * 0.5f, w.z * 0.5f, 1.0f};
    const float k = std::sin(a * 0.5f) / a;
    return {w.x * k, w.y * k, w.z * k, std::cos(a * 0.5f)};
  }

  // 4x4 矩陣，row-major（m[r*4+c]）
  struct Mat4 {
    float m[16];
  };

  Mat4 mmul(const Mat4 &a, const Mat4 &b) {
    Mat4 r {};
    for (int i = 0; i < 4; i++) {
      for (int j = 0; j < 4; j++) {
        float v = 0;
        for (int k = 0; k < 4; k++) v += a.m[i * 4 + k] * b.m[k * 4 + j];
        r.m[i * 4 + j] = v;
      }
    }
    return r;
  }

  // 姿態 → 矩陣；sx、sy 是套在本地 x、y 軸上的縮放（平面層的寬高）
  Mat4 pose_matrix(const XrPosef &p, float sx = 1, float sy = 1) {
    const XrVector3f x = qrot(p.orientation, {1, 0, 0}), y = qrot(p.orientation, {0, 1, 0}), z = qrot(p.orientation, {0, 0, 1});
    return {{
      x.x * sx, y.x * sy, z.x, p.position.x,
      x.y * sx, y.y * sy, z.y, p.position.y,
      x.z * sx, y.z * sy, z.z, p.position.z,
      0, 0, 0, 1,
    }};
  }

  // OpenXR 的 fov → Vulkan 的投影（clip 的 y 向下、z 0..1）
  Mat4 proj_matrix(const XrFovf &f) {
    const float tl = std::tan(f.angleLeft), tr = std::tan(f.angleRight), tu = std::tan(f.angleUp), td = std::tan(f.angleDown);
    const float n = 0.05f, fa = 100.0f;
    return {{
      2 / (tr - tl), 0, (tr + tl) / (tr - tl), 0,
      0, -2 / (tu - td), -(tu + td) / (tu - td), 0,
      0, 0, fa / (n - fa), n * fa / (n - fa),
      0, 0, -1, 0,
    }};
  }
  constexpr float kHeadHeight = 1.6f;

  // ---------------------------------------------------------------- 物件

  constexpr uint32_t kSwapchainImages = 3;

  struct Session;

  struct Instance {
    std::mutex m;
    std::vector<std::string> paths;
    std::deque<XrEventDataBuffer> events;
    Session *session = nullptr;
    Config cfg;
    std::vector<struct ActionSet *> sets;  // §REVIEW-1215 R032：xrDestroyActionSet 會從這裡移除並刪除
    std::vector<struct Action *> actions;  // §REVIEW-1215 R032：xrDestroyAction 會從這裡移除並刪除
  };

  struct Swapchain {
    Session *session;
    XrSwapchainCreateInfo ci;
    VkImage images[kSwapchainImages] {};
    VkDeviceMemory mems[kSwapchainImages] {};
    VkFormat vk_image_format = VK_FORMAT_UNDEFINED;  // D3D11：DXVK 建影像時實際用的格式（sRGB 的 swapchain 底下是 UNORM）；UNDEFINED＝同 vk_format
    VkFormat vk_format = VK_FORMAT_UNDEFINED;  // 影像的 Vulkan 格式（Vulkan binding＝ci.format；D3D11 binding 由 DXGI 格式換算）
    bool depth = false;
#if defined(_WIN32)
    // D3D11 binding：影像是遊戲裝置上的貼圖（我們持有一個參照）；images[] 是 DXVK 底下的 VkImage（不歸我們管）
    ID3D11Texture2D *d3d_tex[kSwapchainImages] {};
    IDXGIVkInteropSurface *d3d_surf[kSwapchainImages] {};
#endif
    uint32_t next = 0;
    std::deque<uint32_t> acquired;
    int last_released = -1;
    uint64_t releases = 0;
    uint32_t id = 0;  // 建立順序
    uint64_t serial = next_serial();  // §XR-QUAD：整個行程裡不重複。id 每一場從 0 起算，layer 的複本卻跟著 VkDevice 留到下一場，用 id 會認成上一場的畫面
    static uint64_t next_serial() {
      static std::atomic<uint64_t> n {0};
      return ++n;
    }
    int eye_role = -1;  // 顏色 swapchain：0 左、1 右；深度為 -1（一卡一眼的 eye_state 用）
    bool proj_listed = false;  // 影像已經加進 eye_state 的 proj_image（投影層引用過）
  };

  // ── 一卡一眼：給雙卡鏡像（Vulkan layer、測試程式）讀的眼別狀態，$XDG_RUNTIME_DIR/viple-vr/eye_state ──
  VipleEyeState *g_eye = nullptr;

  void *g_eye_map = nullptr;  // eye_state 的對映；g_eye 只有在這個行程擁有它時才指過去

  // 這個 pid 的行程還在不在（只拿來判斷 eye_state 的擁有者）
  bool eye_owner_alive(uint32_t pid) {
    if (!pid) return false;
#if defined(_WIN32)
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;  // 開不了但存在（權限不同）也算還在
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t) pid, 0) == 0 || errno == EPERM;
#endif
  }

  void eye_claim(void *p) {
    g_eye = (VipleEyeState *) p;
    g_eye->magic = kVipleEyeMagic;
    g_eye->flags = 0;
    g_eye->pid = plat::process_id();
    g_eye->sc_count = 0;
    g_eye->proj_count = 0;
    g_eye->proj_rect_seq = 0;
    g_eye->proj_rect_reserved = 0;
    memset(g_eye->proj_view, 0, sizeof(g_eye->proj_view));
    __atomic_store_n(&g_eye->active_eye, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_eye->color_swapchains, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_eye->frame_tick, 0ull, __ATOMIC_RELEASE);
  }

  // §EYE-STATE-OWNER（2026-12-21）：eye_state 是各行程共用的同一個檔。原本每次 xrCreateInstance 都無條件重設，
  // 場次進行中 Steam 用戶端自己再建一次 instance（建了馬上銷毀，像是探測），就把遊戲正在用的影像清單清掉：
  // 分眼 layer 從此認不出 swapchain、擷取停住，11 秒後主機判 frames_stalled 退回單顯卡（使用者實際遇到）。
  // 別的行程還活著、而且已經登記了影像時，這裡不接手；真的要開圖形 session 時（eye_claim_deferred）才接手。
  void eye_open() {
    plat::ensure_dir(plat::runtime_dir());
    void *p = plat::map_shared_file(plat::runtime_path("eye_state"), sizeof(VipleEyeState), true);
    if (!p) return;
    g_eye_map = p;
    const auto *cur = (const VipleEyeState *) p;
    const uint32_t self = plat::process_id();
    const uint32_t owner = cur->pid;
    if (cur->magic == kVipleEyeMagic && owner != 0 && owner != self &&
        (__atomic_load_n(&cur->flags, __ATOMIC_ACQUIRE) & kVipleEyeFlagImages) && eye_owner_alive(owner)) {
      g_eye = nullptr;
      logf("[VIPLE-VR-DUAL] eye_state is in use by pid=%u - this instance (pid=%u) leaves it alone until it opens a session", owner, self);
      return;
    }
    eye_claim(p);
  }

  // 這個行程真的要開圖形 session：先前因為別人在用而沒接手的，現在接手。回傳是否剛接手。
  bool eye_claim_deferred() {
    if (!g_eye_map) return false;
    const uint32_t prev = ((const VipleEyeState *) g_eye_map)->pid;
    // 建 instance 時接手過，但在登記影像之前又被別的行程（Steam 的探測）拿走：pid 不是自己就要再接手一次，
    // 否則 layer 整場比對不到擁有者。這時本行程還沒有登記任何 swapchain，重設不會弄丟東西
    if (g_eye && prev == plat::process_id()) return false;
    eye_claim(g_eye_map);
    logf("[VIPLE-VR-DUAL] eye_state taken over from pid=%u by pid=%u (session created)", prev, g_eye->pid);
    return true;
  }

  void eye_set(int e) {
    if (g_eye) __atomic_store_n(&g_eye->active_eye, e, __ATOMIC_RELEASE);
  }

  // 顏色 swapchain 的影像清單（layer 靠它認出「遊戲把哪張貼圖複製到哪一層」）。呼叫端持有 inst->m
  void eye_add_images(const VkImage *images, uint32_t n, uint32_t w, uint32_t h, uint32_t layers, uint32_t format, bool layer_capture) {
    if (!g_eye) return;
    uint32_t c = g_eye->sc_count;
    for (uint32_t i = 0; i < n && c < kVipleEyeMaxImages; i++) g_eye->sc_image[c++] = (uint64_t) images[i];
    g_eye->sc_width = w;
    g_eye->sc_height = h;
    g_eye->sc_layers = layers;
    g_eye->sc_format = format;
    __atomic_store_n(&g_eye->sc_count, c, __ATOMIC_RELEASE);
    __atomic_store_n(&g_eye->flags, kVipleEyeFlagImages | (layer_capture ? kVipleEyeFlagLayerCapture : 0u) | (g_eye->flags & (kVipleEyeFlagProj | kVipleEyeFlagProjEye | kVipleEyeFlagProjRect)), __ATOMIC_RELEASE);
  }
  // 投影層引用過的顏色 swapchain：overlay 的平面層也是顏色 swapchain，layer 要分得出哪些才是眼睛的畫面。呼叫端持有 inst->m
  // eye：這個 swapchain 在投影層是哪一眼（0 左、1 右、2 兩眼共用一個兩層的 swapchain），layer 分「每眼一個 swapchain」的左右用
  void eye_add_proj(const VkImage *images, uint32_t n, int eye) {
    if (!g_eye) return;
    uint32_t c = g_eye->proj_count;
    for (uint32_t i = 0; i < n && c < kVipleEyeMaxImages; i++) {
      g_eye->proj_eye[c] = (int8_t) eye;
      g_eye->proj_image[c++] = (uint64_t) images[i];
    }
    __atomic_store_n(&g_eye->proj_count, c, __ATOMIC_RELEASE);
    __atomic_store_n(&g_eye->flags, g_eye->flags | kVipleEyeFlagProj | kVipleEyeFlagProjEye, __ATOMIC_RELEASE);
  }
  // 投影層每眼的 imageRect 與 imageArrayIndex（0 左、1 右）。只在有變動時以 seqlock 更新，供雙卡 layer 裁切與重建擷取環。呼叫端持有 inst->m
  void eye_set_proj_views(const viple_xr::EyeSource eyes[2], const bool valid[2]) {
    if (!g_eye) return;
    bool changed = !(g_eye->flags & kVipleEyeFlagProjRect);
    for (int v = 0; v < 2; v++) {
      if (!valid[v]) continue;
      const auto &pv = g_eye->proj_view[v];
      const XrRect2Di &r = eyes[v].rect;
      if (!pv.valid || pv.x != r.offset.x || pv.y != r.offset.y || pv.w != r.extent.width || pv.h != r.extent.height || pv.array_index != eyes[v].array_index) {
        changed = true;
      }
    }
    if (!changed) return;
    const uint32_t seq = g_eye->proj_rect_seq;
    __atomic_store_n(&g_eye->proj_rect_seq, seq + 1u, __ATOMIC_RELAXED);
    std::atomic_thread_fence(std::memory_order_release);
    for (int v = 0; v < 2; v++) {
      if (!valid[v]) continue;
      g_eye->proj_view[v].x = eyes[v].rect.offset.x;
      g_eye->proj_view[v].y = eyes[v].rect.offset.y;
      g_eye->proj_view[v].w = eyes[v].rect.extent.width;
      g_eye->proj_view[v].h = eyes[v].rect.extent.height;
      g_eye->proj_view[v].array_index = eyes[v].array_index;
      g_eye->proj_view[v].valid = 1u;
    }
    __atomic_store_n(&g_eye->proj_rect_seq, seq + 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_eye->flags, g_eye->flags | kVipleEyeFlagProjRect, __ATOMIC_RELEASE);
    logf("投影層每眼區域更新進 eye_state：L=(%d,%d %dx%d arr=%u) R=(%d,%d %dx%d arr=%u)",
      g_eye->proj_view[0].x, g_eye->proj_view[0].y, g_eye->proj_view[0].w, g_eye->proj_view[0].h, g_eye->proj_view[0].array_index,
      g_eye->proj_view[1].x, g_eye->proj_view[1].y, g_eye->proj_view[1].w, g_eye->proj_view[1].h, g_eye->proj_view[1].array_index);
  }
  void eye_remove_images(const VkImage *images, uint32_t n) {
    if (!g_eye) return;
    uint32_t c = g_eye->sc_count, w = 0;
    for (uint32_t i = 0; i < c && i < kVipleEyeMaxImages; i++) {
      bool gone = false;
      for (uint32_t k = 0; k < n; k++) gone = gone || g_eye->sc_image[i] == (uint64_t) images[k];
      if (!gone) g_eye->sc_image[w++] = g_eye->sc_image[i];
    }
    __atomic_store_n(&g_eye->sc_count, w, __ATOMIC_RELEASE);
    c = g_eye->proj_count, w = 0;
    for (uint32_t i = 0; i < c && i < kVipleEyeMaxImages; i++) {
      bool gone = false;
      for (uint32_t k = 0; k < n; k++) gone = gone || g_eye->proj_image[i] == (uint64_t) images[k];
      if (!gone) g_eye->proj_eye[w] = g_eye->proj_eye[i], g_eye->proj_image[w++] = g_eye->proj_image[i];
    }
    __atomic_store_n(&g_eye->proj_count, w, __ATOMIC_RELEASE);
  }

  // ── 動作系統 ──
  // 手把上的一個輸入來源（touch_controller 的元件；simple_controller 的 select／menu 對到扳機與選單鍵）
  enum Comp : uint8_t {
    C_NONE,
    C_GRIP_POSE,
    C_AIM_POSE,
    C_TRIGGER_VALUE,
    C_TRIGGER_TOUCH,
    C_SQUEEZE_VALUE,
    C_STICK,  // 二維
    C_STICK_X,
    C_STICK_Y,
    C_STICK_CLICK,
    C_STICK_TOUCH,
    C_A_CLICK,  // 右手 A、左手 X
    C_A_TOUCH,
    C_B_CLICK,  // 右手 B、左手 Y
    C_B_TOUCH,
    C_MENU_CLICK,
    C_SYSTEM_CLICK,
    C_THUMBREST_TOUCH,
    C_HAPTIC,
  };

  struct Source {
    int hand;  // 0 左、1 右
    Comp comp;
    XrPath path;
  };

  struct ActionSet {
    Instance *inst;
    std::string name;
    bool attached = false;
  };

  struct ActionState {
    bool active = false;
    bool b = false;
    float v[2] {0, 0};
    bool changed = false;
    XrTime last_change = 0;
  };

  struct Action {
    ActionSet *set;
    XrActionType type;
    std::string name;
    struct Suggested {
      XrPath profile;
      XrPath binding;
    };
    std::vector<Suggested> suggested;
    std::vector<Source> sources;  // attach 時依選中的互動設定檔解出來
    ActionState st[3];  // 0 左、1 右、2 不分手（兩手合併）
  };

  struct Space {
    Session *session;
    bool is_action = false;
    XrReferenceSpaceType type = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XrPosef offset = kIdentity;
    Action *action = nullptr;
    int slot = 2;  // 動作空間的 subactionPath：0 左、1 右、2 沒指定
  };

  struct Session {
    Instance *inst;
    VkInstance vk_instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    bool running = false;
    bool frame_begun = false;
    XrSessionState state = XR_SESSION_STATE_IDLE;
    int64_t next_frame_ns = 0;
    int64_t period_ns = 0;  // §VR-RT-PACE：最近一格用的週期（停頓診斷用）；0＝還沒有 xrWaitFrame
    int64_t last_display_ns = 0;  // §VR-RT-PACE：上一次回報的 predictedDisplayTime
    bool pace_on = false;  // 上一格有沒有照 server 的指令走（變了才印）
    viple_xr::PaceCmd pace_cmd {};  // 上一格用的指令
    int32_t pace_ppm = 0;
    int64_t pace_ack_ns = 0;  // 上次寫回報的時刻
    int64_t start_ns = 0;
    uint64_t frames_waited = 0, frames_ended = 0;
    // §VR-FRUC-SRV（Linux）：最近一次 xrLocateViews 給遊戲的頭部姿態。xrEndFrame 用同一個 displayTime 對到它，
    // 蓋章的就是遊戲這一幀真的拿去算圖的那顆，不是 EndFrame 當下又讀到的新姿態。
    // §VR-STAMP-FRAME（2026-12-16）：以 displayTime 為鍵留最近 4 筆，不只留最後一次。多執行緒的原生 OpenXR 引擎（Unity）主執行緒
    // 已經替第 N+1 幀呼叫 xrLocateViews 時，繪圖執行緒才 release 第 N 幀；只看「最近一次」會把 N+1 的姿態蓋到第 N 幀上（轉頭時抖動）。
    struct LocatedHead {
      XrTime time = 0;  // 0＝空格
      XrPosef head = kIdentity;
      uint32_t sample = 0;
    };
    LocatedHead located_ring[4];
    uint32_t located_next = 0;
    // §VR-STAMP-EARLY（2026-12-15）：xrWaitFrame 給的 predictedDisplayTime（依序排隊），以及這一幀是否已在 release 時先蓋過章。
    // 第 N+1 幀的 xrWaitFrame 可能早於第 N 幀的 xrBeginFrame 完成，所以 BeginFrame 依呼叫順序取最舊的一個，不取「最近一次」
    std::deque<XrTime> waited_times;
    struct WaitedLate {
      XrTime display = 0;
      uint32_t code = 0;
      int64_t wait_ns = 0;  // §VR-CAP-WAIT：這一幀在 xrWaitFrame 等擷取 fence 的時間（給 FrameMsg 的 t_submit 補回）
    };
    WaitedLate waited_late[8] = {};  // §VR-LATCH-ONTIME：最近幾次 xrWaitFrame 離格線多遠，用它回報的顯示時間查
    uint32_t waited_late_n = 0;
    uint32_t late_code_for(XrTime display) const {
      for (const WaitedLate &w : waited_late) {
        if (w.display == display && display != 0) return w.code;
      }
      return 0;
    }
    int64_t wait_ns_for(XrTime display) const {
      for (const WaitedLate &w : waited_late) {
        if (w.display == display && display != 0) return w.wait_ns;
      }
      return 0;
    }
    XrTime begun_display_time = 0;  // 目前這一幀（最近一次 xrBeginFrame）的顯示時間
    uint64_t early_stamp_seq = 0;
    XrTime early_stamp_time = 0;  // 那次提早蓋章用的顯示時間
    uint64_t early_stamps = 0;
    uint64_t stamp_mismatch = 0;  // 提早蓋章用的顯示時間和 xrEndFrame 交出來的不同（該是 0；不是 0 代表幀對錯了）
    int64_t last_stat_ns = 0;
    uint64_t last_stat_frames = 0;
    // §VR-HEAD-SMOOTH：頭部位置平滑器與每 10 秒外插統計的上一行時刻（呼叫端持有 inst->m）
    viple_xr::head_smoother_t head_smoother;
    int64_t head_stat_ns = 0;
    // 停頓診斷：一幀裡各個呼叫的時刻（單調時鐘）。兩次 xrEndFrame 相隔超過 1.6 個週期就印一行，看得出時間花在哪一段。
    int64_t ft_wait_in = 0, ft_wait_out = 0, ft_begin = 0, ft_acq_first = 0, ft_rel_last = 0;
    int64_t ft_prev_end_in = 0, ft_prev_end_out = 0;
    uint64_t hitches = 0, hitches_stat = 0;
    int64_t hitch_max_ns = 0;
    uint32_t swapchain_count = 0;
    uint32_t color_swapchain_count = 0;
    uint64_t frame_seq = 0;  // 寫進 eye_state.frame_tick，與合成程式的 tick 對齊
    // §VR-CAP-WAIT：一卡一眼時 layer 透過 viple_dualgpu_capture_status 公布的每幀完成狀態（關閉或舊 layer 時是 nullptr／nullptr）
    viple_vr_capture::StatusFn layer_status_fn = nullptr;
    viple_vr_capture::Status *layer_status = nullptr;
    bool swap_eyes = false;  // §DUAL-SWAP-EYES：本場次 xrLocateViews 是否把左右眼對調，xrCreateSession 決定一次
    int64_t pending_layer_wait_ns = 0;  // 最近一次 xrWaitFrame 等的時間，xrBeginFrame 時寫進 layer_status 的 waits[]（給 layer 調整 FrameMsg 的 t_submit）
    uint64_t layer_requery_from = 0;  // §DUAL-ABANDON：第一個顏色 swapchain 建立時的 frame_seq（§VR-DUAL-LATEDECLINE 的重問從這裡起算）；投影層第一次出現時往後移一次
    bool proj_seen = false;  // 投影層引用過顏色 swapchain（layer_requery_from 已經往後移過）
    // 動作系統
    bool attached = false;
    XrPath profile = XR_NULL_PATH;  // attach 時選中的互動設定檔（touch 或 simple）；沒有可用的就是 0
    XrPath reported_profile[2] {XR_NULL_PATH, XR_NULL_PATH};  // 目前回報給程式的（手把沒在追蹤時是 0）
    bool hand_active[2] {false, false};  // 最近一次 xrSyncActions 看到的
    uint64_t syncs = 0;
    int64_t last_input_log_ns = 0;
    uint32_t cfg_gen_seen = 0;
    uint32_t play_area_logged = 0xffffffffu;  // §VR-PLAYAREA-LINUX：上次印過的值（變了才再印）
    uint64_t haptics = 0;
    std::vector<Swapchain *> swapchains;
    std::vector<Space *> spaces;  // §REVIEW-1215 R032：已建立的 Space 清單（驗證 handle 存活與歸屬）
    std::vector<viple_xr::QuadDraw> quads_scratch;  // §REVIEW-1215 R032：xrEndFrame 重用容量，避免每幀配置 vector
    // §XR-QUAD：平面層的計數，以及一卡一眼時交給 layer 畫
    viple_xr_quads::Log quad_log;
    viple_xr_quads::CallGate quad_gate;
    viple_xr_quads::ExportFn quad_fn = nullptr;
    uint32_t quad_status = ~0u, quad_status_logs = 0;  // 上次印過的結果（變了才印，一場最多 30 行）
    viple_xr::Capture capture;
#if defined(_WIN32)
    // D3D11 binding（XR_KHR_D3D11_enable，只接 DXVK）：遊戲的裝置與 DXVK 的 interop（各持有一個參照）
    bool d3d11 = false;
    ID3D11Device *d3d_dev = nullptr;
    IDXGIVkInteropDevice *d3d_iop = nullptr;
#endif
  };

#if defined(_WIN32)
  // DXVK 的送出佇列鎖：runtime 自己送指令前，先把 D3D11 累積的指令送出（擷取要看到遊戲剛複製進 swapchain 的內容），再上鎖
  void d3d_queue_lock(void *ctx) {
    auto *iop = (IDXGIVkInteropDevice *) ctx;
    iop->FlushRenderingCommands();
    iop->LockSubmissionQueue();
  }
  void d3d_queue_unlock(void *ctx) {
    ((IDXGIVkInteropDevice *) ctx)->ReleaseSubmissionQueue();
  }
#endif

  // 遊戲的 VkDevice 上等 GPU 閒置。D3D11 binding 的 queue 是 DXVK 在用的，要拿它的鎖（vkDeviceWaitIdle 需要外部同步所有 queue）
  void session_wait_idle(Session *s) {
#if defined(_WIN32)
    if (s->d3d11) {
      d3d_queue_lock(s->d3d_iop);
      vkDeviceWaitIdle(s->dev);
      d3d_queue_unlock(s->d3d_iop);
      return;
    }
#endif
    vkDeviceWaitIdle(s->dev);
  }

  // swapchain 影像現在（平常）所在的 layout。Vulkan binding 的遊戲交回來時是 COLOR_ATTACHMENT_OPTIMAL（原本的假設）；
  // D3D11 binding 每次問 DXVK（NVIDIA 回 GENERAL、Intel 回 SHADER_READ_ONLY_OPTIMAL，不能寫死）
  VkImageLayout swapchain_layout(const Swapchain *sc, uint32_t idx) {
#if defined(_WIN32)
    if (sc->d3d_surf[idx]) {
      VkImage img = VK_NULL_HANDLE;
      VkImageLayout lay = VK_IMAGE_LAYOUT_GENERAL;
      if (SUCCEEDED(sc->d3d_surf[idx]->GetVulkanImageInfo(&img, &lay, nullptr))) return lay;
      return VK_IMAGE_LAYOUT_GENERAL;
    }
#endif
    (void) sc;
    (void) idx;
    return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  }

  Instance *g_instance = nullptr;  // 同一個行程一次只有一個

#define CHECK_INSTANCE(h) \
  Instance *inst = (Instance *) (h); \
  if (!inst || inst != g_instance) return XR_ERROR_HANDLE_INVALID

  // §REVIEW-1215 R032：外部傳進來的 Space／Swapchain／Action／ActionSet 都是原始指標，
  // 不能只判斷非空就解參考（偽造、重複 destroy、舊 session 的 handle 都會 UAF／double free）。
  // 以 instance／session 持有的清單做線性比對確認存活與歸屬（呼叫端持有對應的鎖）。
  bool space_registered_locked(Session *s, const Space *sp) {
    if (!s || !sp) return false;
    for (const Space *x : s->spaces) {
      if (x == sp) return true;
    }
    return false;
  }

  bool swapchain_registered_locked(Session *s, const Swapchain *sc) {
    if (!s || !sc) return false;
    for (const Swapchain *x : s->swapchains) {
      if (x == sc) return true;
    }
    return false;
  }

  bool actionset_registered_locked(Instance *inst, const ActionSet *as) {
    if (!inst || !as) return false;
    for (const ActionSet *x : inst->sets) {
      if (x == as) return true;
    }
    return false;
  }

  bool action_registered_locked(Instance *inst, const Action *a) {
    if (!inst || !a) return false;
    for (const Action *x : inst->actions) {
      if (x == a) return true;
    }
    return false;
  }

  void push_state(Instance *inst, Session *s, XrSessionState st) {
    s->state = st;
    XrEventDataBuffer buf {XR_TYPE_EVENT_DATA_BUFFER};
    auto *ev = (XrEventDataSessionStateChanged *) &buf;
    ev->type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED;
    ev->next = nullptr;
    ev->session = (XrSession) s;
    ev->state = st;
    ev->time = mono_ns();
    inst->events.push_back(buf);
  }

  // ── 共享檔（版面在 viple_xr_track.h；目錄＝$XDG_RUNTIME_DIR/viple-vr，跟 capture.sock 同一個）──

  std::string shm_path(const char *name) {
    plat::ensure_dir(plat::runtime_dir());
    return plat::runtime_path(name);
  }

  // create=false：server 還沒建檔時回 nullptr，約每秒重試一次（程式可以比 server 的場次早啟動）
  // §VR-IPC 連上時一律用 server 給的 memfd（容器裡看不到這個目錄的檔）。
  void *map_shm(const char *name, bool create, void *&slot, int64_t &retry_ns) {
    const uint32_t region = !strcmp(name, "tracking") ? viple_vr_ipc::kRegionTracking : !strcmp(name, "stamp") ? viple_vr_ipc::kRegionStamp : viple_vr_ipc::kRegionHaptic;
    if (void *p = viple_xr::ipc_region_ptr(region)) {
      if (slot != p) {
        slot = p;  // 舊的對映不 munmap：別的執行緒可能還拿著它（只有一頁）
        logf("共享區 %s 用 server 給的 memfd", name);
      }
      return slot;
    }
    if (slot) return slot;
    const int64_t now = mono_ns();
    if (now < retry_ns) return nullptr;
    retry_ns = now + 1000000000ll;
    void *p = plat::map_shared_file(shm_path(name), viple_xr::kTrackMapBytes, create);
    if (!p) return nullptr;
    slot = p;
    logf("共享檔 %s 已對映", shm_path(name).c_str());
    return slot;
  }

  // 一次讀到的整筆追蹤。ok＝檔案在、有場次在跑、而且收過至少一筆。
  struct Track {
    bool ok = false;
    bool cfg = false;  // 有這一場協商到的視角與眼距
    bool hand[2] {false, false};  // 手把有在追蹤（旗標齊、資料沒過期）
    viple_xr::TrackShm s {};
  };

  constexpr int64_t kHandStaleNs = 500000000ll;  // 這麼久沒收到新的追蹤＝手把當作離線（頭維持最後的姿態）

  std::mutex g_shm_m;  // 只保護對映的建立（xrLocateSpace 可能從多條執行緒進來）

  // §VR-XR-PORT W3（2026-12-08）seqlock 每次都讀到「寫到一半」時用的上一筆完整資料。
  // 原本 6 次都撞到寫入中就回一筆空的（ok=false）：那一次呼叫頭部變成預設姿態 (0,1.6,0)、手把變成無效、按鍵全放開。
  // 寫入方（server 的追蹤執行緒）在奇數 seq 期間被系統搶走 CPU 時，6 次緊密重試會全撞上。W3 在 Windows 上經 OpenComposite
  // 跑的頭兩場（各 600 幀）各有一幀頭部變成 (0,1.6,0)／一手無效，而那個值只有這條路徑會給。改成後三次先讓出 CPU、仍失敗才退回
  // 上一筆；之後 19 場（約 1.7 萬幀）沒有再出現，也沒有走到退路（主要是讓出 CPU 就夠了，退路是最後的保險）。資料每幾 ms 就更新，退回上一筆的誤差遠小於跳回原點。
  struct TrackLast {
    std::mutex m;
    bool have = false;
    Track t;
    uint64_t torn = 0, torn_logged = 0;
    int64_t log_ns = 0;
  };
  TrackLast g_track_last;

  void hands_fresh(Track &t) {
    const bool fresh = mono_ns() - t.s.arrival_ns < kHandStaleNs;
    t.hand[0] = fresh && (t.s.flags & viple_xr::kTrkLeft) && (t.s.input[0].flags & viple_xr::kCtrlActive);
    t.hand[1] = fresh && (t.s.flags & viple_xr::kTrkRight) && (t.s.input[1].flags & viple_xr::kCtrlActive);
  }

  Track read_track() {
    static void *slot = nullptr;
    static int64_t retry = 0;
    Track t;
    const viple_xr::TrackShm *shm;
    {
      std::lock_guard lk(g_shm_m);
      shm = (const viple_xr::TrackShm *) map_shm("tracking", false, slot, retry);
    }
    if (!shm) return t;
    for (int n = 0; n < 6; n++) {
      if (n >= 3) std::this_thread::yield();  // 前三次緊密重試；之後讓出 CPU，給被搶走的寫入方把這一筆寫完
      const uint32_t s1 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
      if (s1 & 1u) continue;
      std::memcpy(&t.s, shm, sizeof(t.s));
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      const uint32_t s2 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
      if (s1 != s2) continue;
      const bool valid = t.s.magic == viple_xr::kTrackMagic && t.s.version == viple_xr::kTrackVersion && t.s.session_open;
      if (valid) {
        t.cfg = t.s.cfg_gen != 0;
        if (t.s.arrival_ns != 0) {
          t.ok = true;
          hands_fresh(t);
        }
      }
      std::lock_guard lk(g_track_last.m);
      g_track_last.have = t.ok;  // 完整讀到「沒有資料」（場次關了等）也要記下來，退路不能拿更早的資料頂替
      if (t.ok) g_track_last.t = t;
      return t;
    }
    // 六次都撞到寫入中：退回上一筆完整資料（手把是否過期照現在的時間重算）
    std::lock_guard lk(g_track_last.m);
    g_track_last.torn++;
    const int64_t now = mono_ns();
    if (now - g_track_last.log_ns >= 5000000000ll) {
      logf("tracking 讀取：寫入方寫到一半、重試用完 %llu 次（累計 %llu），%s", (unsigned long long) (g_track_last.torn - g_track_last.torn_logged),
        (unsigned long long) g_track_last.torn, g_track_last.have ? "改用上一筆完整資料" : "還沒有完整資料可用");
      g_track_last.torn_logged = g_track_last.torn;
      g_track_last.log_ns = now;
    }
    if (!g_track_last.have) return t;
    Track r = g_track_last.t;
    hands_fresh(r);
    return r;
  }

  // §ASYM-VRS-GAZE：給同一個行程的雙卡 layer 取 B 那隻眼的視線 NDC 中心（x 右正、y 下正）。
  // 回傳 true＝有效；*arrival_ns 是主機收到的時刻（給 layer 判斷 250 ms）。對調兩眼時 B 畫的是左眼。
  bool gaze_ndc(float *x, float *y, int64_t *arrival_ns) {
    if (x) *x = 0.0f;
    if (y) *y = 0.0f;
    if (arrival_ns) *arrival_ns = 0;
    const Track trk = read_track();
    if (!trk.ok || !trk.cfg) return false;
    const viple_xr::TrackGaze &g = trk.s.gaze;
    if (g.writes != trk.s.writes || (g.flags & viple_xr::kGazeValid) == 0) return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    const bool swap = vswap::enabled((vswap::decision_e) g_swap_eyes_state.load(std::memory_order_acquire));
    const int eye = swap ? 0 : 1;  // 對調時 B 畫左眼（第 0 眼），否則畫右眼（第 1 眼）
    if (!std::isfinite(g.tx[eye]) || !std::isfinite(g.ty[eye])) return false;
    float nx = 0.0f, ny = 0.0f;
    if (!vrsmap::tan_to_ndc(g.tx[eye], g.ty[eye], trk.s.fov_tan[eye][0], trk.s.fov_tan[eye][1], trk.s.fov_tan[eye][2], trk.s.fov_tan[eye][3], &nx, &ny))
      return false;
    if (x) *x = nx;
    if (y) *y = ny;
    if (arrival_ns) *arrival_ns = g.arrival_ns;
    return g.arrival_ns > 0;
  }

  // 世界座標（STAGE）裡的一個姿態與它的速度。速度照 OpenXR 的定義：都在世界座標軸上。
  struct Located {
    XrPosef pose = kIdentity;
    XrVector3f lin {0, 0, 0}, ang {0, 0, 0};
    bool valid = true;
  };

  // server 給的姿態是預測到 pose_time_ns 的；外插到呼叫端要的時刻（線速度、角速度都當常數）。
  // 外插量夾在 [-50, +100] ms：時鐘沒對好或資料停了的時候不會把手甩出去。
  Located predict_pose(const viple_xr::TrackShm &s, int idx, XrTime t) {
    const viple_xr::TrackPose &p = s.pose[idx];
    Located l;
    l.pose.position = {p.pos[0], p.pos[1], p.pos[2]};
    l.pose.orientation = qnorm({p.rot[0], p.rot[1], p.rot[2], p.rot[3]});
    l.lin = {p.lin_vel[0], p.lin_vel[1], p.lin_vel[2]};
    l.ang = {p.ang_vel[0], p.ang_vel[1], p.ang_vel[2]};
    if (t > 0 && s.pose_time_ns > 0) {
      const float dt = std::clamp((float) ((double) (t - s.pose_time_ns) * 1e-9), -0.05f, 0.1f);
      l.pose.position = {l.pose.position.x + l.lin.x * dt, l.pose.position.y + l.lin.y * dt, l.pose.position.z + l.lin.z * dt};
      l.pose.orientation = qnorm(qmul(qexp({l.ang.x * dt, l.ang.y * dt, l.ang.z * dt}), l.pose.orientation));
    }
    return l;
  }

  // 戳記共享區（戳記與 §VR-RT-PACE 的回報都寫在這裡）。呼叫端持有 inst->m（單一寫入者）
  viple_xr::StampShm *stamp_shm() {
    static void *slot = nullptr;
    static int64_t retry = 0;
    return (viple_xr::StampShm *) map_shm("stamp", true, slot, retry);
  }

  // §VR-RT-PACE：告訴 server 指令收到了、已經用哪個更新率。呼叫端持有 inst->m
  void publish_pace_ack(const viple_xr::PaceCmd &c, int32_t ppm, int64_t now) {
    viple_xr::StampShm *shm = stamp_shm();
    if (!shm) return;
    viple_xr::PaceAck &a = shm->pace;
    // 上一個行程可能在寫到一半時被收掉：從偶數往上數，寫完一定是偶數
    const uint32_t base = (__atomic_load_n(&a.seq, __ATOMIC_RELAXED) + 1u) & ~1u;
    __atomic_store_n(&a.seq, base + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    a.epoch = c.epoch;
    a.hz_gen = c.hz_gen;
    a.hz_mhz = c.hz_mhz;
    a.ppm = ppm;
    a.pad = 0;
    a.seen_ns = now;
    __atomic_store_n(&a.seq, base + 2u, __ATOMIC_RELEASE);
  }

  // §REVIEW-1215 R032：原本的 g_head_sample 全域變數由多條執行緒同時讀寫（xrLocateViews／xrLocateSpace／xrEndFrame），
  // 會撕裂或配錯幀；現在改成以參數回傳，不再經全域狀態傳遞。
  void publish_stamp(uint64_t tick, const XrPosef &pose, uint32_t sample_id, uint32_t late_code) {
    static void *repaired = nullptr;
    viple_xr::StampShm *mapped = stamp_shm();
    if (!mapped) return;
    if (repaired != mapped) {
      // 檔案（與 server 的 memfd）跨行程沿用。上一個程式若在寫到一半時被收掉（遊戲常被直接結束），seq 會停在奇數；不修的話
      // 這個行程每次寫完都落在奇數，server 每一幀都對不到姿態。接手時補成偶數（呼叫端持有 inst->m，單一寫入者）。
      repaired = mapped;
      if (__atomic_load_n(&mapped->seq, __ATOMIC_RELAXED) & 1u) {
        __atomic_fetch_add(&mapped->seq, 1u, __ATOMIC_RELEASE);
        logf("stamp 的 seqlock 停在奇數（上一個寫入者中途結束），已補正");
      }
    }
    __atomic_fetch_add(&mapped->seq, 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    mapped->magic = viple_xr::kStampMagic2;
    mapped->sample_id = sample_id;
    mapped->late_code = late_code;
    mapped->tick = tick;
    mapped->pos[0] = pose.position.x;
    mapped->pos[1] = pose.position.y;
    mapped->pos[2] = pose.position.z;
    mapped->rot[0] = pose.orientation.x;
    mapped->rot[1] = pose.orientation.y;
    mapped->rot[2] = pose.orientation.z;
    mapped->rot[3] = pose.orientation.w;
    // 最近幾幀各留一份：server 讀得晚（下一幀已經蓋章）或 layer 的幀晚到時還對得到
    mapped->hist_n = viple_xr::kStampHist;
    viple_xr::StampEntry &he = mapped->hist[tick % viple_xr::kStampHist];
    he.tick = tick;
    he.sample_id = sample_id;
    he.late_code = late_code;
    memcpy(he.pos, mapped->pos, sizeof(he.pos));
    memcpy(he.rot, mapped->rot, sizeof(he.rot));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_fetch_add(&mapped->seq, 1u, __ATOMIC_RELEASE);
  }

  // 呼叫端持有 inst->m（單一寫入者）
  void push_haptic(uint32_t device, uint32_t duration_us, float frequency_hz, float amplitude) {
    static void *slot = nullptr;
    static int64_t retry = 0;
    auto *ring = (viple_xr::HapticShm *) map_shm("haptic", true, slot, retry);
    if (!ring) return;
    ring->magic = viple_xr::kHapticMagic;
    const uint64_t n = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    ring->evt[n % viple_xr::kHapticSlots] = {device, duration_us, frequency_hz, amplitude, mono_ns()};
    __atomic_store_n(&ring->head, n + 1, __ATOMIC_RELEASE);
  }

  // 這個時刻是不是幀時刻（§VR-HEAD-SMOOTH：在 waited_times 裡或等於 begun_display_time）。呼叫端持有 inst->m
  bool head_frame_time(const Session *s, XrTime t) {
    if (t == 0) return false;
    if (t == s->begun_display_time) return true;
    for (XrTime w : s->waited_times) {
      if (w == t) return true;
    }
    return false;
  }

  // 平滑後的位置 + 同一筆樣本的轉動、線速度、角速度。§VR-HEAD-SMOOTH 第二輪：有角加速度時轉動用共用純函式
  // （ω·ec＋二次項，同位置的上限規則）；沒有就用舊的等角速度算式，逐位照舊。回報的角速度維持樣本的 ω。
  Located head_sample_located(const viple_xr::head_sample_t &h, const viple_xr::HeadVec3 &pos, XrTime t) {
    Located l;
    l.pose.position = {pos.x, pos.y, pos.z};
    l.pose.orientation = qnorm({h.rot[0], h.rot[1], h.rot[2], h.rot[3]});
    l.lin = {h.lin_vel[0], h.lin_vel[1], h.lin_vel[2]};
    l.ang = {h.ang_vel[0], h.ang_vel[1], h.ang_vel[2]};
    if (t > 0 && h.pose_time_ns > 0) {
      if (h.ang_ok) {
        const viple_xr::HeadRot rr = viple_xr::head_rot_at(h.ang_vel, h.ang_acc, h.gain, h.pose_time_ns, t);
        l.pose.orientation = qnorm(qmul(qexp({rr.rot.x, rr.rot.y, rr.rot.z}), l.pose.orientation));
      } else {
        const float dt = std::clamp((float) ((double) (t - h.pose_time_ns) * 1e-9), -0.05f, 0.1f);
        l.pose.orientation = qnorm(qmul(qexp({l.ang.x * dt, l.ang.y * dt, l.ang.z * dt}), l.pose.orientation));
      }
    }
    return l;
  }

  // 頭部在世界座標的姿態與速度。世界＝STAGE（地板在 y=0）。
  // 有 client 回送的姿態就用它（外插到 t）；沒有才用 yaw_deg 的測試擺動。
  // 全部呼叫點（xrLocateSpace、xrLocateViews、xrEndFrame）都持有 inst->m，平滑器狀態不需要另外上鎖。
  Located head_located(Session *s, XrTime t, const Track &trk, uint32_t *sample_out = nullptr) {
    if (trk.ok) {
      const bool frame_t = head_frame_time(s, t);
      if (viple_xr::head_smooth_on(trk.s)) {
        if (frame_t && s->head_smoother.can_advance(t)) {
          const viple_xr::HeadVec3 pos = s->head_smoother.advance(trk.s, t);
          const viple_xr::head_sample_t &used = s->head_smoother.used_sample();
          if (sample_out) *sample_out = used.sample_id;
          return head_sample_located(used, pos, t);
        }
        const viple_xr::HeadVec3 pos = s->head_smoother.peek(trk.s, t);
        const viple_xr::head_sample_t used = viple_xr::head_sample_t::from_track(trk.s);
        if (sample_out) *sample_out = used.sample_id;
        return head_sample_located(used, pos, t);
      }
      // 開關關閉或舊 server：整段照舊每次重讀；仍讓平滑器記外插統計，並在下次由關變開時直接到位
      if (frame_t && s->head_smoother.can_advance(t)) {
        (void) s->head_smoother.advance(trk.s, t);
      } else {
        s->head_smoother.note_off();
      }
      if (sample_out) *sample_out = trk.s.sample_id;
      return predict_pose(trk.s, 0, t);
    }
    // 沒有頭部追蹤（或場次關了）：下一次有資料時直接到位，不接續中斷前的落差
    s->head_smoother.note_off();
    Located l;
    l.pose.position = {0, kHeadHeight, 0};
    const double amp = s->inst->cfg.yaw_deg * M_PI / 180.0;
    if (amp > 0) {
      const double yaw = amp * std::sin((double) (t - s->start_ns) * 1e-9 * 2.0 * M_PI / 4.0);  // 4 秒一個來回
      l.pose.orientation = {0, (float) std::sin(yaw / 2), 0, (float) std::cos(yaw / 2)};
    }
    if (sample_out) *sample_out = 0;
    return l;
  }

  // aim 相對 grip 的姿態。client 只送 grip；這裡先用同一個姿態（指向＝grip 的 -Z）。
  // 真頭盔的手把 aim 與 grip 夾角因型號而異，要用實機量過再改。
  const XrPosef kAimFromGrip = kIdentity;

  // 剛體上偏移 off（本地座標）那一點的姿態與速度：線速度要加「角速度 × 力臂」。
  Located offset_located(const Located &base, const XrPosef &off) {
    Located l = base;
    const XrVector3f arm = qrot(base.pose.orientation, off.position);
    l.pose = pmul(base.pose, off);
    l.lin = vadd(base.lin, vcross(base.ang, arm));
    return l;
  }

  // 任何 space 在世界座標的姿態與速度。動作空間對應的手把沒在追蹤時 valid=false。
  // 讀 sp->action->sources 沒有上鎖：它只在 xrAttachSessionActionSets 寫一次，程式不該在 attach 途中定位。
  Located space_located(Space *sp, XrTime t, const Track &trk, uint32_t *sample_out = nullptr) {
    Located l;
    if (sp->is_action) {
      int hand = -1;
      Comp kind = C_NONE;
      if (sp->action) {
        for (const Source &src : sp->action->sources) {
          if (src.comp != C_GRIP_POSE && src.comp != C_AIM_POSE) continue;
          if (sp->slot != 2 && src.hand != sp->slot) continue;
          if (hand < 0 || (!trk.hand[hand] && trk.hand[src.hand])) {
            hand = src.hand;
            kind = src.comp;
          }
        }
      }
      if (hand < 0 || !trk.ok || !trk.hand[hand]) {
        l.valid = false;
        return l;
      }
      l = predict_pose(trk.s, 1 + hand, t);
      if (kind == C_AIM_POSE) l = offset_located(l, kAimFromGrip);
      return offset_located(l, sp->offset);
    }
    switch (sp->type) {
      case XR_REFERENCE_SPACE_TYPE_VIEW:
        l = head_located(sp->session, t, trk, sample_out);
        break;
      case XR_REFERENCE_SPACE_TYPE_LOCAL:
        l.pose.position = {0, kHeadHeight, 0};
        break;
      default:  // STAGE、LOCAL_FLOOR
        break;
    }
    return offset_located(l, sp->offset);
  }

  template<class T>
  XrResult two_call(uint32_t cap, uint32_t *count, T *out, const T *src, uint32_t n) {
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    *count = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n || !out) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < n; i++) out[i] = src[i];
    return XR_SUCCESS;
  }

  XrResult two_call_str(uint32_t cap, uint32_t *count, char *out, const char *src) {
    const uint32_t n = (uint32_t) strlen(src) + 1;
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    *count = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n || !out) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(out, src, n);
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- instance

#if defined(_WIN32)
  // XR_KHR_D3D12_enable 只是列出來，這個 runtime 不接 D3D12（要圖形需求或開場次時回錯誤）。Meta 的 OVRPlugin 在載入時固定用
  // vulkan＋D3D11＋D3D12 三個擴充試建一次 instance，少一個就失敗，而它沒處理這個失敗：函式表留空，之後攔到的 xrPollEvent
  // 呼叫空指標，遊戲開場就當掉（12-16 的 Sword Trip）。SteamVR 三個都有列。
  const char *const kExtensions[] = {"XR_KHR_vulkan_enable", "XR_KHR_D3D11_enable", "XR_KHR_win32_convert_performance_counter_time", "XR_KHR_D3D12_enable"};
  const uint32_t kExtensionVersions[] = {8, XR_KHR_D3D11_enable_SPEC_VERSION, XR_KHR_win32_convert_performance_counter_time_SPEC_VERSION, 9};
#else
  const char *const kExtensions[] = {"XR_KHR_vulkan_enable", "XR_KHR_convert_timespec_time"};
  const uint32_t kExtensionVersions[] = {8, 1};
#endif

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateInstanceExtensionProperties(const char *layer, uint32_t cap, uint32_t *count, XrExtensionProperties *props) {
    if (layer) return XR_ERROR_API_LAYER_NOT_PRESENT;
    const uint32_t n = sizeof(kExtensions) / sizeof(kExtensions[0]);
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    *count = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n || !props) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < n; i++) {
      snprintf(props[i].extensionName, sizeof(props[i].extensionName), "%s", kExtensions[i]);
      props[i].extensionVersion = kExtensionVersions[i];
    }
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateInstance(const XrInstanceCreateInfo *ci, XrInstance *out) {
    if (!ci || !out) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
      bool ok = false;
      for (const char *e : kExtensions) ok = ok || !strcmp(e, ci->enabledExtensionNames[i]);
      if (!ok) {
        logf("xrCreateInstance: extension not present: %s", ci->enabledExtensionNames[i]);
        return XR_ERROR_EXTENSION_NOT_PRESENT;
      }
    }
    if (g_instance) {
      logf("xrCreateInstance: 已有 instance，拒絕第二個");
      return XR_ERROR_LIMIT_REACHED;
    }
    // §VR-IPC：先連 server 的控制 socket（上一個 instance 留下的連線若 server 已經收掉就重連）
    viple_xr::ipc_drop_if_closed();
    if (viple_xr::ipc_connect("xrCreateInstance", true) == viple_xr::IpcResult::Mismatch) {
      logf("xrCreateInstance: IPC version mismatch with the server -> XR_ERROR_RUNTIME_FAILURE");
      viple_xr::log_flush(300);
      return XR_ERROR_RUNTIME_FAILURE;
    }
    auto *inst = new Instance();
    inst->cfg = load_config();
    apply_ipc(inst->cfg);
    g_instance = inst;
    eye_open();
    maybe_start_relay(inst->cfg);
    publish_layer_info(inst->cfg, g_eye);
    *out = (XrInstance) inst;
    logf("xrCreateInstance app='%s' api=%u.%u ext=%u  eye=%ux%u hz=%.1f fov=%.0f ipd=%.1fmm gpu=%u pid=%d params=%s",
      ci->applicationInfo.applicationName, (unsigned) XR_VERSION_MAJOR(ci->applicationInfo.apiVersion), (unsigned) XR_VERSION_MINOR(ci->applicationInfo.apiVersion),
      ci->enabledExtensionCount, inst->cfg.width, inst->cfg.height, inst->cfg.hz, inst->cfg.fov_deg, inst->cfg.ipd_mm, inst->cfg.gpu_index, (int) plat::process_id(),
      inst->cfg.ipc ? "server(ipc)" : "runtime.conf/default");
    // viple-vr 目錄裡的 tracking／stamp／eye_state 是每幀都在寫的共享記憶體檔。目錄不在記憶體檔案系統上時
    // （例如測試時把 XDG_RUNTIME_DIR 指到硬碟），寫這些頁有機會被磁碟回寫擋住，遊戲就跟著停。（檢查在平台層）
    {
      const std::string warn = plat::fs_writeback_warning(plat::runtime_dir());
      if (!warn.empty()) logf("%s", warn.c_str());
    }
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySession(XrSession session);

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroyInstance(XrInstance instance) {
    CHECK_INSTANCE(instance);
    if (inst->session) rt_xrDestroySession((XrSession) inst->session);
    g_instance = nullptr;
    for (Action *a : inst->actions) delete a;
    for (ActionSet *as : inst->sets) delete as;
    delete inst;
    logf("xrDestroyInstance");
    viple_xr::log_flush(300);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetInstanceProperties(XrInstance instance, XrInstanceProperties *p) {
    CHECK_INSTANCE(instance);
    if (!p) return XR_ERROR_VALIDATION_FAILURE;
    p->runtimeVersion = XR_MAKE_VERSION(0, 1, 0);
    snprintf(p->runtimeName, sizeof(p->runtimeName), "VipleStream VR");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrPollEvent(XrInstance instance, XrEventDataBuffer *ev) {
    CHECK_INSTANCE(instance);
    if (!ev) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    if (inst->events.empty()) return XR_EVENT_UNAVAILABLE;
    *ev = inst->events.front();
    inst->events.pop_front();
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrResultToString(XrInstance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE]) {
    const char *s = nullptr;
    switch (value) {
#define CASE(name, val) \
  case name: \
    s = #name; \
    break;
      XR_LIST_ENUM_XrResult(CASE)
#undef CASE
      default:
        break;
    }
    if (s) snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "%s", s);
    else snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "XR_UNKNOWN_%s_%d", value < 0 ? "FAILURE" : "SUCCESS", (int) value);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrStructureTypeToString(XrInstance, XrStructureType value, char buffer[XR_MAX_STRUCTURE_NAME_SIZE]) {
    snprintf(buffer, XR_MAX_STRUCTURE_NAME_SIZE, "XR_UNKNOWN_STRUCTURE_TYPE_%d", (int) value);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetSystem(XrInstance instance, const XrSystemGetInfo *gi, XrSystemId *id) {
    CHECK_INSTANCE(instance);
    if (!gi || !id) return XR_ERROR_VALIDATION_FAILURE;
    if (gi->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    // §VR-IPC：xrCreateInstance 時 server 還沒進場次（遊戲比場次早開）的話這裡再試一次。還沒有 session、視圖尺寸
    // 通常也還沒問，換參數不會讓遊戲看到前後不一致的值。
    // §REVIEW-1215 R032：用 inst->m 保護 cfg／session 的讀寫與是否已套用，避免與 xrCreateSession 並發時重複 apply_ipc／
    // maybe_start_relay（ipc_connect 可能阻塞，放到鎖外面；連上後重新確認沒被別人套用）。
    bool need_connect = false;
    {
      std::lock_guard lk(inst->m);
      need_connect = !inst->cfg.ipc && !inst->session;
    }
    if (need_connect) {
      const viple_xr::IpcResult r = viple_xr::ipc_connect("xrGetSystem");
      if (r == viple_xr::IpcResult::Mismatch) return XR_ERROR_RUNTIME_FAILURE;
      if (r == viple_xr::IpcResult::Connected) {
        std::lock_guard lk(inst->m);
        if (!inst->cfg.ipc && !inst->session) {
          apply_ipc(inst->cfg);
          maybe_start_relay(inst->cfg);
          publish_layer_info(inst->cfg, g_eye);
          logf("xrGetSystem: 改用 server 給的參數 eye=%ux%u hz=%.1f", inst->cfg.width, inst->cfg.height, inst->cfg.hz);
        }
      }
    }
    *id = 1;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetSystemProperties(XrInstance instance, XrSystemId, XrSystemProperties *p) {
    CHECK_INSTANCE(instance);
    if (!p) return XR_ERROR_VALIDATION_FAILURE;
    p->systemId = 1;
    p->vendorId = 0x5650;
#if defined(_WIN32)
    snprintf(p->systemName, sizeof(p->systemName), "VipleStream VR (Windows)");
#else
    snprintf(p->systemName, sizeof(p->systemName), "VipleStream VR (Linux)");
#endif
    p->graphicsProperties.maxSwapchainImageWidth = 8192;
    p->graphicsProperties.maxSwapchainImageHeight = 8192;
    p->graphicsProperties.maxLayerCount = 16;
    p->trackingProperties.orientationTracking = XR_TRUE;
    p->trackingProperties.positionTracking = XR_TRUE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateEnvironmentBlendModes(XrInstance instance, XrSystemId, XrViewConfigurationType, uint32_t cap, uint32_t *count, XrEnvironmentBlendMode *modes) {
    CHECK_INSTANCE(instance);
    const XrEnvironmentBlendMode m = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return two_call(cap, count, modes, &m, 1);
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrStringToPath(XrInstance instance, const char *str, XrPath *path) {
    CHECK_INSTANCE(instance);
    if (!str || !path) return XR_ERROR_VALIDATION_FAILURE;  // §REVIEW-1215 R032：空指標不可直接建 std::string
    std::lock_guard lk(inst->m);
    for (size_t i = 0; i < inst->paths.size(); i++) {
      if (inst->paths[i] == str) {
        *path = i + 1;
        return XR_SUCCESS;
      }
    }
    inst->paths.emplace_back(str);
    *path = inst->paths.size();
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrPathToString(XrInstance instance, XrPath path, uint32_t cap, uint32_t *count, char *buf) {
    CHECK_INSTANCE(instance);
    std::lock_guard lk(inst->m);
    if (path == 0 || path > inst->paths.size()) return XR_ERROR_PATH_INVALID;
    return two_call_str(cap, count, buf, inst->paths[path - 1].c_str());
  }

  // ---------------------------------------------------------------- 視圖設定

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateViewConfigurations(XrInstance instance, XrSystemId, uint32_t cap, uint32_t *count, XrViewConfigurationType *types) {
    CHECK_INSTANCE(instance);
    const XrViewConfigurationType t = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    return two_call(cap, count, types, &t, 1);
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetViewConfigurationProperties(XrInstance instance, XrSystemId, XrViewConfigurationType type, XrViewConfigurationProperties *p) {
    CHECK_INSTANCE(instance);
    if (!p) return XR_ERROR_VALIDATION_FAILURE;
    if (type != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    p->viewConfigurationType = type;
    p->fovMutable = XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId, XrViewConfigurationType type, uint32_t cap, uint32_t *count, XrViewConfigurationView *views) {
    CHECK_INSTANCE(instance);
    if (type != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    if (cap < 2 || !views) return XR_ERROR_SIZE_INSUFFICIENT;
    for (int i = 0; i < 2; i++) {
      views[i].recommendedImageRectWidth = inst->cfg.width;
      views[i].recommendedImageRectHeight = inst->cfg.height;
      views[i].maxImageRectWidth = inst->cfg.width * 2;
      views[i].maxImageRectHeight = inst->cfg.height * 2;
      views[i].recommendedSwapchainSampleCount = 1;
      views[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- Vulkan 綁定（XR_KHR_vulkan_enable）

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetVulkanInstanceExtensionsKHR(XrInstance instance, XrSystemId, uint32_t cap, uint32_t *count, char *buf) {
    CHECK_INSTANCE(instance);
    return two_call_str(cap, count, buf, "VK_KHR_get_physical_device_properties2 VK_KHR_external_memory_capabilities VK_KHR_external_semaphore_capabilities");
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetVulkanDeviceExtensionsKHR(XrInstance instance, XrSystemId, uint32_t cap, uint32_t *count, char *buf) {
    CHECK_INSTANCE(instance);
#if defined(_WIN32)
    // 擷取環以 OPAQUE_WIN32 匯出（viple_xr_capture_link.h）
    return two_call_str(cap, count, buf, "VK_KHR_get_memory_requirements2 VK_KHR_dedicated_allocation VK_KHR_external_memory VK_KHR_external_memory_win32 VK_KHR_external_semaphore VK_KHR_external_semaphore_win32 VK_KHR_timeline_semaphore");
#else
    return two_call_str(cap, count, buf, "VK_KHR_get_memory_requirements2 VK_KHR_dedicated_allocation VK_KHR_external_memory VK_KHR_external_memory_fd VK_KHR_external_semaphore VK_KHR_external_semaphore_fd VK_KHR_timeline_semaphore");
#endif
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetVulkanGraphicsDeviceKHR(XrInstance instance, XrSystemId, VkInstance vk, VkPhysicalDevice *out) {
    CHECK_INSTANCE(instance);
    if (!vk || !out) return XR_ERROR_VALIDATION_FAILURE;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(vk, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(vk, &n, devs.data());
    if (n == 0) return XR_ERROR_RUNTIME_FAILURE;
    const uint32_t idx = inst->cfg.gpu_index < n ? inst->cfg.gpu_index : 0;
    *out = devs[idx];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(devs[idx], &props);
    logf("xrGetVulkanGraphicsDeviceKHR -> [%u/%u] %s", idx, n, props.deviceName);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetVulkanGraphicsRequirementsKHR(XrInstance instance, XrSystemId, XrGraphicsRequirementsVulkanKHR *req) {
    CHECK_INSTANCE(instance);
    if (!req) return XR_ERROR_VALIDATION_FAILURE;
    req->minApiVersionSupported = XR_MAKE_VERSION(1, 1, 0);
    req->maxApiVersionSupported = XR_MAKE_VERSION(1, 4, 1023);
    return XR_SUCCESS;
  }

#if !defined(_WIN32)
  XRAPI_ATTR XrResult XRAPI_CALL rt_xrConvertTimespecTimeToTimeKHR(XrInstance, const timespec *ts, XrTime *t) {
    if (!ts || !t) return XR_ERROR_VALIDATION_FAILURE;  // §REVIEW-1215 R032
    *t = (XrTime) ts->tv_sec * 1000000000ll + ts->tv_nsec;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrConvertTimeToTimespecTimeKHR(XrInstance, XrTime t, timespec *ts) {
    if (!ts) return XR_ERROR_VALIDATION_FAILURE;  // §REVIEW-1215 R032
    ts->tv_sec = (time_t) (t / 1000000000ll);
    ts->tv_nsec = (long) (t % 1000000000ll);
    return XR_SUCCESS;
  }
#else
  // ---------------------------------------------------------------- Windows：時間換算（XR_KHR_win32_convert_performance_counter_time）
  // XrTime 就是 QueryPerformanceCounter 換成的 ns（plat::mono_ns），兩邊只差單位

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrConvertWin32PerformanceCounterToTimeKHR(XrInstance instance, const LARGE_INTEGER *pc, XrTime *t) {
    CHECK_INSTANCE(instance);
    if (!pc || !t) return XR_ERROR_VALIDATION_FAILURE;
    if (pc->QuadPart <= 0) return XR_ERROR_TIME_INVALID;
    *t = (XrTime) plat::qpc_to_ns((int64_t) pc->QuadPart);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrConvertTimeToWin32PerformanceCounterKHR(XrInstance instance, XrTime t, LARGE_INTEGER *pc) {
    CHECK_INSTANCE(instance);
    if (!pc) return XR_ERROR_VALIDATION_FAILURE;
    if (t <= 0) return XR_ERROR_TIME_INVALID;
    pc->QuadPart = (LONGLONG) plat::ns_to_qpc((int64_t) t);
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- Windows：D3D11 綁定（XR_KHR_D3D11_enable，只接 DXVK）

  template<class Fn>
  Fn proc_cast(FARPROC p) {
    return reinterpret_cast<Fn>(reinterpret_cast<void *>(p));
  }

  // 遊戲（OpenComposite）用這個 LUID 挑 adapter 建 D3D11 裝置。列 adapter 用行程裡已經載入的 dxgi.dll（遊戲旁邊的 DXVK；
  // 還沒載入就照 DLL 搜尋順序載入，遊戲資料夾優先），這樣挑到的一定是 DXVK 列得出來的那張（DXVK_FILTER_DEVICE_NAME 等選卡
  // 設定也跟著生效）。gpu_index（runtime.conf）是硬體 adapter 的順序，超出範圍用第一張。
  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetD3D11GraphicsRequirementsKHR(XrInstance instance, XrSystemId, XrGraphicsRequirementsD3D11KHR *req) {
    CHECK_INSTANCE(instance);
    if (!req) return XR_ERROR_VALIDATION_FAILURE;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
    using CreateFactoryFn = HRESULT(WINAPI *)(REFIID, void **);
    const auto create = dxgi ? proc_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    if (!create) {
      logf("xrGetD3D11GraphicsRequirementsKHR: 載入不了 dxgi.dll／CreateDXGIFactory1（error %lu）", (unsigned long) GetLastError());
      return XR_ERROR_RUNTIME_FAILURE;
    }
    IDXGIFactory1 *fac = nullptr;
    HRESULT hr = create(__uuidof(IDXGIFactory1), (void **) &fac);
    if (FAILED(hr) || !fac) {
      logf("xrGetD3D11GraphicsRequirementsKHR: CreateDXGIFactory1 hr=0x%08lx", (unsigned long) hr);
      return XR_ERROR_RUNTIME_FAILURE;
    }
    IDXGIVkInteropFactory *ifac = nullptr;
    const bool dxvk = SUCCEEDED(fac->QueryInterface(__uuidof(IDXGIVkInteropFactory), (void **) &ifac)) && ifac;
    if (ifac) ifac->Release();
    std::vector<DXGI_ADAPTER_DESC1> hw;
    IDXGIAdapter1 *ad = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; i++) {
      DXGI_ADAPTER_DESC1 d {};
      if (SUCCEEDED(ad->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) hw.push_back(d);
      ad->Release();
    }
    fac->Release();
    if (hw.empty()) {
      logf("xrGetD3D11GraphicsRequirementsKHR: 沒有硬體 adapter");
      return XR_ERROR_SYSTEM_INVALID;
    }
    const uint32_t idx = inst->cfg.gpu_index < hw.size() ? inst->cfg.gpu_index : 0;
    req->adapterLuid = hw[idx].AdapterLuid;
    req->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    logf("xrGetD3D11GraphicsRequirementsKHR -> [%u/%u] '%s' LUID=%08lx:%08lx minFeatureLevel=11_0 dxgi=%s", idx, (unsigned) hw.size(),
      plat::narrow(hw[idx].Description).c_str(), (unsigned long) hw[idx].AdapterLuid.HighPart, (unsigned long) hw[idx].AdapterLuid.LowPart,
      dxvk ? "DXVK" : "not DXVK");
    if (!dxvk) logf("WARNING: 這個行程的 dxgi.dll 不是 DXVK；D3D11 裝置若也不是 DXVK，xrCreateSession 會拒絕（XR_ERROR_GRAPHICS_DEVICE_INVALID）");
    return XR_SUCCESS;
  }

  // 見 kExtensions：擴充有列、實際不支援。第三個參數是 XrGraphicsRequirementsD3D12KHR *，不碰它，也就不必引入 d3d12.h
  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetD3D12GraphicsRequirementsKHR(XrInstance instance, XrSystemId, void *) {
    CHECK_INSTANCE(instance);
    logf("xrGetD3D12GraphicsRequirementsKHR: 這個 runtime 不支援 D3D12 的場次 -> XR_ERROR_SYSTEM_INVALID");
    return XR_ERROR_SYSTEM_INVALID;
  }

  // DXGI 格式 → 建貼圖用的格式與擷取用的 Vulkan 格式。有 sRGB／線性兩種 view 的格式建成 TYPELESS（Windows 上 runtime 的
  // 慣例，hello_xr 等程式建 RTV／SRV 時都會指定格式；OpenComposite 只用 CopySubresourceRegion），擷取的平面層才能用 UNORM view 取樣。
  struct DxgiFormatInfo {
    int64_t dxgi;
    DXGI_FORMAT create;
    DXGI_FORMAT create_sampled_depth;  // 深度格式又要取樣時改建這個（TYPELESS）
    VkFormat vk;
    bool depth;
  };

  const DxgiFormatInfo kDxgiFormats[] = {
    {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_UNKNOWN, VK_FORMAT_R8G8B8A8_SRGB, false},
    {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_UNKNOWN, VK_FORMAT_B8G8R8A8_SRGB, false},
    {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_UNKNOWN, VK_FORMAT_R8G8B8A8_UNORM, false},
    {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_UNKNOWN, VK_FORMAT_B8G8R8A8_UNORM, false},
    {DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_UNKNOWN, VK_FORMAT_B8G8R8A8_SRGB, false},
    {DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_UNKNOWN, VK_FORMAT_B8G8R8A8_UNORM, false},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_UNKNOWN, VK_FORMAT_R16G16B16A16_SFLOAT, false},
    {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_UNKNOWN, VK_FORMAT_A2B10G10R10_UNORM_PACK32, false},
    {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_TYPELESS, VK_FORMAT_D32_SFLOAT, true},
    {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24G8_TYPELESS, VK_FORMAT_D24_UNORM_S8_UINT, true},
    {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_TYPELESS, VK_FORMAT_D16_UNORM, true},
  };

  const DxgiFormatInfo *dxgi_format(int64_t f) {
    for (const DxgiFormatInfo &d : kDxgiFormats) {
      if (d.dxgi == f) return &d;
    }
    return nullptr;
  }
#endif

  // ---------------------------------------------------------------- session

#define CHECK_SESSION(h) \
  Session *s = (Session *) (h); \
  if (!s || !g_instance || g_instance->session != s) return XR_ERROR_HANDLE_INVALID; \
  Instance *inst = s->inst; \
  (void) inst

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateSession(XrInstance instance, const XrSessionCreateInfo *ci, XrSession *out) {
    CHECK_INSTANCE(instance);
    if (!ci || !out) return XR_ERROR_VALIDATION_FAILURE;
    if (eye_claim_deferred()) publish_layer_info(((Instance *) instance)->cfg, g_eye);  // §EYE-STATE-OWNER
    const XrGraphicsBindingVulkanKHR *gb = nullptr;
#if defined(_WIN32)
    const XrGraphicsBindingD3D11KHR *gd = nullptr;
#endif
    for (auto *n = (const XrBaseInStructure *) ci->next; n; n = n->next) {
      if (n->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) gb = (const XrGraphicsBindingVulkanKHR *) n;
#if defined(_WIN32)
      else if (n->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) gd = (const XrGraphicsBindingD3D11KHR *) n;
#endif
    }
#if defined(_WIN32)
    // 只有真的要開場次的遊戲才做；暫時建 instance 查資料的程式不動
    static std::once_flag timing_once;
    std::call_once(timing_once, [] { logf("[VIPLE-XR-TIMER] process timer resolution: %s", plat::set_vr_process_timing()); });
    // §NVAPI-PIN：見 pin_module_when_loaded()。讀取中可能還沒開始呼叫 NVAPI，所以找 5 分鐘
    static std::once_flag nvapi_once;
    std::call_once(nvapi_once, [] {
      std::thread([] {
        if (plat::pin_module_when_loaded(L"nvwgf2umx.dll", 300000)) logf("[VIPLE-XR-NVAPI] nvwgf2umx.dll is loaded on demand by NVAPI; keeping it loaded");
      }).detach();
    });
    if (gb && gd) {
      logf("xrCreateSession: 同時帶了 Vulkan 與 D3D11 graphics binding");
      return XR_ERROR_VALIDATION_FAILURE;
    }
    // D3D11：只接 DXVK。從裝置拿 DXVK 的 interop（原生 D3D11 沒有這個介面），再拿它底下的 Vulkan 物件
    IDXGIVkInteropDevice *iop = nullptr;
    VkInstance d3d_vk_instance = VK_NULL_HANDLE;
    VkPhysicalDevice d3d_phys = VK_NULL_HANDLE;
    VkDevice d3d_vk_dev = VK_NULL_HANDLE;
    VkQueue d3d_queue = VK_NULL_HANDLE;
    uint32_t d3d_qfi = 0;
    if (gd) {
      if (!gd->device) {
        logf("xrCreateSession: XrGraphicsBindingD3D11KHR.device 是 NULL");
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
      }
      const HRESULT hr = gd->device->QueryInterface(__uuidof(IDXGIVkInteropDevice), (void **) &iop);
      if (FAILED(hr) || !iop) {
        logf("xrCreateSession: D3D11 裝置不是 DXVK（QueryInterface IDXGIVkInteropDevice hr=0x%08lx）。這個 runtime 的 D3D11 只能接在 DXVK 上"
             "（遊戲資料夾要放 DXVK 的 d3d11.dll／dxgi.dll）-> XR_ERROR_GRAPHICS_DEVICE_INVALID", (unsigned long) hr);
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
      }
      iop->GetVulkanHandles(&d3d_vk_instance, &d3d_phys, &d3d_vk_dev);
      iop->GetSubmissionQueue(&d3d_queue, &d3d_qfi);
      if (!d3d_vk_instance || !d3d_phys || !d3d_vk_dev || !d3d_queue) {
        logf("xrCreateSession: DXVK interop 沒有給出完整的 Vulkan 物件（instance=%p phys=%p dev=%p queue=%p）", (void *) d3d_vk_instance, (void *) d3d_phys,
          (void *) d3d_vk_dev, (void *) d3d_queue);
        iop->Release();
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
      }
    }
    if (!gb && !gd) {
      logf("xrCreateSession: 沒有 Vulkan 或 D3D11 graphics binding");
      return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }
#else
    if (!gb) {
      logf("xrCreateSession: 沒有 Vulkan graphics binding");
      return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }
#endif
    std::lock_guard lk(inst->m);
    if (inst->session) {
#if defined(_WIN32)
      if (iop) iop->Release();
#endif
      return XR_ERROR_LIMIT_REACHED;
    }
    auto *s = new Session();
    s->inst = inst;
#if defined(_WIN32)
    if (gd) {
      s->d3d11 = true;
      s->d3d_dev = gd->device;
      s->d3d_dev->AddRef();
      s->d3d_iop = iop;
      s->vk_instance = d3d_vk_instance;
      s->phys = d3d_phys;
      s->dev = d3d_vk_dev;
      s->queue_family = d3d_qfi;
      s->queue = d3d_queue;
      viple_xr::QueueLock ql;
      ql.lock = d3d_queue_lock;
      ql.unlock = d3d_queue_unlock;
      ql.ctx = iop;
      s->capture.set_queue_lock(ql);
    } else
#endif
    {
      s->vk_instance = gb->instance;
      s->phys = gb->physicalDevice;
      s->dev = gb->device;
      s->queue_family = gb->queueFamilyIndex;
      vkGetDeviceQueue(s->dev, gb->queueFamilyIndex, gb->queueIndex, &s->queue);
    }
    s->start_ns = mono_ns();
    inst->session = s;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(s->phys, &props);
    logf("xrCreateSession gpu='%s' qfi=%u", props.deviceName, s->queue_family);
#if defined(_WIN32)
    if (s->d3d11) {
      // 對一下 D3D11 裝置的 adapter 與 DXVK 底下的 Vulkan 裝置（LUID 應該相同）
      VkPhysicalDeviceIDProperties idp {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &idp;
      vkGetPhysicalDeviceProperties2(s->phys, &p2);
      LUID vk_luid {};
      memcpy(&vk_luid, idp.deviceLUID, sizeof(vk_luid));
      LUID d3d_luid {};
      IDXGIDevice *dd = nullptr;
      if (SUCCEEDED(s->d3d_dev->QueryInterface(__uuidof(IDXGIDevice), (void **) &dd)) && dd) {
        IDXGIAdapter *a = nullptr;
        DXGI_ADAPTER_DESC ad {};
        if (SUCCEEDED(dd->GetAdapter(&a)) && a && SUCCEEDED(a->GetDesc(&ad))) d3d_luid = ad.AdapterLuid;
        if (a) a->Release();
        dd->Release();
      }
      const bool same = idp.deviceLUIDValid && vk_luid.LowPart == d3d_luid.LowPart && vk_luid.HighPart == d3d_luid.HighPart;
      logf("xrCreateSession binding=D3D11(DXVK) featureLevel=0x%x adapterLUID=%08lx:%08lx vkLUID=%08lx:%08lx%s", (unsigned) s->d3d_dev->GetFeatureLevel(),
        (unsigned long) d3d_luid.HighPart, (unsigned long) d3d_luid.LowPart, (unsigned long) vk_luid.HighPart, (unsigned long) vk_luid.LowPart,
        same ? "" : " (LUID 不同：DXVK 的 Vulkan 裝置跟 D3D11 的 adapter 對不上)");
    }
#endif
    if (inst->cfg.ipc) {
      // §VR-IPC：server 要一卡一眼時，layer 真的在這個行程、而且沒有回報「不分眼」才交給它擷取；否則自己擷取並排
      // layer 自己的狀態（新版 layer 匯出查詢函式）優先；舊版只能看有沒有載入、或它主動回報的
      uint32_t queried = (uint32_t) viple_vr_ipc::LayerState::Unknown;
      const bool loaded = viple_vr_ipc::query_dual_layer(&queried);
      const uint32_t ls = queried != (uint32_t) viple_vr_ipc::LayerState::Unknown ? queried : g_layer_state.load(std::memory_order_acquire);
      inst->cfg.layer_capture = inst->cfg.layer_capture_wanted && ls != (uint32_t) viple_vr_ipc::LayerState::DualDeclined &&
                                (loaded || ls == (uint32_t) viple_vr_ipc::LayerState::DualReady);
      logf("layer_capture=%d (server layer_mode=%u wanted=%d, dual layer loaded=%d, layer state=%u)", inst->cfg.layer_capture ? 1 : 0, inst->cfg.layer_mode,
        inst->cfg.layer_capture_wanted ? 1 : 0, loaded ? 1 : 0, ls);
      s->capture.set_abstract_name(inst->cfg.capture_name);
      maybe_start_relay(inst->cfg);
      publish_layer_info(inst->cfg, g_eye);
    }
    {
      // §DUAL-SWAP-EYES：強卡畫慣用眼的對調只在這裡決定一次（../common/viple_swap_eyes.h）。
      // 設定只有 layer 那邊有（正式場次 server 下發的 profile、開發場次環境變數，都走 layer 的 vcfg），
      // runtime 沒有自己的來源——所以用 layer 匯出的 viple_dualgpu_swap_eyes() 問它（同一個行程）。
      // layer 沒載入、舊版 layer 沒有這個匯出、或這一場不是 layer 擷取（單卡／runtime 自己擷取並排）都回不了 on，
      // 只有 layer 還在擷取時對調才成立；任一邊不確定就不對調（decide 的規則），不然只有一半對調會左右相反。
      uint32_t layer_dec = (uint32_t) vswap::decision_e::unknown;
      using SwapEyesFn = uint32_t (*)();
      if (auto fn = (SwapEyesFn) viple_vr_ipc::find_dual_layer_export("viple_dualgpu_swap_eyes")) layer_dec = fn();
      const vswap::decision_e eff =
        vswap::decide((vswap::decision_e) layer_dec, inst->cfg.layer_capture ? vswap::decision_e::on : vswap::decision_e::off);
      s->swap_eyes = vswap::enabled(eff);
      g_swap_eyes_state.store((uint32_t) eff, std::memory_order_release);
      if (s->swap_eyes) {
        logf("[VIPLE-VR-DUAL] swap-eyes: on (layer decision=%u, layer_capture=%d) view 0 gets the right-eye pose/fov; the layer labels eye 0's ring as the right eye",
          layer_dec, inst->cfg.layer_capture ? 1 : 0);
      }
    }
    s->capture.init(s->vk_instance, s->phys, s->dev, s->queue_family, s->queue);
    s->capture.set_swap_eyes(s->swap_eyes);
    if (inst->cfg.wait_capture_fence && inst->cfg.layer_capture) {
      // §VR-CAP-WAIT：一卡一眼時 runtime 沒有 layer 的擷取 fence，向同一個行程裡的 layer 拿共用狀態（有版本／大小檢查）。
      // 舊 layer 沒有這個匯出＝查不到就不等；關閉時完全不找、不讀寫共享狀態。
      s->layer_status_fn = (viple_vr_capture::StatusFn) viple_vr_ipc::find_dual_layer_export(viple_vr_capture::kExportName);
      if (s->layer_status_fn) {
        s->layer_status = s->layer_status_fn(sizeof(viple_vr_capture::Status), viple_vr_capture::kVersion, 1);
        if (s->layer_status && !viple_vr_capture::status_header_ok(s->layer_status)) {
          s->layer_status = nullptr;
        }
      }
    }
    const bool layer_wait_ready = inst->cfg.layer_capture && s->layer_status != nullptr;
    s->capture.set_wait_lookback(inst->cfg.wait_capture_strict && !inst->cfg.layer_capture ? 1 : viple_xr::kCaptureWaitLookback);
    s->capture.set_wait_enabled(inst->cfg.wait_capture_fence && (!inst->cfg.layer_capture || layer_wait_ready));
    if (inst->cfg.wait_capture_fence) {
      if (!inst->cfg.layer_capture) {
        logf("wait_capture_fence=%d (xrWaitFrame waits for capture fence of frame k-%d)", inst->cfg.wait_capture_strict ? 2 : 1, inst->cfg.wait_capture_strict ? 1 : 2);
      } else if (layer_wait_ready) {
        logf("wait_capture_fence=1 (xrWaitFrame waits for both eyes' capture fences of frame k-2 through the dual-GPU layer status)");
      } else {
        logf("wait_capture_fence=1 (dual layer has no compatible capture status export; wait inactive this session)");
      }
    }
    push_state(inst, s, XR_SESSION_STATE_IDLE);
    push_state(inst, s, XR_SESSION_STATE_READY);
    *out = (XrSession) s;
    return XR_SUCCESS;
  }

  void destroy_swapchain_locked(Swapchain *sc) {
    Session *s = sc->session;
    s->capture.cancel_wait();  // §VR-CAP-WAIT：swapchain 重建時不等舊的擷取 fence
    session_wait_idle(s);
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
      if (sc->images[i]) s->capture.forget_image(sc->images[i]);
    }
    if (sc->eye_role >= 0) eye_remove_images(sc->images, kSwapchainImages);
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
#if defined(_WIN32)
      // D3D11：VkImage 屬於 DXVK，放掉貼圖的參照就好（DXVK 自己延後回收）
      if (sc->d3d_surf[i]) sc->d3d_surf[i]->Release();
      if (sc->d3d_tex[i]) sc->d3d_tex[i]->Release();
      if (s->d3d11) continue;
#endif
      if (sc->images[i]) vkDestroyImage(s->dev, sc->images[i], nullptr);
      if (sc->mems[i]) vkFreeMemory(s->dev, sc->mems[i], nullptr);
    }
    for (auto it = s->swapchains.begin(); it != s->swapchains.end(); ++it) {
      if (*it == sc) {
        s->swapchains.erase(it);
        break;
      }
    }
    delete sc;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySession(XrSession session) {
    CHECK_SESSION(session);
    std::lock_guard lk(inst->m);
    if (inst->cfg.wait_capture_fence) {
      s->capture.set_wait_enabled(false);  // §VR-CAP-WAIT：先叫醒還在等的 xrWaitFrame
      if (s->layer_status_fn) {
        s->layer_status_fn(sizeof(viple_vr_capture::Status), viple_vr_capture::kVersion, 0);  // 關閉 layer 的追蹤（舊 layer 沒找到就不會有 fn）
        s->layer_status_fn = nullptr;
        s->layer_status = nullptr;
      }
    }
    s->capture.shutdown();
    while (!s->swapchains.empty()) destroy_swapchain_locked(s->swapchains.back());
    for (Space *sp : s->spaces) delete sp;  // §REVIEW-1215 R032：session 結束時清掉還留著的 Space，避免 handle 指向已釋放的 session
    s->spaces.clear();
#if defined(_WIN32)
    if (s->d3d_iop) s->d3d_iop->Release();
    if (s->d3d_dev) s->d3d_dev->Release();
#endif
    if (const std::string line = s->quad_log.finish(); !line.empty()) viple_xr::log_line(line.c_str());
    g_swap_eyes_state.store((uint32_t) vswap::decision_e::unknown, std::memory_order_release);  // §DUAL-SWAP-EYES：下一場在 xrCreateSession 重新決定
    inst->session = nullptr;
    delete s;
    logf("xrDestroySession");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrBeginSession(XrSession session, const XrSessionBeginInfo *bi) {
    CHECK_SESSION(session);
    if (!bi) return XR_ERROR_VALIDATION_FAILURE;
    if (bi->primaryViewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    std::lock_guard lk(inst->m);
    if (s->running) return XR_ERROR_SESSION_RUNNING;
    s->running = true;
    push_state(inst, s, XR_SESSION_STATE_SYNCHRONIZED);
    push_state(inst, s, XR_SESSION_STATE_VISIBLE);
    push_state(inst, s, XR_SESSION_STATE_FOCUSED);
    logf("xrBeginSession");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEndSession(XrSession session) {
    CHECK_SESSION(session);
    std::lock_guard lk(inst->m);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    s->running = false;
    g_wd_active.store(false, std::memory_order_relaxed);
    s->capture.cancel_wait();  // §VR-CAP-WAIT：場次結束，正在等 fence 的 xrWaitFrame 立刻放行
    push_state(inst, s, XR_SESSION_STATE_IDLE);
    push_state(inst, s, XR_SESSION_STATE_EXITING);
    logf("xrEndSession");
    viple_xr::log_flush(300);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrRequestExitSession(XrSession session) {
    CHECK_SESSION(session);
    std::lock_guard lk(inst->m);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    s->capture.cancel_wait();  // §VR-CAP-WAIT：遊戲要離開，不等了
    push_state(inst, s, XR_SESSION_STATE_VISIBLE);
    push_state(inst, s, XR_SESSION_STATE_SYNCHRONIZED);
    push_state(inst, s, XR_SESSION_STATE_STOPPING);
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- space

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateReferenceSpaces(XrSession session, uint32_t cap, uint32_t *count, XrReferenceSpaceType *types) {
    CHECK_SESSION(session);
    const XrReferenceSpaceType t[] = {XR_REFERENCE_SPACE_TYPE_VIEW, XR_REFERENCE_SPACE_TYPE_LOCAL, XR_REFERENCE_SPACE_TYPE_STAGE};
    return two_call(cap, count, types, t, 3);
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo *ci, XrSpace *out) {
    CHECK_SESSION(session);
    if (!ci || !out) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    auto *sp = new Space();
    sp->session = s;
    sp->type = ci->referenceSpaceType;
    sp->offset = ci->poseInReferenceSpace;
    s->spaces.push_back(sp);
    *out = (XrSpace) sp;
    logf("xrCreateReferenceSpace type=%d", (int) ci->referenceSpaceType);
    return XR_SUCCESS;
  }

  // §VR-PLAYAREA-LINUX（2026-12-08）：頭盔的活動範圍。以前一律回「沒有範圍」，照活動範圍擺場地的遊戲（12-08 配戴：
  // The Thrill of the Fight 開賽後腳下沒有場地）拿到 0×0。client 在 /launch 帶的 vrPlayArea（頭盔 STAGE 的矩形，
  // 以 STAGE 原點為中心）由 server 寫進追蹤共享記憶體的協商結果；這裡的 STAGE 就是頭盔的 STAGE，直接回報。
  // 場次還沒有協商結果、或 client 沒給時維持回「沒有範圍」。
  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetReferenceSpaceBoundsRect(XrSession session, XrReferenceSpaceType type, XrExtent2Df *bounds) {
    CHECK_SESSION(session);
    if (!bounds) return XR_ERROR_VALIDATION_FAILURE;
    *bounds = {0, 0};
    if (type != XR_REFERENCE_SPACE_TYPE_STAGE) {
      return XR_SPACE_BOUNDS_UNAVAILABLE;
    }
    std::lock_guard lk(inst->m);
    const Track trk = read_track();
    const uint32_t packed = trk.cfg ? trk.s.play_area_cm : 0;
    const float w = (float) (packed >> 16) / 100.0f;
    const float d = (float) (packed & 0xffffu) / 100.0f;
    if (packed != s->play_area_logged) {
      s->play_area_logged = packed;
      logf("xrGetReferenceSpaceBoundsRect STAGE: %.2f x %.2f m%s", w, d, packed ? "" : "（client 沒給，回報沒有範圍）");
    }
    if (w <= 0.0f || d <= 0.0f) {
      return XR_SPACE_BOUNDS_UNAVAILABLE;
    }
    *bounds = {w, d};
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo *ci, XrSpace *out) {
    CHECK_SESSION(session);
    if (!ci || !out || !ci->action) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    auto *action = (Action *) ci->action;
    if (!action_registered_locked(inst, action)) return XR_ERROR_HANDLE_INVALID;
    auto *sp = new Space();
    sp->session = s;
    sp->is_action = true;
    sp->offset = ci->poseInActionSpace;
    sp->offset.orientation = qnorm(sp->offset.orientation);
    sp->action = action;
    sp->slot = 2;
    if (ci->subactionPath != XR_NULL_PATH) {
      const std::string p = ci->subactionPath <= inst->paths.size() ? inst->paths[ci->subactionPath - 1] : std::string();
      sp->slot = p == "/user/hand/left" ? 0 : p == "/user/hand/right" ? 1 : 2;
    }
    s->spaces.push_back(sp);
    *out = (XrSpace) sp;
    logf("xrCreateActionSpace action='%s' slot=%d offset=%.3f,%.3f,%.3f", sp->action ? sp->action->name.c_str() : "?", sp->slot, sp->offset.position.x, sp->offset.position.y,
      sp->offset.position.z);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySpace(XrSpace space) {
    auto *sp = (Space *) space;
    if (!sp) return XR_ERROR_HANDLE_INVALID;
    if (!g_instance) return XR_ERROR_HANDLE_INVALID;
    // §REVIEW-1215 R032：確認 handle 屬於目前 session 且仍在清單中才 delete（重複 destroy 回 HANDLE_INVALID）
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    Session *s = inst->session;
    if (!space_registered_locked(s, sp)) return XR_ERROR_HANDLE_INVALID;
    std::erase(s->spaces, sp);
    delete sp;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation *loc) {
    auto *sp = (Space *) space;
    auto *bs = (Space *) base;
    if (!sp || !bs) return XR_ERROR_HANDLE_INVALID;
    if (!loc) return XR_ERROR_VALIDATION_FAILURE;
    if (!g_instance || !g_instance->session) return XR_ERROR_HANDLE_INVALID;
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    Session *s = inst->session;
    if (!space_registered_locked(s, sp) || !space_registered_locked(s, bs)) return XR_ERROR_HANDLE_INVALID;
    XrSpaceVelocity *vel = nullptr;
    for (auto *n = (XrBaseOutStructure *) loc->next; n; n = n->next) {
      if (n->type == XR_TYPE_SPACE_VELOCITY) {
        vel = (XrSpaceVelocity *) n;
        vel->velocityFlags = 0;
        vel->linearVelocity = {0, 0, 0};
        vel->angularVelocity = {0, 0, 0};
      }
    }
    const Track trk = read_track();
    const Located S = space_located(sp, time, trk);
    const Located B = space_located(bs, time, trk);
    if (!S.valid || !B.valid) {
      // 手把沒在追蹤：程式會當作手把不存在
      loc->locationFlags = 0;
      loc->pose = kIdentity;
      return XR_SUCCESS;
    }
    loc->pose = pmul(pinv(B.pose), S.pose);
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                         XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    if (vel) {
      // 相對 base 的速度，表示在 base 的座標軸上：v = R_B⁻¹ (v_S − v_B − ω_B × (p_S − p_B))，ω = R_B⁻¹ (ω_S − ω_B)
      const XrQuaternionf bi = qconj(B.pose.orientation);
      const XrVector3f rel = vsub(S.pose.position, B.pose.position);
      vel->linearVelocity = qrot(bi, vsub(vsub(S.lin, B.lin), vcross(B.ang, rel)));
      vel->angularVelocity = qrot(bi, vsub(S.ang, B.ang));
      vel->velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
    }
    return XR_SUCCESS;
  }

  // §VR-STAMP-FRAME：記下／查出某個顯示時間給過遊戲的頭部姿態。同一個時間再問一次就更新同一格。呼叫端持有 inst->m
  void note_located_locked(Session *s, XrTime t, const XrPosef &head, uint32_t sample) {
    if (t == 0) return;
    Session::LocatedHead *slot = nullptr;
    for (auto &e : s->located_ring) {
      if (e.time == t) slot = &e;
    }
    if (!slot) {
      slot = &s->located_ring[s->located_next];
      s->located_next = (s->located_next + 1) % (uint32_t) std::size(s->located_ring);
    }
    *slot = {t, head, sample};
  }
  const Session::LocatedHead *find_located_locked(const Session *s, XrTime t) {
    if (t == 0) return nullptr;
    for (const auto &e : s->located_ring) {
      if (e.time == t) return &e;
    }
    return nullptr;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrLocateViews(XrSession session, const XrViewLocateInfo *li, XrViewState *vs, uint32_t cap, uint32_t *count, XrView *views) {
    CHECK_SESSION(session);
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    *count = 2;
    if (!li || !vs) return XR_ERROR_VALIDATION_FAILURE;
    auto *bs = (Space *) li->space;
    if (!bs) return XR_ERROR_HANDLE_INVALID;
    // §REVIEW-1215 R032：located_* 會由 xrReleaseSwapchainImage／xrEndFrame（持有 inst->m）讀取，寫入端也必須拿同一把鎖；
    // 同時 g_head_sample 已改成由 head_located 透過參數回傳，不再有跨執行緒共用全域變數。
    std::lock_guard lk(inst->m);
    if (!space_registered_locked(s, bs)) return XR_ERROR_HANDLE_INVALID;
    if (cap == 0) return XR_SUCCESS;
    if (cap < 2 || !views) return XR_ERROR_SIZE_INSUFFICIENT;
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                         XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    const Track trk = read_track();
    XrPosef head = kIdentity;
    {
      uint32_t sample_id = 0;
      const XrPosef hw = head_located(s, li->displayTime, trk, &sample_id).pose;
      note_located_locked(s, li->displayTime, hw, sample_id);
      const Located B = space_located(bs, li->displayTime, trk);
      if (B.valid) head = pmul(pinv(B.pose), hw);
    }
    // 視角與眼距：有場次就用協商到的（每眼四個 tan，可以不對稱），沒有才用 runtime.conf 的對稱值
    float half_ipd = (float) (inst->cfg.ipd_mm * 0.0005);
    const float half_fov = (float) (inst->cfg.fov_deg * M_PI / 360.0);
    XrFovf fov[2] {{-half_fov, half_fov, half_fov, -half_fov}, {-half_fov, half_fov, half_fov, -half_fov}};
    if (trk.cfg) {
      bool sane = trk.s.ipd_m >= 0.04f && trk.s.ipd_m <= 0.09f;
      for (int e = 0; e < 2; e++) {
        for (int i = 0; i < 4; i++) sane = sane && trk.s.fov_tan[e][i] >= 0.01f && trk.s.fov_tan[e][i] <= 10.0f;
      }
      if (sane) {
        half_ipd = trk.s.ipd_m * 0.5f;
        for (int e = 0; e < 2; e++) {
          fov[e] = {-std::atan(trk.s.fov_tan[e][0]), std::atan(trk.s.fov_tan[e][1]), std::atan(trk.s.fov_tan[e][2]), -std::atan(trk.s.fov_tan[e][3])};
        }
      }
      if (s->cfg_gen_seen != trk.s.cfg_gen) {
        s->cfg_gen_seen = trk.s.cfg_gen;
        logf("協商的視角 gen=%u sane=%d tanL=[%.4f %.4f %.4f %.4f] tanR=[%.4f %.4f %.4f %.4f] ipd=%.1fmm（client 每眼 %ux%u、%u Hz）", trk.s.cfg_gen, (int) sane,
          trk.s.fov_tan[0][0], trk.s.fov_tan[0][1], trk.s.fov_tan[0][2], trk.s.fov_tan[0][3], trk.s.fov_tan[1][0], trk.s.fov_tan[1][1], trk.s.fov_tan[1][2], trk.s.fov_tan[1][3],
          trk.s.ipd_m * 1000.0f, trk.s.eye_width, trk.s.eye_height, trk.s.hz);
      }
    }
    for (int e = 0; e < 2; e++) {
      // §DUAL-SWAP-EYES：對調時第 0 眼拿右眼的偏移與 fov（第 1 眼拿左眼的），pose 與 fov 一起換。
      // 遊戲看到的還是第 0／1 眼（它不知道），只是內容對調；layer 的路由照第幾眼走、標籤在送出時對調。
      const int src = s->swap_eyes ? 1 - e : e;
      XrPosef eye = kIdentity;
      eye.position.x = src == 0 ? -half_ipd : half_ipd;
      views[e].pose = pmul(head, eye);
      views[e].fov = fov[src];
    }
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- swapchain

  const int64_t kFormats[] = {
    VK_FORMAT_R8G8B8A8_SRGB,
    VK_FORMAT_B8G8R8A8_SRGB,
    VK_FORMAT_R8G8B8A8_UNORM,
    VK_FORMAT_B8G8R8A8_UNORM,
    VK_FORMAT_R16G16B16A16_SFLOAT,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32,
    VK_FORMAT_D32_SFLOAT,
    VK_FORMAT_D24_UNORM_S8_UINT,
    VK_FORMAT_D16_UNORM,
  };

  bool is_depth(int64_t f) {
    return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateSwapchainFormats(XrSession session, uint32_t cap, uint32_t *count, int64_t *formats) {
    CHECK_SESSION(session);
#if defined(_WIN32)
    if (s->d3d11) {
      int64_t f[sizeof(kDxgiFormats) / sizeof(kDxgiFormats[0])];
      for (size_t i = 0; i < sizeof(kDxgiFormats) / sizeof(kDxgiFormats[0]); i++) f[i] = kDxgiFormats[i].dxgi;
      return two_call(cap, count, formats, f, (uint32_t) (sizeof(f) / sizeof(f[0])));
    }
#endif
    return two_call(cap, count, formats, kFormats, (uint32_t) (sizeof(kFormats) / sizeof(kFormats[0])));
  }

#if defined(_WIN32)
  // D3D11 binding 的 swapchain：在遊戲的裝置上建 ID3D11Texture2D（OpenComposite 要的是每眼一個、arraySize 1、
  // TRANSFER_DST|SAMPLED|COLOR_ATTACHMENT；mip 可以大於 1），再從 DXVK 拿底下的 VkImage 給擷取與 eye_state
  XrResult create_swapchain_d3d11(Session *s, const XrSwapchainCreateInfo *ci, Swapchain *sc) {
    const DxgiFormatInfo *fi = dxgi_format(ci->format);
    if (!fi) return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    D3D11_TEXTURE2D_DESC td {};
    td.Width = ci->width;
    td.Height = ci->height;
    td.MipLevels = ci->mipCount ? ci->mipCount : 1;
    td.ArraySize = ci->arraySize ? ci->arraySize : 1;
    td.SampleDesc.Count = ci->sampleCount ? ci->sampleCount : 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    const bool sampled = (ci->usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) != 0;
    if (fi->depth) {
      td.BindFlags = D3D11_BIND_DEPTH_STENCIL | (sampled ? D3D11_BIND_SHADER_RESOURCE : 0);
      td.Format = sampled ? fi->create_sampled_depth : fi->create;
    } else {
      // 顏色一律可當 render target 與 shader resource（同 Vulkan binding 一律加 COLOR_ATTACHMENT；擷取的平面層要取樣）
      td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (ci->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) td.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
      td.Format = fi->create;
    }
    sc->vk_format = fi->vk;
    sc->depth = fi->depth;
    VkImageLayout first_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    int vk_reported = 0;
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
      HRESULT hr = s->d3d_dev->CreateTexture2D(&td, nullptr, &sc->d3d_tex[i]);
      if (SUCCEEDED(hr)) hr = sc->d3d_tex[i]->QueryInterface(__uuidof(IDXGIVkInteropSurface), (void **) &sc->d3d_surf[i]);
      VkImageCreateInfo vci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      if (SUCCEEDED(hr)) hr = sc->d3d_surf[i]->GetVulkanImageInfo(&sc->images[i], &first_layout, &vci);
      if (SUCCEEDED(hr) && !sc->images[i]) hr = E_FAIL;
      if (FAILED(hr)) {
        logf("xrCreateSwapchain(D3D11): 建貼圖或取 VkImage 失敗 hr=0x%08lx（%ux%u dxgi=%lld create=%d mips=%u array=%u samples=%u bind=0x%x）", (unsigned long) hr,
          ci->width, ci->height, (long long) ci->format, (int) td.Format, td.MipLevels, td.ArraySize, td.SampleDesc.Count, td.BindFlags);
        for (uint32_t k = 0; k <= i; k++) {
          if (sc->d3d_surf[k]) sc->d3d_surf[k]->Release();
          if (sc->d3d_tex[k]) sc->d3d_tex[k]->Release();
          sc->d3d_surf[k] = nullptr;
          sc->d3d_tex[k] = nullptr;
          sc->images[k] = VK_NULL_HANDLE;
        }
        return XR_ERROR_RUNTIME_FAILURE;
      }
      vk_reported = (int) vci.format;
      sc->vk_image_format = vci.format;
    }
    logf("xrCreateSwapchain(D3D11) dxgi=%lld create=%d bind=0x%x -> DXVK VkImage format=%d layout=%d（擷取用 vk=%d）", (long long) ci->format, (int) td.Format, td.BindFlags,
      vk_reported, (int) first_layout, (int) fi->vk);
    return XR_SUCCESS;
  }
#endif

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo *ci, XrSwapchain *out) {
    CHECK_SESSION(session);
    if (!ci || !out) return XR_ERROR_VALIDATION_FAILURE;
#if defined(_WIN32)
    if (s->d3d11) {
      if (ci->faceCount != 1) return XR_ERROR_FEATURE_UNSUPPORTED;
      if (!dxgi_format(ci->format)) return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
      auto *sc = new Swapchain();
      sc->session = s;
      sc->ci = *ci;
      sc->ci.next = nullptr;
      const XrResult r = create_swapchain_d3d11(s, ci, sc);
      if (r != XR_SUCCESS) {
        delete sc;
        return r;
      }
      {
        std::lock_guard lk(inst->m);
        sc->id = s->swapchain_count++;
        sc->eye_role = sc->depth ? -1 : (int) s->color_swapchain_count++;
        s->swapchains.push_back(sc);
        if (g_eye && sc->eye_role >= 0) __atomic_store_n(&g_eye->color_swapchains, s->color_swapchain_count, __ATOMIC_RELEASE);
        if (sc->eye_role == 0) s->layer_requery_from = s->frame_seq;  // §DUAL-ABANDON：只看這一場的第一個顏色 swapchain
        if (sc->eye_role >= 0) eye_add_images(sc->images, kSwapchainImages, ci->width, ci->height, ci->arraySize ? ci->arraySize : 1, (uint32_t) sc->vk_format, inst->cfg.layer_capture);
      }
      logf("xrCreateSwapchain #%u %ux%u fmt=%lld xrUsage=0x%llx array=%u samples=%u mips=%u", sc->id, ci->width, ci->height,
        (long long) ci->format, (unsigned long long) ci->usageFlags, ci->arraySize, ci->sampleCount, ci->mipCount);
      *out = (XrSwapchain) sc;
      return XR_SUCCESS;
    }
#endif
    bool fmt_ok = false;
    for (int64_t f : kFormats) fmt_ok = fmt_ok || f == ci->format;
    if (!fmt_ok) return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    if (ci->faceCount != 1) return XR_ERROR_FEATURE_UNSUPPORTED;

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!is_depth(ci->format)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    auto *sc = new Swapchain();
    sc->session = s;
    sc->ci = *ci;
    sc->ci.next = nullptr;
    sc->vk_format = (VkFormat) ci->format;
    sc->depth = is_depth(ci->format);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s->phys, &mp);
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
      VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      // §REVIEW-1215 SV-R032：不修——sRGB 交換鏈沒帶 MUTABLE 時，擷取端 set_for 用 UNORM view 取樣不合規格（VUID 01761）。
      // 現用的 NVIDIA 驅動照樣建得出 view、平面層看得到；對 *_SRGB 一律加 MUTABLE 會改影像建立旗標，
      // 要在 Linux VR 主機用 Vulkan binding 的遊戲實跑平面層（選單、疊層）確認畫面與效能沒有變才能改
      ici.flags = (ci->usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = (VkFormat) ci->format;
      ici.extent = {ci->width, ci->height, 1};
      ici.mipLevels = ci->mipCount ? ci->mipCount : 1;
      ici.arrayLayers = ci->arraySize ? ci->arraySize : 1;
      ici.samples = (VkSampleCountFlagBits) (ci->sampleCount ? ci->sampleCount : 1);
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = usage;
      ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      VkResult r = vkCreateImage(s->dev, &ici, nullptr, &sc->images[i]);
      VkMemoryRequirements req {};
      if (r == VK_SUCCESS) {
        vkGetImageMemoryRequirements(s->dev, sc->images[i], &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
          if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = t;
            break;
          }
        }
        VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        r = type == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkAllocateMemory(s->dev, &ai, nullptr, &sc->mems[i]);
      }
      if (r == VK_SUCCESS) r = vkBindImageMemory(s->dev, sc->images[i], sc->mems[i], 0);
      if (r != VK_SUCCESS) {
        logf("xrCreateSwapchain: Vulkan 失敗 %d（%ux%u fmt=%lld usage=0x%x）", (int) r, ci->width, ci->height, (long long) ci->format, usage);
        for (uint32_t k = 0; k <= i; k++) {
          if (sc->images[k]) vkDestroyImage(s->dev, sc->images[k], nullptr);
          if (sc->mems[k]) vkFreeMemory(s->dev, sc->mems[k], nullptr);
        }
        delete sc;
        return XR_ERROR_RUNTIME_FAILURE;
      }
    }
    {
      std::lock_guard lk(inst->m);
      sc->id = s->swapchain_count++;
      sc->eye_role = is_depth(ci->format) ? -1 : (int) s->color_swapchain_count++;
      s->swapchains.push_back(sc);
      if (g_eye && sc->eye_role >= 0) __atomic_store_n(&g_eye->color_swapchains, s->color_swapchain_count, __ATOMIC_RELEASE);
      if (sc->eye_role == 0) s->layer_requery_from = s->frame_seq;  // §DUAL-ABANDON：只看這一場的第一個顏色 swapchain
      if (sc->eye_role >= 0) eye_add_images(sc->images, kSwapchainImages, ci->width, ci->height, ci->arraySize ? ci->arraySize : 1, (uint32_t) ci->format, inst->cfg.layer_capture);
    }
    logf("xrCreateSwapchain #%u %ux%u fmt=%lld xrUsage=0x%llx array=%u samples=%u mips=%u", sc->id, ci->width, ci->height,
      (long long) ci->format, (unsigned long long) ci->usageFlags, ci->arraySize, ci->sampleCount, ci->mipCount);
    *out = (XrSwapchain) sc;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySwapchain(XrSwapchain swapchain) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (!g_instance || !g_instance->session) return XR_ERROR_HANDLE_INVALID;
    // §REVIEW-1215 R032：先確認 swapchain 屬於目前 session 且仍在清單中，重複 destroy／偽造 handle 不得解參考 sc->session
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    Session *s = inst->session;
    if (!swapchain_registered_locked(s, sc)) return XR_ERROR_HANDLE_INVALID;
    destroy_swapchain_locked(sc);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t cap, uint32_t *count, XrSwapchainImageBaseHeader *images) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    if (!g_instance || !g_instance->session) return XR_ERROR_HANDLE_INVALID;
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    Session *s = inst->session;
    if (!swapchain_registered_locked(s, sc)) return XR_ERROR_HANDLE_INVALID;
    *count = kSwapchainImages;
    if (cap == 0) return XR_SUCCESS;
    if (cap < kSwapchainImages || !images) return XR_ERROR_SIZE_INSUFFICIENT;
#if defined(_WIN32)
    if (s->d3d11) {
      auto *d3d = (XrSwapchainImageD3D11KHR *) images;
      for (uint32_t i = 0; i < kSwapchainImages; i++) {
        if (d3d[i].type != XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) return XR_ERROR_VALIDATION_FAILURE;
        d3d[i].texture = sc->d3d_tex[i];
      }
      return XR_SUCCESS;
    }
#endif
    auto *vk = (XrSwapchainImageVulkanKHR *) images;
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
      if (vk[i].type != XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR) return XR_ERROR_VALIDATION_FAILURE;
      vk[i].image = sc->images[i];
    }
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo *, uint32_t *index) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (!index) return XR_ERROR_VALIDATION_FAILURE;
    if (!g_instance || !g_instance->session) return XR_ERROR_HANDLE_INVALID;
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    Session *s = inst->session;
    if (!swapchain_registered_locked(s, sc)) return XR_ERROR_HANDLE_INVALID;
    if (sc->acquired.size() >= kSwapchainImages) return XR_ERROR_CALL_ORDER_INVALID;
    if (s->ft_acq_first == 0) s->ft_acq_first = mono_ns();
    *index = sc->next;
    sc->acquired.push_back(sc->next);
    sc->next = (sc->next + 1) % kSwapchainImages;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo *) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (!g_instance || !g_instance->session) return XR_ERROR_HANDLE_INVALID;
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    if (!swapchain_registered_locked(inst->session, sc)) return XR_ERROR_HANDLE_INVALID;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo *) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    if (!g_instance || !g_instance->session) return XR_ERROR_HANDLE_INVALID;
    Instance *inst = g_instance;
    // §REVIEW-1215 R032：改從目前 instance 的 session 反查 swapchain，確認屬於這個 session 才操作（原本直接解參考 sc->session）
    std::lock_guard lk(inst->m);
    Session *s = inst->session;
    if (!swapchain_registered_locked(s, sc)) return XR_ERROR_HANDLE_INVALID;
    if (sc->acquired.empty()) return XR_ERROR_CALL_ORDER_INVALID;
    sc->last_released = (int) sc->acquired.front();
    sc->acquired.pop_front();
    sc->releases++;
    s->ft_rel_last = mono_ns();
    // §VR-STAMP-EARLY（2026-12-15）：一卡一眼由 layer 擷取時，layer 在這一幀複製進 swapchain 的指令送出後就把兩眼交給 server，
    // 遊戲可能很久之後才呼叫 xrEndFrame（xrizer 在下一次 WaitGetPoses 才結束這一幀；讀取畫面時主執行緒常卡幾十 ms）。
    // 以前戳記只在 xrEndFrame 寫，server 先收到影像就對不到這一幀的算圖姿態，只能送 POSE_FALLBACK（原點），頭盔上那一張
    // 被擺到原點：開場讀取畫面的羊一閃到別的位置（12-14 使用者回報的錯位）。
    // 這裡在第一次 release（這一幀已經 BeginFrame、也已經 LocateViews 過這一幀的顯示時刻）先蓋章；xrEndFrame 看到已經蓋過就不重蓋，
    // server 先後讀到的都是同一顆。查不到這一幀自己的姿態就不提早蓋，留給 xrEndFrame。
    if (s->inst->cfg.layer_capture && s->frame_begun && s->frame_seq != 0 && s->early_stamp_seq != s->frame_seq) {
      if (const Session::LocatedHead *lh = find_located_locked(s, s->begun_display_time)) {
        publish_stamp(s->frame_seq, lh->head, lh->sample, s->late_code_for(s->begun_display_time));
        s->early_stamp_seq = s->frame_seq;
        s->early_stamp_time = lh->time;
        s->early_stamps++;
      }
    }
    // 一卡一眼：左眼 release 之後，下一批繪圖是右眼。不看 present 次數。
    if (sc->eye_role == 0) eye_set(1);
    else if (sc->eye_role == 1) eye_set(-1);
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- 幀迴圈

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrWaitFrame(XrSession session, const XrFrameWaitInfo *, XrFrameState *fs) {
    CHECK_SESSION(session);
    if (!fs) return XR_ERROR_VALIDATION_FAILURE;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    // §VR-RT-PACE：server 的指令（更新率、相位修正）。不可用（舊 server、沒有場次）時 cmd 是 nullptr＝原本的節拍
    const Track trk = read_track();
    const viple_xr::PaceCmd *cmd = viple_xr::pace_cmd_valid(trk.s, trk.ok) ? &trk.s.pace : nullptr;
    int64_t target;
    int64_t display;
    int64_t period = 0;
    bool wait_capture = false;
    bool wait_layer = false;
    uint64_t wait_frame_k = 0;
    uint64_t wait_frame_seq = 0;
    {
      std::lock_guard lk(inst->m);
      const int64_t now = mono_ns();
      s->ft_wait_in = now;
      g_wd_wait_tid.store(plat::current_tid(), std::memory_order_relaxed);
      period = viple_xr::pace_period_ns(cmd, inst->cfg.hz, now);
      // §VR-HALF-STRIDE：stride 只改放行步長（每兩格一次），period 仍是面板週期（格線、相位修正與下面的擷取等待、回報都照面板週期走）。
      // stride 剛變、同一個 epoch 時先把下一格挪到新步長的格線上，否則切進 2 會多一次一格的間隔、切回 1 會多等一格。
      if (cmd != nullptr && s->pace_on && s->pace_cmd.epoch == cmd->epoch) {
        s->next_frame_ns = viple_xr::pace_stride_adjust_next(s->next_frame_ns, period, s->pace_cmd.stride, cmd->stride);
      }
      const viple_xr::WaitPlan plan =
        viple_xr::pace_wait(s->next_frame_ns, now, period, cmd != nullptr, viple_xr::pace_effective_stride(cmd));
      target = plan.target;
      s->next_frame_ns = plan.next;
      // predictedDisplayTime 照放行時刻＋一個面板週期（stride=2 也不變兩格；維持原本的意思）
      display = viple_xr::pace_display_ns(target, period, s->last_display_ns, cmd != nullptr);
      s->last_display_ns = display;
      s->waited_late[s->waited_late_n++ % 8] = {display, viple_xr::pace_late_code(plan), 0};
      s->period_ns = period;
      s->frames_waited++;
      wait_frame_k = s->frames_waited;
      wait_frame_seq = s->frame_seq;  // §VR-CAP-WAIT：上一格 xrBeginFrame 的 tick（用來和一卡一眼 layer 的 tick 對齊）
      // §VR-CAP-WAIT：runtime 自己擷取等自己的 fence；一卡一眼由 layer 擷取時等 layer 公布的兩個 fence。
      wait_capture = inst->cfg.wait_capture_fence && !inst->cfg.layer_capture;
      wait_layer = inst->cfg.wait_capture_fence && inst->cfg.layer_capture && s->layer_status != nullptr;
      const viple_xr::PaceCmd use = cmd ? *cmd : viple_xr::PaceCmd {};
      if ((cmd != nullptr) != s->pace_on || use.epoch != s->pace_cmd.epoch) {
        logf("[VIPLE-VR-RT-PACE] %s (configured %.1f Hz)", cmd ? "following the server: refresh rate and phase" : "no usable server commands: running at the configured rate",
          (double) inst->cfg.hz);
      }
      if (cmd && use.hz_mhz != (s->pace_on && use.epoch == s->pace_cmd.epoch ? s->pace_cmd.hz_mhz : 0u)) {
        logf("[VIPLE-VR-RT-PACE] refresh rate now %.3f Hz (asked by the server, change %u this session)",
          1e9 / (double) viple_xr::pace_nominal_ns(cmd, inst->cfg.hz), use.hz_gen);
      }
      // §VR-HALF-STRIDE：放行步長變了才印（server 切換時也有一行，那行帶量到的遊戲幀率）
      if (cmd && s->pace_on && use.epoch == s->pace_cmd.epoch &&
          viple_xr::pace_effective_stride(&use) != viple_xr::pace_effective_stride(&s->pace_cmd)) {
        logf("[VIPLE-VR-RT-PACE] releasing xrWaitFrame every %u panel period(s) (stride %u -> %u, half-rate session)",
          viple_xr::pace_effective_stride(&use), viple_xr::pace_effective_stride(&s->pace_cmd), viple_xr::pace_effective_stride(&use));
      }
      s->pace_ppm = cmd ? viple_xr::pace_ppm_at(use, now) : 0;
      if (cmd && (use.epoch != s->pace_cmd.epoch || use.hz_gen != s->pace_cmd.hz_gen || now - s->pace_ack_ns >= viple_xr::kPaceAckEveryNs)) {
        publish_pace_ack(use, s->pace_ppm, now);
        s->pace_ack_ns = now;
      }
      s->pace_on = cmd != nullptr;
      s->pace_cmd = use;
    }
    sleep_until_ns(target);
    int64_t waited_ns = 0;
    if (wait_capture) {
      // 不可以拿著 inst->m 等：Capture 自己鎖 m_、等待時放掉；最多 kCaptureWaitMaxPeriods 格，連續逾時先停一段時間再試。
      waited_ns = s->capture.wait_frame_fence(wait_frame_k, period);
    } else if (wait_layer) {
      // 一卡一眼：等前兩格左右兩張卡的擷取 fence（layer 公布的共享狀態）；沒有紀錄就不等。
      waited_ns = s->capture.wait_layer_frame_fence(wait_frame_seq, period, s->layer_status);
    }
    {
      std::lock_guard lk(inst->m);
      if (waited_ns != 0) {
        for (Session::WaitedLate &w : s->waited_late) {
          if (w.display == display) {
            w.wait_ns = waited_ns;
            w.display += viple_xr::capture_wait_display_shift_ns(waited_ns, period);
            break;
          }
        }
        // 等超過一格：這一幀與下一次的節拍一起往後挪整數格，相位不變
        if (const int64_t shift = viple_xr::capture_wait_display_shift_ns(waited_ns, period); shift > 0) {
          if (s->last_display_ns == display) {
            s->last_display_ns += shift;
            s->next_frame_ns += shift;
          }
          display += shift;
        }
      }
      s->pending_layer_wait_ns = (wait_layer && waited_ns > 0) ? waited_ns : 0;  // xrBeginFrame 寫給 layer 調整 FrameMsg 的 t_submit
      s->ft_wait_out = mono_ns();
      fs->predictedDisplayTime = display;
      s->waited_times.push_back(fs->predictedDisplayTime);  // §VR-STAMP-EARLY（與 xrReleaseSwapchainImage 共用 inst->m）
      if (s->waited_times.size() > 4) s->waited_times.pop_front();
      // 標稱週期，不含相位修正：OpenVR 轉換層把它換成 Prop_DisplayFrequency，Unity 的 SteamVR 外掛每格拿它設物理步長；
      // 相位修正每秒都在變，不可以讓物理跟著抖（SteamVR 路徑也是這樣：顯示頻率固定，只動 vsync）。
      // §VR-HALF-STRIDE：stride=2（每兩格放行一次）時也維持標稱面板週期、不改成兩格——面板顯示更新率沒有變，
      // 只有虛擬 vsync 的放行節拍變了；中途改成兩格會讓拿它當物理步長的遊戲步長突然翻倍（切回來再翻回去），
      // OpenVR 轉換層也會把顯示頻率誤報成半速。放行間隔變兩格這件事，遊戲從 xrWaitFrame 的到達時刻就看得到，不需要改這個欄位。
      fs->predictedDisplayPeriod = viple_xr::pace_nominal_ns(cmd, inst->cfg.hz);
      fs->shouldRender = XR_TRUE;
    }
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrBeginFrame(XrSession session, const XrFrameBeginInfo *) {
    CHECK_SESSION(session);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    std::lock_guard lk(inst->m);
    const bool discarded = s->frame_begun;
    s->frame_begun = true;
    if (!s->waited_times.empty()) {  // §VR-STAMP-FRAME：這一幀的顯示時間在這裡定下來，之後別的執行緒再 WaitFrame 也不影響
      s->begun_display_time = s->waited_times.front();
      s->waited_times.pop_front();
    }
    s->ft_begin = mono_ns();
    s->capture.on_begin_frame();
    const int64_t layer_wait_ns = s->pending_layer_wait_ns;
    s->pending_layer_wait_ns = 0;
    if (!discarded) {
      s->frame_seq++;
      // §VR-CAP-WAIT：把這一格 xrWaitFrame 等的時間告訴 layer（依這一幀的 tick），它送 FrameMsg 時從 t_submit 扣回。
      if (s->layer_status && layer_wait_ns > 0) viple_vr_capture::publish_wait(s->layer_status, s->frame_seq, layer_wait_ns);
      if (g_eye) __atomic_store_n(&g_eye->frame_tick, s->frame_seq, __ATOMIC_RELEASE);
    }
    eye_set(0);  // 新的一幀從左眼開始。tick 先寫好，layer 在第一筆繪圖就讀得到
    return discarded ? XR_FRAME_DISCARDED : XR_SUCCESS;
  }

  // §XR-QUAD：一卡一眼時把這一幀的平面層交給 layer，由它在兩張卡各畫自己那一眼。呼叫端持有 inst->m
  // D3D11：要先讓 DXVK 把這一幀的指令送完（平面層的內容、兩眼的複製），再鎖住送出佇列才可以叫——和單卡擷取同一個做法。
  // Vulkan binding：xrEndFrame 期間遊戲本來就不可以同時用綁定的那條 queue。
  void send_quads_to_layer(Session *s, int64_t now) {
    namespace xq = viple_xr_quads;
    const uint32_t count = (uint32_t) std::min<size_t>(s->quads_scratch.size(), xq::kMaxQuads);
    if (!s->quad_gate.want(count, now)) return;
    xq::Status st = xq::Status::Off;
    const bool old_layer = !s->quad_fn && !(s->quad_fn = (xq::ExportFn) viple_vr_ipc::find_dual_layer_export(xq::kExportName));
    if (!old_layer) {
      xq::Frame f {};
      f.struct_size = sizeof(f);
      f.version = xq::kVersion;
      f.quad_size = sizeof(xq::Quad);
      f.count = count;
      f.device = (uint64_t) (uintptr_t) s->dev;
      f.queue = (uint64_t) (uintptr_t) s->queue;
      f.tick = s->frame_seq;
      for (uint32_t i = 0; i < count; i++) {
        const viple_xr::QuadDraw &d = s->quads_scratch[i];
        xq::Quad &q = f.quads[i];
        q.image = (uint64_t) d.image;
        q.content = d.content;
        q.source = d.source;
        memcpy(q.mvp, d.mvp, sizeof(q.mvp));
        memcpy(q.uv, d.uv, sizeof(q.uv));
        q.array_index = d.array_index;
        q.layout = (uint32_t) d.layout;
        q.pipe = d.pipe;
        q.eyes = (d.eye[0] ? 1u : 0u) | (d.eye[1] ? 2u : 0u);
      }
#if defined(_WIN32)
      const bool lock = s->d3d11 && s->d3d_iop && count != 0;  // 沒有平面層的幀 layer 只把留著的交出去，不碰佇列
      if (lock) {
        f.queue = 0;
        d3d_queue_lock(s->d3d_iop);
      }
#endif
      st = (xq::Status) s->quad_fn(&f);
#if defined(_WIN32)
      if (lock) d3d_queue_unlock(s->d3d_iop);
#endif
    }
    s->quad_gate.result(st, now);
    const uint32_t shown = old_layer ? 100u : (uint32_t) st;
    if (count && shown != s->quad_status && s->quad_status_logs < 30) {
      s->quad_status = shown;
      s->quad_status_logs++;
      char b[240];
      snprintf(b, sizeof b, "[VIPLE-XR-QUAD] dual-GPU layer: %s (tick=%llu quads=%u)", old_layer ? "this layer version cannot draw quad layers, they stay invisible" : xq::status_name(shown),
        (unsigned long long) s->frame_seq, count);
      viple_xr::log_line(b);
    }
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEndFrame(XrSession session, const XrFrameEndInfo *fe) {
    CHECK_SESSION(session);
    if (!fe) return XR_ERROR_VALIDATION_FAILURE;
    if (fe->layerCount && !fe->layers) return XR_ERROR_VALIDATION_FAILURE;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    std::lock_guard lk(inst->m);
    const int64_t end_in = mono_ns();
    s->frame_begun = false;
    s->frames_ended++;
    const uint64_t frame_id = s->frames_ended;  // §VR-CAP-WAIT：這一幀的序號（xrEndFrame 次數），與 xrWaitFrame 的 k 對齊
    // §VR-STAMP-FRAME：WaitFrame 沒有配到 BeginFrame（程式跳過一幀）時佇列會一直落後一格；已經交出去的顯示時間以前的都不會再用到
    while (!s->waited_times.empty() && s->waited_times.front() <= fe->displayTime) s->waited_times.pop_front();

    // §REVIEW-1215 R032：這是每幀熱路徑；追蹤共享區整幀只讀一次，供投影層／平面層／蓋章共用，
    // 不再每個 eye／quad 各自鎖 mutex 並 memcpy 整份 TrackShm。
    const Track trk = read_track();

    // 這一幀左右眼各用哪個 swapchain 的哪一塊（projection layer 的 views[0]／[1]），以及要疊上去的平面層。
    // wineopenxr 在 xrReleaseSwapchainImage 時已讓 DXVK 把指令送完，進到這裡時又鎖住送出佇列，所以可以直接用遊戲的 VkQueue。
    viple_xr::EyeSource eyes[2];
    Mat4 view_proj[2] {};
    bool have_proj = false;
    XrCompositionLayerFlags proj_flags = 0;
    // 這一幀各種 space 在世界座標的姿態。鎖在頭上的（VIEW）用遊戲畫這一幀時拿到的頭部姿態：現在再問一次是新的姿態，
    // 頭上的介面會跟著兩次的差抖動。回 false＝動作空間的手把沒在追蹤
    const Session::LocatedHead *const frame_head = find_located_locked(s, fe->displayTime);
    auto frame_space = [&](Space *sp, XrPosef &out) {
      if (frame_head && !sp->is_action && sp->type == XR_REFERENCE_SPACE_TYPE_VIEW) {
        out = pmul(frame_head->head, sp->offset);
        return true;
      }
      const Located l = space_located(sp, fe->displayTime, trk);
      out = l.pose;
      return l.valid;
    };
    for (uint32_t i = 0; i < fe->layerCount && !have_proj; i++) {
      const XrCompositionLayerBaseHeader *l = fe->layers[i];
      if (!l || l->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
      const XrCompositionLayerProjection *p = (const XrCompositionLayerProjection *) l;
      if (p->viewCount && !p->views) return XR_ERROR_VALIDATION_FAILURE;
      auto *psp = (Space *) p->space;
      if (psp && !space_registered_locked(s, psp)) return XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032：驗證 layer 的 space
      proj_flags = p->layerFlags;
      XrPosef proj_base = kIdentity;
      if (psp) frame_space(psp, proj_base);
      bool eye_valid[2] {false, false};
      for (uint32_t v = 0; v < p->viewCount && v < 2; v++) {
        auto *sc = (Swapchain *) p->views[v].subImage.swapchain;
        if (sc && !swapchain_registered_locked(s, sc)) return XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032：驗證 layer 的 swapchain
        if (!sc || sc->last_released < 0 || sc->depth) continue;
        if (!sc->proj_listed) {
          sc->proj_listed = true;
          // 兩個 view 用同一個 swapchain（xrizer：一個兩層的 swapchain）＝兩眼共用；否則這個 view 就是它的眼別
          const int role = (p->viewCount >= 2 && p->views[0].subImage.swapchain == p->views[1].subImage.swapchain) ? 2 : (int) v;
          eye_add_proj(sc->images, kSwapchainImages, role);
          if (!s->proj_seen) {
            // 載入很久才送投影層的遊戲：從第一個顏色 swapchain 起算的 2700 幀這時可能已經過了，layer 卻要看到投影層之後才判得出
            // 擷取接不接得上（原生 Vulkan 的分眼），所以從這裡再給一次完整的重問視窗（只移一次）
            s->proj_seen = true;
            s->layer_requery_from = s->frame_seq;
          }
          logf("投影層用的 swapchain #%u 已記進 eye_state（一卡一眼的 layer 只把這些當成眼睛的畫面；眼別 %s）", sc->id, role == 2 ? "兩眼共用" : (role == 0 ? "左" : "右"));
        }
        eyes[v].image = sc->images[sc->last_released];
        eyes[v].format = sc->vk_format;
        eyes[v].image_format = sc->vk_image_format;
        eyes[v].layout = swapchain_layout(sc, (uint32_t) sc->last_released);
        // §RECT-FLIP：「這一眼要翻轉」有兩種寫法——OpenComposite 給負的 imageRect；xrizer 照規範把 fov 的上下（左右）邊界對調
        //（XrFovf：angleDown > angleUp＝內容要上下翻）。都換成負的 rect，擷取端只認一種；兩種同時出現就是翻兩次＝不翻。
        XrRect2Di vr = p->views[v].subImage.imageRect;
        XrFovf vf = p->views[v].fov;
        if (vf.angleDown > vf.angleUp) {
          std::swap(vf.angleDown, vf.angleUp);
          vr.offset.y += vr.extent.height, vr.extent.height = -vr.extent.height;
        }
        if (vf.angleLeft > vf.angleRight) {
          std::swap(vf.angleLeft, vf.angleRight);
          vr.offset.x += vr.extent.width, vr.extent.width = -vr.extent.width;
        }
        eyes[v].rect = vr;
        eyes[v].array_index = p->views[v].subImage.imageArrayIndex;
        eye_valid[v] = true;
        const XrPosef eye_world = pmul(proj_base, p->views[v].pose);
        view_proj[v] = mmul(proj_matrix(vf), pose_matrix(pinv(eye_world)));  // 平面層疊在翻正之後的眼圖上
      }
      if (eye_valid[0] || eye_valid[1]) eye_set_proj_views(eyes, eye_valid);
      have_proj = true;
    }
    // §XR-QUAD：先把這一幀所有的層數過一遍（不管畫不畫得了、有沒有投影層），再決定每個平面層怎麼疊（viple_xr_quads.h）
    namespace xq = viple_xr_quads;
    xq::FrameCounts qc;
    s->quads_scratch.clear();  // §REVIEW-1215 R032：重用容量，避免每幀配置 vector<QuadDraw>
    // 排成要畫的順序：墊在投影層下面的放前段、離眼圖最近的先畫；疊在上面的照原順序接在後面
    bool seen_proj = false;
    for (uint32_t i = 0; i < fe->layerCount; i++) {
      const XrCompositionLayerBaseHeader *l = fe->layers[i];
      if (!l) continue;
      if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
        if (seen_proj) qc.extra_projection++;  // 只擷取第一個投影層
        seen_proj = true;
        continue;
      }
      if (l->type != XR_TYPE_COMPOSITION_LAYER_QUAD) {
        if (l->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) qc.cylinder++;
        else if (l->type == XR_TYPE_COMPOSITION_LAYER_CUBE_KHR) qc.cube++;
        else if (l->type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR || l->type == XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR) qc.equirect++;
        else qc.other++;
        continue;
      }
      auto *q = (const XrCompositionLayerQuad *) l;
      auto *sc = (Swapchain *) q->subImage.swapchain;
      auto *qsp = (Space *) q->space;
      if (sc && !swapchain_registered_locked(s, sc)) return XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032
      if (qsp && !space_registered_locked(s, qsp)) return XR_ERROR_HANDLE_INVALID;
      XrPosef base = kIdentity;
      const uint32_t layers = sc && sc->ci.arraySize ? sc->ci.arraySize : 1;
      if (!sc || sc->last_released < 0 || sc->depth || q->subImage.imageArrayIndex >= layers || !qsp || !frame_space(qsp, base)) {
        qc.unusable++;
        continue;
      }
      const uint32_t blend = xq::blend_of((q->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) != 0, (q->layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) != 0);
      bool left = q->eyeVisibility != XR_EYE_VISIBILITY_RIGHT, right = q->eyeVisibility != XR_EYE_VISIBILITY_LEFT;
      // §DUAL-SWAP-EYES：eyeVisibility 的左／右是遊戲眼（它的第 0 眼）；對調後遊戲的左眼是 slot 1 的影像，
      // 旗標跟著換到另一眼才不會畫進相反的眼。mvp 照 slot 算（views[slot] 的 pose），不跟著換
      if (s->swap_eyes) std::swap(left, right);
      const XrRect2Di &r = q->subImage.imageRect;
      qc.blend[blend]++;
      (left && right ? qc.eye_both : left ? qc.eye_left : qc.eye_right)++;
      (qsp->is_action ? qc.sp_other : qsp->type == XR_REFERENCE_SPACE_TYPE_VIEW ? qc.sp_view : qsp->type == XR_REFERENCE_SPACE_TYPE_LOCAL ? qc.sp_local : qsp->type == XR_REFERENCE_SPACE_TYPE_STAGE ? qc.sp_stage : qc.sp_other)++;
      qc.size(q->size.width, q->size.height, (uint32_t) std::abs(r.extent.width), (uint32_t) std::abs(r.extent.height));
      if (!have_proj) {
        qc.no_projection++;
        continue;
      }
      const xq::Place place = xq::place_of(!seen_proj, (proj_flags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) != 0, (proj_flags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) != 0);
      (place == xq::Place::Over ? qc.over : place == xq::Place::Under ? qc.under : place == xq::Place::Hidden ? qc.hidden : qc.unsupported)++;
      if (place == xq::Place::Hidden || place == xq::Place::Unsupported) continue;
      viple_xr::QuadDraw d;
      d.image = sc->images[sc->last_released];
      d.format = sc->vk_format;
      d.array_index = q->subImage.imageArrayIndex;  // §REVIEW-1215 R032：保留 imageArrayIndex 給取樣與屏障
      d.layout = swapchain_layout(sc, (uint32_t) sc->last_released);
      d.uv[0] = (float) r.offset.x / (float) sc->ci.width;
      d.uv[1] = (float) r.offset.y / (float) sc->ci.height;
      d.uv[2] = (float) r.extent.width / (float) sc->ci.width;
      d.uv[3] = (float) r.extent.height / (float) sc->ci.height;
      d.pipe = xq::pipe_of(place, blend);
      d.content = sc->releases;
      d.source = sc->serial;
      d.eye[0] = left;
      d.eye[1] = right;
      const Mat4 model = pose_matrix(pmul(base, q->pose), q->size.width, q->size.height);
      for (int e = 0; e < 2; e++) {
        const Mat4 mvp = mmul(view_proj[e], model);
        memcpy(d.mvp[e], mvp.m, sizeof(mvp.m));
      }
      if (place == xq::Place::Under) s->quads_scratch.insert(s->quads_scratch.begin(), d);
      else s->quads_scratch.push_back(d);
    }
    if (const std::string line = s->quad_log.frame(qc, inst->cfg.layer_capture ? "layer" : "runtime", end_in); !line.empty()) viple_xr::log_line(line.c_str());
    // §VR-DUAL-LATEDECLINE（2026-12-08）：layer 的第二張卡常在 xrCreateSession 問過狀態之後才建，建不起來時 runtime
    // 已經決定交給 layer 擷取、自己不擷取 → 整場零幀。開場 30 秒內每 45 幀重問一次，layer 說不分眼就改回自己擷取並排。
    // （Windows 的 query_dual_layer 每次都會多一個 DLL 參照，所以只在開場問有限次數。）
    // §DUAL-ABANDON（2026-12-16）：layer 要等顏色 swapchain 建好才判得出「沒有任何裝置建第二張卡」（原生 Vulkan 的遊戲），
    // 而遊戲可能載入很久才建 swapchain（frame_seq 在 xrBeginFrame 就會走），所以 30 秒的視窗改從第一個顏色 swapchain 建立時起算（之後的 overlay swapchain 不重開視窗）。
    if (inst->cfg.ipc && inst->cfg.layer_capture && s->frame_seq % 45 == 0 && s->frame_seq <= s->layer_requery_from + 45ull * 60ull) {
      uint32_t queried = (uint32_t) viple_vr_ipc::LayerState::Unknown;
      viple_vr_ipc::query_dual_layer(&queried);
      const uint32_t ls = queried != (uint32_t) viple_vr_ipc::LayerState::Unknown ? queried : g_layer_state.load(std::memory_order_acquire);
      if (ls == (uint32_t) viple_vr_ipc::LayerState::DualDeclined) {
        inst->cfg.layer_capture = false;
        if (g_eye) __atomic_fetch_and(&g_eye->flags, ~kVipleEyeFlagLayerCapture, __ATOMIC_RELEASE);
        publish_layer_info(inst->cfg, g_eye);
        if (s->layer_status_fn) {
          s->layer_status_fn(sizeof(viple_vr_capture::Status), viple_vr_capture::kVersion, 0);  // §VR-CAP-WAIT：不再由 layer 擷取，停掉它的追蹤
          s->layer_status_fn = nullptr;
          s->layer_status = nullptr;
        }
        s->pending_layer_wait_ns = 0;
        if (inst->cfg.wait_capture_fence) s->capture.reset_wait();  // 換成 runtime 自己的單卡 fence，舊的雙卡紀錄不可以接著用
        s->capture.set_wait_enabled(inst->cfg.wait_capture_fence);  // §VR-CAP-WAIT：改回自己擷取，之後才等得到 fence
        if (inst->cfg.wait_capture_fence) logf("wait_capture_fence=1：layer 不分眼，改由 runtime 擷取後開始等第 k−2 幀的 fence");
        logf("layer_capture=0：layer 在 session 開始後回報不分眼（state=%u，frame=%llu），改由 runtime 自己擷取並排", ls,
          (unsigned long long) s->frame_seq);
      }
    }
    // 蓋章用這一幀 LocateViews 給遊戲的姿態；遊戲沒呼叫（或 displayTime 對不上）才退回當下的 head_world。
    // layer_capture：這一幀由雙卡 layer 擷取，它送出的幀帶 eye_state 的 frame_tick，蓋章用同一個值
    const uint64_t stamp_tick = inst->cfg.layer_capture ? s->frame_seq : s->capture.next_tick();
    if (inst->cfg.layer_capture && s->early_stamp_seq == stamp_tick) {
      // §VR-STAMP-EARLY：release 時已經蓋過這一幀（server 可能已經讀走），不再改
      if (s->early_stamp_time != fe->displayTime && ++s->stamp_mismatch <= 5)
        logf("提早蓋章的顯示時間和 xrEndFrame 不同（第 %llu 次，tick=%llu，差 %.2f ms）：這一幀的姿態可能配錯", (unsigned long long) s->stamp_mismatch,
          (unsigned long long) stamp_tick, (double) (fe->displayTime - s->early_stamp_time) / 1e6);
    } else if (const Session::LocatedHead *lh = find_located_locked(s, fe->displayTime)) {
      publish_stamp(stamp_tick, lh->head, lh->sample, s->late_code_for(s->begun_display_time));
    } else {
      uint32_t sample_id = 0;
      const XrPosef stamped = head_located(s, fe->displayTime, trk, &sample_id).pose;
      publish_stamp(stamp_tick, stamped, sample_id, s->late_code_for(s->begun_display_time));
    }
    if (inst->cfg.layer_capture) send_quads_to_layer(s, end_in);  // 要在下面的 FlushRenderingCommands 之前：layer 可能正留著這一幀
    if (!inst->cfg.layer_capture) {
      const XrTime wait_display = s->begun_display_time != 0 ? s->begun_display_time : fe->displayTime;
      s->capture.on_end_frame(eyes, s->quads_scratch, fe->displayTime, frame_id, s->wait_ns_for(wait_display));
    }
#if defined(_WIN32)
    // §VR-DUALGPU-WIN：layer 擷取時 runtime 不自己擷取，也就不會經 d3d_queue_lock 把 DXVK 累積的 D3D11 指令送出。
    // DXVK 沒有 Present 時會把好幾幀的指令累積成一次提交，layer 就看不到「這一幀兩眼都複製進 swapchain」、兩眼也會跨幀配對。
    // 這裡照 Linux 的 wineopenxr（xrReleaseSwapchainImage 時讓 DXVK 送完）在每幀結尾送出一次。
    else if (s->d3d11 && s->d3d_iop) s->d3d_iop->FlushRenderingCommands();
#endif

    const int64_t now = mono_ns();
    if (s->head_stat_ns == 0) {
      s->head_stat_ns = now;
    } else if (now - s->head_stat_ns >= 10000000000ll) {
      const viple_xr::head_stats_t hs = s->head_smoother.take_stats();
      logf("[VIPLE-VR-RT-HEAD] 10s: on=%d frames=%llu extrapMs p50/p95/max=%.1f/%.1f/%.1f over100=%llu sameSampleMax=%u offMm p95/max=%.2f/%.2f tauMs=%.1f reask=%llu",
        hs.on ? 1 : 0, (unsigned long long) hs.frames, hs.extrap_p50_ms, hs.extrap_p95_ms, hs.extrap_max_ms, (unsigned long long) hs.over100,
        (unsigned) hs.same_sample_max, hs.off_p95_mm, hs.off_max_mm, hs.tau_ms, (unsigned long long) hs.reask);
      s->head_stat_ns = now;
    }
    // 停頓診斷：這一幀比上一幀晚了多少，以及晚在哪一段（都以上一次 xrEndFrame 返回為零點，單位 ms；負值＝在那之前就呼叫了）。
    //   wait_in＝遊戲回來呼叫 xrWaitFrame（之前是遊戲自己的邏輯）、wait_out＝節拍放行、begin＝xrBeginFrame、
    //   acq＝這一幀第一次要 swapchain 影像（開始畫）、rel＝最後一次交回影像（畫完並送出）、end_in＝進 xrEndFrame、end＝xrEndFrame 自己花的
    if (s->ft_prev_end_in != 0 && s->frames_ended > 200) {
      const int64_t gap = end_in - s->ft_prev_end_in;
      const int64_t period = s->period_ns != 0 ? s->period_ns : (int64_t) (1e9 / inst->cfg.hz);
      if (gap > period * 16 / 10) {
        s->hitches++;
        if (gap > s->hitch_max_ns) s->hitch_max_ns = gap;
        const int64_t z = s->ft_prev_end_out;
        auto ms = [z](int64_t t) { return t ? (double) (t - z) / 1e6 : -1.0; };
        int wh = 0, wm = 0, ws = 0;
        long wms = 0;
        plat::wall_clock(&wh, &wm, &ws, &wms);
        logf("hitch #%llu frame=%llu at %02d:%02d:%02d.%03ld gap=%.1fms | wait_in=%.1f wait_out=%.1f begin=%.1f acq=%.1f rel=%.1f end_in=%.1f end=%.2f",
          (unsigned long long) s->hitches, (unsigned long long) s->frames_ended, wh, wm, ws, wms,
          (double) gap / 1e6, ms(s->ft_wait_in), ms(s->ft_wait_out), ms(s->ft_begin), ms(s->ft_acq_first), ms(s->ft_rel_last), ms(end_in), (double) (now - end_in) / 1e6);
      }
    }
    s->ft_prev_end_in = end_in;
    s->ft_prev_end_out = now;
    if (inst->cfg.stall_log) {
      g_wd_tid.store(plat::current_tid(), std::memory_order_relaxed);
      g_wd_frame.store(s->frames_ended, std::memory_order_relaxed);
      g_wd_last_end.store(now, std::memory_order_relaxed);
      g_wd_active.store(true, std::memory_order_relaxed);
      if (!g_wd_started.exchange(true)) std::thread(wd_loop).detach();
    }
    s->ft_acq_first = 0;
    if (s->frames_ended == 1) {
      for (uint32_t i = 0; i < fe->layerCount; i++) {
        const XrCompositionLayerBaseHeader *l = fe->layers[i];
        if (!l) continue;
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
          auto *p = (const XrCompositionLayerProjection *) l;
          if (p->viewCount && !p->views) continue;
          for (uint32_t v = 0; v < p->viewCount; v++) {
            auto *sc = (Swapchain *) p->views[v].subImage.swapchain;
            // §REVIEW-1215 R032：記錄用的 log 也不能解參考偽造／已銷毀的 swapchain handle
            if (sc && !swapchain_registered_locked(s, sc)) continue;
            const XrRect2Di &r = p->views[v].subImage.imageRect;
            logf("第一幀 layer%u projection view%u swapchain#%u rect=%d,%d %dx%d array=%u", i, v, sc ? sc->id : 999, r.offset.x, r.offset.y, r.extent.width, r.extent.height, p->views[v].subImage.imageArrayIndex);
          }
        } else if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
          auto *q = (const XrCompositionLayerQuad *) l;
          auto *sc = (Swapchain *) q->subImage.swapchain;
          auto *qsp = (Space *) q->space;
          if (sc && !swapchain_registered_locked(s, sc)) sc = nullptr;
          if (qsp && !space_registered_locked(s, qsp)) qsp = nullptr;
          logf("第一幀 layer%u quad swapchain#%u size=%.2fx%.2f pos=%.2f,%.2f,%.2f space=%d flags=0x%llx vis=%d", i, sc ? sc->id : 999, q->size.width, q->size.height,
            q->pose.position.x, q->pose.position.y, q->pose.position.z, qsp ? (int) qsp->type : -1, (unsigned long long) q->layerFlags, (int) q->eyeVisibility);
        } else {
          logf("第一幀 layer%u type=%d", i, (int) l->type);
        }
      }
      s->last_stat_ns = now;
    } else if (now - s->last_stat_ns >= 5000000000ll) {
      const double fps = (double) (s->frames_ended - s->last_stat_frames) * 1e9 / (double) (now - s->last_stat_ns);
      logf("frames=%llu fps=%.1f layers=%u %s hitch=%llu/%llu max=%.0fms early_stamps=%llu stamp_mismatch=%llu pace=%s ppm=%d period=%.3fms %s", (unsigned long long) s->frames_ended, fps, fe->layerCount,
        s->capture.stats().c_str(), (unsigned long long) (s->hitches - s->hitches_stat), (unsigned long long) s->hitches, (double) s->hitch_max_ns / 1e6,
        (unsigned long long) s->early_stamps, (unsigned long long) s->stamp_mismatch, s->pace_on ? "server" : "own", s->pace_ppm,
        (double) s->period_ns / 1e6, s->capture.wait_stats().c_str());
      s->hitches_stat = s->hitches;
      s->last_stat_ns = now;
      s->last_stat_frames = s->frames_ended;
    }
    s->ft_prev_end_out = mono_ns();  // 真正返回的時刻（上面印 log 的時間也算在這一幀裡）
    if (inst->cfg.stall_log) g_wd_last_end.store(s->ft_prev_end_out, std::memory_order_relaxed);
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- 動作

  constexpr char kProfileTouch[] = "/interaction_profiles/oculus/touch_controller";
  constexpr char kProfileSimple[] = "/interaction_profiles/khr/simple_controller";

  // 呼叫端持有 inst->m
  XrPath intern_locked(Instance *inst, const char *str) {
    for (size_t i = 0; i < inst->paths.size(); i++) {
      if (inst->paths[i] == str) return i + 1;
    }
    inst->paths.emplace_back(str);
    return inst->paths.size();
  }

  std::string path_str_locked(Instance *inst, XrPath p) {
    return p == 0 || p > inst->paths.size() ? std::string() : inst->paths[p - 1];
  }

  // "/user/hand/left/input/trigger/value" → 手與元件。沒寫元件（".../input/trigger"）時依動作型別挑。
  bool parse_binding(const std::string &path, XrActionType type, bool simple, int *hand, Comp *comp) {
    static const char kL[] = "/user/hand/left/", kR[] = "/user/hand/right/";
    std::string rest;
    if (path.compare(0, sizeof(kL) - 1, kL) == 0) {
      *hand = 0;
      rest = path.substr(sizeof(kL) - 1);
    } else if (path.compare(0, sizeof(kR) - 1, kR) == 0) {
      *hand = 1;
      rest = path.substr(sizeof(kR) - 1);
    } else {
      return false;
    }
    if (rest == "output/haptic") {
      *comp = C_HAPTIC;
      return type == XR_ACTION_TYPE_VIBRATION_OUTPUT;
    }
    if (rest.compare(0, 6, "input/") != 0) return false;
    rest = rest.substr(6);
    std::string id = rest, sub;
    const auto slash = rest.find('/');
    if (slash != std::string::npos) {
      id = rest.substr(0, slash);
      sub = rest.substr(slash + 1);
    }
    Comp c = C_NONE;
    if (id == "grip" || id == "grip_surface" || id == "palm_ext") c = C_GRIP_POSE;
    else if (id == "aim") c = C_AIM_POSE;
    else if (simple) {
      if (id == "select") c = C_TRIGGER_VALUE;
      else if (id == "menu") c = C_MENU_CLICK;
    } else if (id == "trigger") c = sub == "touch" ? C_TRIGGER_TOUCH : C_TRIGGER_VALUE;
    else if (id == "squeeze") c = C_SQUEEZE_VALUE;
    else if (id == "thumbstick") {
      if (sub == "x") c = C_STICK_X;
      else if (sub == "y") c = C_STICK_Y;
      else if (sub == "click") c = C_STICK_CLICK;
      else if (sub == "touch") c = C_STICK_TOUCH;
      else c = type == XR_ACTION_TYPE_VECTOR2F_INPUT ? C_STICK : C_STICK_CLICK;
    } else if (id == "a" || id == "x") c = sub == "touch" ? C_A_TOUCH : C_A_CLICK;
    else if (id == "b" || id == "y") c = sub == "touch" ? C_B_TOUCH : C_B_CLICK;
    else if (id == "menu") c = C_MENU_CLICK;
    else if (id == "system") c = C_SYSTEM_CLICK;
    else if (id == "thumbrest") c = C_THUMBREST_TOUCH;
    if (c == C_NONE) return false;
    const bool pose = c == C_GRIP_POSE || c == C_AIM_POSE;
    if (pose != (type == XR_ACTION_TYPE_POSE_INPUT)) return false;
    if (type == XR_ACTION_TYPE_VIBRATION_OUTPUT) return false;
    if ((c == C_STICK) != (type == XR_ACTION_TYPE_VECTOR2F_INPUT)) return false;
    *comp = c;
    return true;
  }

  bool comp_is_analog(Comp c) {
    return c == C_TRIGGER_VALUE || c == C_SQUEEZE_VALUE || c == C_STICK_X || c == C_STICK_Y;
  }

  // 來源目前的值。布林來源回 0／1；二維來源寫進 x、y。
  void source_value(const viple_xr::TrackInput &in, Comp c, float *x, float *y) {
    using namespace viple_xr;
    *x = *y = 0;
    switch (c) {
      case C_TRIGGER_VALUE:
        *x = std::max((float) in.trigger / 65535.0f, (in.buttons & kBtnTrigger) ? 1.0f : 0.0f);
        break;
      case C_SQUEEZE_VALUE:
        *x = std::max((float) in.grip / 65535.0f, (in.buttons & kBtnGrip) ? 1.0f : 0.0f);
        break;
      case C_TRIGGER_TOUCH:
        *x = ((in.touches & kBtnTrigger) || in.trigger > 0) ? 1.0f : 0.0f;
        break;
      case C_STICK:
        *x = std::clamp((float) in.stick_x / 32767.0f, -1.0f, 1.0f);
        *y = std::clamp((float) in.stick_y / 32767.0f, -1.0f, 1.0f);
        break;
      case C_STICK_X:
        *x = std::clamp((float) in.stick_x / 32767.0f, -1.0f, 1.0f);
        break;
      case C_STICK_Y:
        *x = std::clamp((float) in.stick_y / 32767.0f, -1.0f, 1.0f);
        break;
      case C_STICK_CLICK:
        *x = (in.buttons & kBtnThumbstick) ? 1.0f : 0.0f;
        break;
      case C_STICK_TOUCH:
        *x = ((in.touches | in.buttons) & kBtnThumbstick) ? 1.0f : 0.0f;
        break;
      case C_A_CLICK:
        *x = (in.buttons & kBtnA) ? 1.0f : 0.0f;
        break;
      case C_A_TOUCH:
        *x = ((in.touches | in.buttons) & kBtnA) ? 1.0f : 0.0f;
        break;
      case C_B_CLICK:
        *x = (in.buttons & kBtnB) ? 1.0f : 0.0f;
        break;
      case C_B_TOUCH:
        *x = ((in.touches | in.buttons) & kBtnB) ? 1.0f : 0.0f;
        break;
      case C_MENU_CLICK:
        *x = (in.buttons & kBtnMenu) ? 1.0f : 0.0f;
        break;
      case C_SYSTEM_CLICK:
        *x = (in.buttons & kBtnSystem) ? 1.0f : 0.0f;
        break;
      case C_THUMBREST_TOUCH:
        *x = (in.touches & kBtnThumbrest) ? 1.0f : 0.0f;
        break;
      default:
        break;
    }
  }

  // 類比值轉布林的門檻，帶遲滯（按下 ≥ 0.55、放開 < 0.45），值在門檻附近抖動時不會連發
  constexpr float kPressOn = 0.55f, kPressOff = 0.45f;

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo *ci, XrActionSet *out) {
    CHECK_INSTANCE(instance);
    if (!ci || !out) return XR_ERROR_VALIDATION_FAILURE;
    auto *as = new ActionSet();
    as->inst = inst;
    as->name = ci->actionSetName;
    std::lock_guard lk(inst->m);
    inst->sets.push_back(as);
    *out = (XrActionSet) as;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroyActionSet(XrActionSet set) {
    // §REVIEW-1215 R032：不修——物件照舊留到 xrDestroyInstance；改成真的 delete 之後，銷毀後還拿同一個 handle 來用的遊戲會從照常運作變成 HANDLE_INVALID
    return set ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;  // 物件留到 xrDestroyInstance
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateAction(XrActionSet set, const XrActionCreateInfo *ci, XrAction *out) {
    auto *as = (ActionSet *) set;
    if (!as) return XR_ERROR_HANDLE_INVALID;
    if (!ci || !out) return XR_ERROR_VALIDATION_FAILURE;
    if (!g_instance) return XR_ERROR_HANDLE_INVALID;
    Instance *inst = g_instance;
    std::lock_guard lk(inst->m);
    if (!actionset_registered_locked(inst, as)) return XR_ERROR_HANDLE_INVALID;
    if (as->attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    auto *a = new Action();
    a->set = as;
    a->type = ci->actionType;
    a->name = ci->actionName;
    inst->actions.push_back(a);
    *out = (XrAction) a;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroyAction(XrAction action) {
    return action ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032：不修——同 xrDestroyActionSet，物件留到 xrDestroyInstance
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrSuggestInteractionProfileBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding *sb) {
    CHECK_INSTANCE(instance);
    if (!sb) return XR_ERROR_VALIDATION_FAILURE;
    if (sb->countSuggestedBindings && !sb->suggestedBindings) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    if (inst->session && inst->session->attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    // 同一個設定檔再建議一次＝取代上一次的
    for (Action *a : inst->actions) {
      std::erase_if(a->suggested, [&](const Action::Suggested &x) {
        return x.profile == sb->interactionProfile;
      });
    }
    for (uint32_t i = 0; i < sb->countSuggestedBindings; i++) {
      auto *a = (Action *) sb->suggestedBindings[i].action;
      if (!a) continue;
      if (!action_registered_locked(inst, a)) return XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032：驗證 action handle
      a->suggested.push_back({sb->interactionProfile, sb->suggestedBindings[i].binding});
    }
    logf("xrSuggestInteractionProfileBindings %s：%u 筆", path_str_locked(inst, sb->interactionProfile).c_str(), sb->countSuggestedBindings);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo *ai) {
    CHECK_SESSION(session);
    if (!ai) return XR_ERROR_VALIDATION_FAILURE;
    if (ai->countActionSets && !ai->actionSets) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    if (s->attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    // §REVIEW-1215 R032：先驗證所有 action set handle 屬於這個 instance，再改 attached 狀態
    for (uint32_t i = 0; i < ai->countActionSets; i++) {
      auto *as = (ActionSet *) ai->actionSets[i];
      if (as && !actionset_registered_locked(inst, as)) return XR_ERROR_HANDLE_INVALID;
    }
    s->attached = true;
    // 選設定檔：程式有建議 touch 就用 touch，否則退到 simple；兩個都沒有＝這個程式用不到我們的手把
    const XrPath touch = intern_locked(inst, kProfileTouch), simple = intern_locked(inst, kProfileSimple);
    bool has_touch = false, has_simple = false;
    for (ActionSet *as : inst->sets) as->attached = false;  // 上一個 session 留下的（xrizer 會重開 session 再 attach 一次）
    for (uint32_t i = 0; i < ai->countActionSets; i++) {
      auto *as = (ActionSet *) ai->actionSets[i];
      if (!as) continue;
      as->attached = true;
      for (Action *a : inst->actions) {
        if (a->set != as) continue;
        for (const auto &sg : a->suggested) {
          has_touch = has_touch || sg.profile == touch;
          has_simple = has_simple || sg.profile == simple;
        }
      }
    }
    s->profile = has_touch ? touch : has_simple ? simple : XR_NULL_PATH;
    uint32_t bound = 0, rejected = 0;
    for (Action *a : inst->actions) {
      a->sources.clear();
      for (ActionState &st : a->st) st = {};
      if (!a->set->attached || s->profile == XR_NULL_PATH) continue;
      for (const auto &sg : a->suggested) {
        if (sg.profile != s->profile) continue;
        Source src {};
        src.path = sg.binding;
        if (parse_binding(path_str_locked(inst, sg.binding), a->type, s->profile == simple, &src.hand, &src.comp)) {
          a->sources.push_back(src);
          bound++;
        } else {
          rejected++;
          logf("綁定沒有對應：action='%s' type=%d path=%s", a->name.c_str(), (int) a->type, path_str_locked(inst, sg.binding).c_str());
        }
      }
    }
    logf("xrAttachSessionActionSets sets=%u profile=%s 綁定=%u 沒對應=%u", ai->countActionSets, s->profile ? path_str_locked(inst, s->profile).c_str() : "(none)", bound, rejected);
    return XR_SUCCESS;
  }

  int subaction_slot_locked(Instance *inst, XrPath p) {
    if (p == XR_NULL_PATH) return 2;
    const std::string str = path_str_locked(inst, p);
    return str == "/user/hand/left" ? 0 : str == "/user/hand/right" ? 1 : -1;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetCurrentInteractionProfile(XrSession session, XrPath top, XrInteractionProfileState *st) {
    CHECK_SESSION(session);
    if (!st) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    if (!s->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    const int slot = subaction_slot_locked(inst, top);
    st->interactionProfile = slot == 0 || slot == 1 ? s->reported_profile[slot] : XR_NULL_PATH;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrSyncActions(XrSession session, const XrActionsSyncInfo *si) {
    CHECK_SESSION(session);
    if (!si) return XR_ERROR_VALIDATION_FAILURE;
    if (si->countActiveActionSets && !si->activeActionSets) return XR_ERROR_VALIDATION_FAILURE;
    const Track trk = read_track();
    const XrTime now = mono_ns();
    std::lock_guard lk(inst->m);
    if (!s->attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    s->syncs++;
    // 手把接上或離線：目前的互動設定檔跟著變，並通知程式（xrizer 收到這個事件才會重新查手把）
    bool profile_changed = false;
    for (int h = 0; h < 2; h++) {
      s->hand_active[h] = trk.hand[h];
      const XrPath want = trk.hand[h] ? s->profile : XR_NULL_PATH;
      if (want != s->reported_profile[h]) {
        s->reported_profile[h] = want;
        profile_changed = true;
        logf("手把 %s：%s", h ? "右" : "左", want ? path_str_locked(inst, want).c_str() : "離線");
      }
    }
    if (profile_changed) {
      XrEventDataBuffer buf {XR_TYPE_EVENT_DATA_BUFFER};
      auto *ev = (XrEventDataInteractionProfileChanged *) &buf;
      ev->type = XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED;
      ev->next = nullptr;
      ev->session = (XrSession) s;
      inst->events.push_back(buf);
    }
    for (Action *a : inst->actions) {
      if (!a->set->attached) continue;
      bool set_active = false;
      for (uint32_t i = 0; si && i < si->countActiveActionSets; i++) set_active = set_active || (ActionSet *) si->activeActionSets[i].actionSet == a->set;
      for (int slot = 0; slot < 3; slot++) {
        ActionState &st = a->st[slot];
        const ActionState prev = st;
        bool active = false, b = false;
        float v[2] {0, 0};
        float best = -1;
        for (const Source &src : a->sources) {
          if (!set_active || (slot != 2 && src.hand != slot) || !trk.hand[src.hand]) continue;
          active = true;
          if (a->type == XR_ACTION_TYPE_POSE_INPUT || a->type == XR_ACTION_TYPE_VIBRATION_OUTPUT) continue;
          float x, y;
          source_value(trk.s.input[src.hand], src.comp, &x, &y);
          if (a->type == XR_ACTION_TYPE_BOOLEAN_INPUT) {
            // 類比來源用門檻轉布林（遲滯看這個 slot 上一次的結果）；布林來源直接用
            b = b || (comp_is_analog(src.comp) ? x >= (prev.b ? kPressOff : kPressOn) : x > 0.5f);
          } else {
            // 多個來源：取幅度最大的那個
            const float mag = a->type == XR_ACTION_TYPE_VECTOR2F_INPUT ? x * x + y * y : std::fabs(x);
            if (mag > best) {
              best = mag;
              v[0] = x;
              v[1] = y;
            }
          }
        }
        st.active = active;
        st.b = active && b;
        st.v[0] = active ? v[0] : 0;
        st.v[1] = active ? v[1] : 0;
        st.changed = prev.active && active && (st.b != prev.b || st.v[0] != prev.v[0] || st.v[1] != prev.v[1]);
        if (st.changed) st.last_change = now;
        if (!active) st.last_change = 0;
      }
    }
    if (inst->cfg.input_log && now - s->last_input_log_ns >= 1000000000ll) {
      s->last_input_log_ns = now;
      for (int h = 0; h < 2; h++) {
        const auto &p = trk.s.pose[1 + h];
        const auto &in = trk.s.input[h];
        logf("input %s active=%d pos=%.3f,%.3f,%.3f rot=%.3f,%.3f,%.3f,%.3f lin=%.3f,%.3f,%.3f btn=0x%x touch=0x%x trig=%u grip=%u stick=%d,%d age_ms=%.1f", h ? "R" : "L",
          (int) trk.hand[h], p.pos[0], p.pos[1], p.pos[2], p.rot[0], p.rot[1], p.rot[2], p.rot[3], p.lin_vel[0], p.lin_vel[1], p.lin_vel[2], in.buttons, in.touches, in.trigger,
          in.grip, in.stick_x, in.stick_y, trk.ok ? (double) (now - trk.s.arrival_ns) * 1e-6 : -1.0);
      }
    }
    return XR_SUCCESS;
  }

#define ACTION_STATE_PROLOGUE(want_type) \
  CHECK_SESSION(session); \
  if (!gi) return XR_ERROR_VALIDATION_FAILURE; \
  auto *a = (Action *) gi->action; \
  if (!a) return XR_ERROR_HANDLE_INVALID; \
  std::lock_guard lk(inst->m); \
  if (!action_registered_locked(inst, a)) return XR_ERROR_HANDLE_INVALID; \
  if (a->type != (want_type)) return XR_ERROR_ACTION_TYPE_MISMATCH; \
  const int slot = subaction_slot_locked(inst, gi->subactionPath); \
  if (slot < 0) return XR_ERROR_PATH_UNSUPPORTED; \
  const ActionState &as = a->st[slot]

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStateBoolean(XrSession session, const XrActionStateGetInfo *gi, XrActionStateBoolean *st) {
    if (!st) return XR_ERROR_VALIDATION_FAILURE;
    ACTION_STATE_PROLOGUE(XR_ACTION_TYPE_BOOLEAN_INPUT);
    st->currentState = as.b ? XR_TRUE : XR_FALSE;
    st->changedSinceLastSync = as.changed ? XR_TRUE : XR_FALSE;
    st->lastChangeTime = as.last_change;
    st->isActive = as.active ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStateFloat(XrSession session, const XrActionStateGetInfo *gi, XrActionStateFloat *st) {
    if (!st) return XR_ERROR_VALIDATION_FAILURE;
    ACTION_STATE_PROLOGUE(XR_ACTION_TYPE_FLOAT_INPUT);
    st->currentState = as.v[0];
    st->changedSinceLastSync = as.changed ? XR_TRUE : XR_FALSE;
    st->lastChangeTime = as.last_change;
    st->isActive = as.active ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo *gi, XrActionStateVector2f *st) {
    if (!st) return XR_ERROR_VALIDATION_FAILURE;
    ACTION_STATE_PROLOGUE(XR_ACTION_TYPE_VECTOR2F_INPUT);
    st->currentState = {as.v[0], as.v[1]};
    st->changedSinceLastSync = as.changed ? XR_TRUE : XR_FALSE;
    st->lastChangeTime = as.last_change;
    st->isActive = as.active ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStatePose(XrSession session, const XrActionStateGetInfo *gi, XrActionStatePose *st) {
    if (!st) return XR_ERROR_VALIDATION_FAILURE;
    ACTION_STATE_PROLOGUE(XR_ACTION_TYPE_POSE_INPUT);
    st->isActive = as.active ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
  }
#undef ACTION_STATE_PROLOGUE

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateBoundSourcesForAction(XrSession session, const XrBoundSourcesForActionEnumerateInfo *ei, uint32_t cap, uint32_t *count, XrPath *out) {
    CHECK_SESSION(session);
    auto *a = ei ? (Action *) ei->action : nullptr;
    if (!a || !count) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard lk(inst->m);
    if (!action_registered_locked(inst, a)) return XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032
    std::vector<XrPath> paths;
    for (const Source &src : a->sources) paths.push_back(src.path);
    *count = (uint32_t) paths.size();
    if (cap == 0) return XR_SUCCESS;
    if (cap < paths.size() || !out) return XR_ERROR_SIZE_INSUFFICIENT;
    for (size_t i = 0; i < paths.size(); i++) out[i] = paths[i];
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetInputSourceLocalizedName(XrSession session, const XrInputSourceLocalizedNameGetInfo *gi, uint32_t cap, uint32_t *count, char *buf) {
    CHECK_SESSION(session);
    std::string name;
    {
      std::lock_guard lk(inst->m);
      const std::string p = gi ? path_str_locked(inst, gi->sourcePath) : std::string();
      const bool left = p.find("/user/hand/left") == 0;
      const auto in = p.find("/input/");
      const std::string comp = in != std::string::npos ? p.substr(in + 7) : p.find("/output/") != std::string::npos ? "haptic" : "";
      if (gi && (gi->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT)) name += left ? "Left Hand" : "Right Hand";
      if (gi && (gi->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_INTERACTION_PROFILE_BIT)) name += std::string(name.empty() ? "" : " ") + "Touch Controller";
      if (gi && (gi->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT)) name += std::string(name.empty() ? "" : " ") + comp;
    }
    return two_call_str(cap, count, buf, name.c_str());
  }

  XrResult haptic_out(XrSession session, const XrHapticActionInfo *hi, uint32_t duration_us, float frequency, float amplitude) {
    CHECK_SESSION(session);
    auto *a = hi ? (Action *) hi->action : nullptr;
    if (!a) return XR_ERROR_HANDLE_INVALID;
    std::lock_guard lk(inst->m);
    if (!action_registered_locked(inst, a)) return XR_ERROR_HANDLE_INVALID;  // §REVIEW-1215 R032
    if (a->type != XR_ACTION_TYPE_VIBRATION_OUTPUT) return XR_ERROR_ACTION_TYPE_MISMATCH;
    const int slot = subaction_slot_locked(inst, hi->subactionPath);
    if (slot < 0) return XR_ERROR_PATH_UNSUPPORTED;
    bool sent[2] {false, false};
    for (const Source &src : a->sources) {
      if (src.comp != C_HAPTIC || (slot != 2 && src.hand != slot) || sent[src.hand] || !s->hand_active[src.hand]) continue;
      sent[src.hand] = true;
      push_haptic(1 + (uint32_t) src.hand, duration_us, frequency, amplitude);
      if (++s->haptics == 1 || (s->haptics % 256) == 0) logf("haptic n=%llu hand=%d us=%u hz=%.0f amp=%.2f", (unsigned long long) s->haptics, src.hand, duration_us, frequency, amplitude);
    }
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrApplyHapticFeedback(XrSession session, const XrHapticActionInfo *hi, const XrHapticBaseHeader *hb) {
    if (!hb || hb->type != XR_TYPE_HAPTIC_VIBRATION) return XR_ERROR_VALIDATION_FAILURE;
    auto *v = (const XrHapticVibration *) hb;
    // XR_MIN_HAPTIC_DURATION（-1）＝裝置能做的最短一下：給 10 ms
    const int64_t ns = v->duration < 0 ? 10000000ll : std::min<int64_t>(v->duration, 2000000000ll);
    return haptic_out(session, hi, (uint32_t) (ns / 1000), v->frequency > 0 ? v->frequency : 0.0f, std::clamp(v->amplitude, 0.0f, 1.0f));
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrStopHapticFeedback(XrSession session, const XrHapticActionInfo *hi) {
    return haptic_out(session, hi, 0, 0, 0);
  }

  // ---------------------------------------------------------------- 分派

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetInstanceProcAddr(XrInstance instance, const char *name, PFN_xrVoidFunction *fn);

  struct Entry {
    const char *name;
    PFN_xrVoidFunction fn;
  };

#define E(n) {#n, (PFN_xrVoidFunction) rt_##n}
  const Entry kTable[] = {
    E(xrGetInstanceProcAddr), E(xrEnumerateInstanceExtensionProperties), E(xrCreateInstance), E(xrDestroyInstance), E(xrGetInstanceProperties),
    E(xrPollEvent), E(xrResultToString), E(xrStructureTypeToString), E(xrGetSystem), E(xrGetSystemProperties), E(xrEnumerateEnvironmentBlendModes),
    E(xrStringToPath), E(xrPathToString), E(xrEnumerateViewConfigurations), E(xrGetViewConfigurationProperties), E(xrEnumerateViewConfigurationViews),
    E(xrGetVulkanInstanceExtensionsKHR), E(xrGetVulkanDeviceExtensionsKHR), E(xrGetVulkanGraphicsDeviceKHR), E(xrGetVulkanGraphicsRequirementsKHR),
#if defined(_WIN32)
    E(xrConvertWin32PerformanceCounterToTimeKHR), E(xrConvertTimeToWin32PerformanceCounterKHR), E(xrGetD3D11GraphicsRequirementsKHR),
    E(xrGetD3D12GraphicsRequirementsKHR),
#else
    E(xrConvertTimespecTimeToTimeKHR), E(xrConvertTimeToTimespecTimeKHR),
#endif
    E(xrCreateSession), E(xrDestroySession), E(xrBeginSession), E(xrEndSession), E(xrRequestExitSession),
    E(xrEnumerateReferenceSpaces), E(xrCreateReferenceSpace), E(xrGetReferenceSpaceBoundsRect), E(xrCreateActionSpace), E(xrDestroySpace), E(xrLocateSpace), E(xrLocateViews),
    E(xrEnumerateSwapchainFormats), E(xrCreateSwapchain), E(xrDestroySwapchain), E(xrEnumerateSwapchainImages),
    E(xrAcquireSwapchainImage), E(xrWaitSwapchainImage), E(xrReleaseSwapchainImage),
    E(xrWaitFrame), E(xrBeginFrame), E(xrEndFrame),
    E(xrCreateActionSet), E(xrDestroyActionSet), E(xrCreateAction), E(xrDestroyAction), E(xrSuggestInteractionProfileBindings), E(xrAttachSessionActionSets),
    E(xrGetCurrentInteractionProfile), E(xrGetActionStateBoolean), E(xrGetActionStateFloat), E(xrGetActionStateVector2f), E(xrGetActionStatePose), E(xrSyncActions),
    E(xrEnumerateBoundSourcesForAction), E(xrGetInputSourceLocalizedName), E(xrApplyHapticFeedback), E(xrStopHapticFeedback),
  };
#undef E

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetInstanceProcAddr(XrInstance, const char *name, PFN_xrVoidFunction *fn) {
    if (!name || !fn) return XR_ERROR_VALIDATION_FAILURE;  // §REVIEW-1215 R032：原本 nullptr 會進 strcmp／*fn 直接崩潰
    for (const Entry &e : kTable) {
      if (!strcmp(e.name, name)) {
        *fn = e.fn;
        return XR_SUCCESS;
      }
    }
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
  }

}  // namespace

// §VR-IPC：同一個行程裡的雙卡 layer 查這一場的參數（../common/viple_vr_ipc.h 的 LayerInfo、find_runtime_entry()）。
// 回傳的指標整個行程都有效；內容在 xrCreateInstance／xrGetSystem／xrCreateSession 時更新。還沒有 instance 時 struct_size 為 0。
extern "C" VIPLE_XR_EXPORT const viple_vr_ipc::LayerInfo *viple_vr_layer_info(void) {
  // §REVIEW-1215 R032：回傳目前已公布（不可變）的快照；還沒發布過時回空的靜態物件（struct_size=0）。
  const viple_vr_ipc::LayerInfo *p = g_layer_info_pub.load(std::memory_order_acquire);
  return p ? p : &g_layer_info_empty;
}

// layer 回報分眼成立與否（viple_vr_ipc::LayerState）。要在 xrCreateSession 之前回報才影響這一場的 layer_capture；
// 之後的回報只記 log（中途退回單卡要等 layer 端的 DUAL_DEGRADED 流程，見 docs/specs/linux_vr_backend_v2.md §3.6）。
extern "C" VIPLE_XR_EXPORT void viple_vr_layer_report(uint32_t state, const char *reason) {
  g_layer_state.store(state, std::memory_order_release);
  logf("layer report state=%u reason=%s", state, reason ? reason : "");
}

// §DUAL-SWAP-EYES：layer 送擷取標籤之前問這一場有沒有對調（值是 vswap::decision_e）。
// xrCreateSession 決定好才會是 on／off；還沒場次時 unknown，layer 那邊照 decide 不會對調。
extern "C" VIPLE_XR_EXPORT uint32_t viple_vr_swap_eyes_state(void) {
  return g_swap_eyes_state.load(std::memory_order_acquire);
}

// §ASYM-VRS-GAZE：雙卡 layer 每幀來問一次 B 那隻眼的視線 NDC 中心（x 右正、y 下正）。
// 回傳 1＝有效（*arrival_ns 是主機收到的時刻）；0＝沒有資料、旗標無效或視角不合法，layer 照失效狀態機處理。
extern "C" VIPLE_XR_EXPORT uint32_t viple_vr_gaze_ndc(float *x, float *y, int64_t *arrival_ns) {
  return gaze_ndc(x, y, arrival_ns) ? 1u : 0u;
}

extern "C" VIPLE_XR_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo *li, XrNegotiateRuntimeRequest *rr) {
  if (!li || !rr || li->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO || rr->structType != XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  if (li->minInterfaceVersion > XR_CURRENT_LOADER_RUNTIME_VERSION || li->maxInterfaceVersion < XR_CURRENT_LOADER_RUNTIME_VERSION) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  rr->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
  rr->runtimeApiVersion = XR_CURRENT_API_VERSION;
  rr->getInstanceProcAddr = rt_xrGetInstanceProcAddr;
  // Windows：loader 之後會 FreeLibrary 我們；detached 執行緒還在，釘住不卸載（Linux 是連結參數 -z nodelete）
  viple_xr::plat::pin_module((const void *) &xrNegotiateLoaderRuntimeInterface);
  return XR_SUCCESS;
}
