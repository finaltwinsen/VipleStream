// §LINUX-VR libviple_openxr.so —— 只給「Proton 裡的 UEVR」用的最小 OpenXR runtime（docs/specs/linux_vr_backend_v2.md §3）。
//
// 它不是合成器：不開視窗、不碰顯示器。做四件事——
//   1. 幀時序（xrWaitFrame 依協商的更新率放行）
//   2. 姿態（xrLocateViews／xrLocateSpace；目前是固定姿態，之後讀 server 寫進共享記憶體的 0x5506）
//   3. 視圖大小（遊戲照這個尺寸算圖）
//   4. swapchain：在遊戲的 VkDevice 上建影像交給遊戲畫；xrEndFrame 收下之後不顯示
//      （下一步在 xrReleaseSwapchainImage 把它複製到可匯出的擷取環，交給 viplestream-server 編碼）
//
// 呼叫面只涵蓋 UEVR 經 wineopenxr 實際用到的函式（2026-11-29 用 Monado 當對照錄到的清單，共 37 個＋會查但沒呼叫的 24 個）。
// wineopenxr 把遊戲的 XR_KHR_D3D11_enable 換成 XR_KHR_vulkan_enable，並強制要求 XR_KHR_convert_timespec_time。
//
// 設定檔（選用）：$XDG_RUNTIME_DIR/viple-vr/runtime.conf，每行 key=value：
//   width、height（每眼像素）、hz、fov_deg（水平＝垂直的全視角）、ipd_mm、gpu_index、yaw_deg（測試用：頭部左右擺動的幅度）

#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_TIMESPEC
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_reflection.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>

#include "viple_xr_capture.h"

namespace {

  // ---------------------------------------------------------------- 基礎

  void logf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[VIPLE-XR-RT] %s\n", buf);
    fflush(stderr);
  }

  int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000ll + ts.tv_nsec;
  }

  void sleep_until_ns(int64_t t) {
    timespec ts {(time_t) (t / 1000000000ll), (long) (t % 1000000000ll)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
  }

  struct Config {
    uint32_t width = 1920, height = 1920;
    double hz = 90.0;
    double fov_deg = 100.0;
    double ipd_mm = 64.0;
    uint32_t gpu_index = 0;
    double yaw_deg = 0.0;
  };

  Config load_config() {
    Config c;
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    std::string path = std::string(xdg ? xdg : "/tmp") + "/viple-vr/runtime.conf";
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
    }
    fclose(f);
    return c;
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
  };

  struct Swapchain {
    Session *session;
    XrSwapchainCreateInfo ci;
    VkImage images[kSwapchainImages] {};
    VkDeviceMemory mems[kSwapchainImages] {};
    uint32_t next = 0;
    std::deque<uint32_t> acquired;
    int last_released = -1;
    uint64_t releases = 0;
    uint32_t id = 0;  // 建立順序
  };

  struct Space {
    Session *session;
    bool is_action = false;
    XrReferenceSpaceType type = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XrPosef offset = kIdentity;
  };

  struct ActionSet {
    Instance *inst;
  };

  struct Action {
    ActionSet *set;
    XrActionType type;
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
    int64_t start_ns = 0;
    uint64_t frames_waited = 0, frames_ended = 0;
    // §VR-FRUC-SRV（Linux）：最近一次 xrLocateViews 給遊戲的頭部姿態。xrEndFrame 用同一個 displayTime 對到它，
    // 蓋章的就是遊戲這一幀真的拿去算圖的那顆，不是 EndFrame 當下又讀到的新姿態。
    bool located = false;
    XrTime located_time = 0;
    XrPosef located_head = kIdentity;
    uint32_t located_sample = 0;
    int64_t last_stat_ns = 0;
    uint64_t last_stat_frames = 0;
    uint32_t swapchain_count = 0;
    std::vector<Swapchain *> swapchains;
    viple_xr::Capture capture;
  };

  Instance *g_instance = nullptr;  // 同一個行程一次只有一個

#define CHECK_INSTANCE(h) \
  Instance *inst = (Instance *) (h); \
  if (!inst || inst != g_instance) return XR_ERROR_HANDLE_INVALID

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

  // 跟 server linux_vr_pose.cpp 的 RawHead／Stamp 同一份版面。帕魯那份 shm 是轉過軸的，這裡不讀。
  constexpr uint32_t kRawMagic = 0x31484F56u;
  constexpr uint32_t kStampMagic = 0x31534F56u;

  struct RawHead {
    uint32_t magic;
    uint32_t seq;
    float pos[3];
    float rot[4];
    uint32_t sample_id;
    uint32_t pad;
  };
  struct PoseStamp {
    uint32_t magic;
    uint32_t seq;
    uint32_t sample_id;
    uint32_t pad;
    uint64_t tick;
    float pos[3];
    float rot[4];
  };

  RawHead *raw_head() {
    static RawHead *mapped = nullptr;
    static int failed = 0;
    if (mapped || failed) return mapped;
    int fd = ::open("/dev/shm/viple-openxr-head", O_RDONLY);
    if (fd < 0) {
      return nullptr;
    }
    void *p = ::mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) {
      failed = 1;
      return nullptr;
    }
    mapped = (RawHead *) p;
    return mapped;
  }

  uint32_t g_head_sample = 0;

  bool read_raw_head(float pos[3], float rot[4]) {
    RawHead *raw = raw_head();
    if (!raw) return false;
    for (int n = 0; n < 4; n++) {
      uint32_t s1 = __atomic_load_n(&raw->seq, __ATOMIC_ACQUIRE);
      if (s1 & 1u) continue;
      uint32_t magic = raw->magic;
      float p[3], r[4];
      std::memcpy(p, raw->pos, sizeof(p));
      std::memcpy(r, raw->rot, sizeof(r));
      uint32_t sid = raw->sample_id;
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint32_t s2 = __atomic_load_n(&raw->seq, __ATOMIC_ACQUIRE);
      if (s1 != s2 || magic != kRawMagic) continue;
      if (!std::isfinite(r[0]) || !std::isfinite(r[1]) || !std::isfinite(r[2]) || !std::isfinite(r[3])) return false;
      std::memcpy(pos, p, sizeof(p));
      std::memcpy(rot, r, sizeof(r));
      g_head_sample = sid;
      return true;
    }
    return false;
  }

  void publish_stamp(uint64_t tick, const XrPosef &pose, uint32_t sample_id) {
    static PoseStamp *mapped = nullptr;
    static int failed = 0;
    if (!mapped && !failed) {
      int fd = ::open("/dev/shm/viple-openxr-stamp", O_RDWR | O_CREAT, 0600);
      if (fd < 0) {
        failed = 1;
        return;
      }
      if (ftruncate(fd, 4096) != 0) {
        ::close(fd);
        failed = 1;
        return;
      }
      void *p = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      ::close(fd);
      if (p == MAP_FAILED) {
        failed = 1;
        return;
      }
      mapped = (PoseStamp *) p;
    }
    if (!mapped) return;
    __atomic_fetch_add(&mapped->seq, 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    mapped->magic = kStampMagic;
    mapped->sample_id = sample_id;
    mapped->pad = 0;
    mapped->tick = tick;
    mapped->pos[0] = pose.position.x;
    mapped->pos[1] = pose.position.y;
    mapped->pos[2] = pose.position.z;
    mapped->rot[0] = pose.orientation.x;
    mapped->rot[1] = pose.orientation.y;
    mapped->rot[2] = pose.orientation.z;
    mapped->rot[3] = pose.orientation.w;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_fetch_add(&mapped->seq, 1u, __ATOMIC_RELEASE);
  }

  // 頭部在世界座標的姿態。世界＝STAGE（地板在 y=0）。
  // 有 client 回送的原始 OpenXR 姿態就用它（跟 server 扣的是同一顆四元數）；沒有才用 yaw_deg 的測試擺動。
  XrPosef head_world(Session *s, XrTime t) {
    XrPosef p = kIdentity;
    float pos[3], rot[4];
    if (read_raw_head(pos, rot)) {
      p.position = {pos[0], pos[1], pos[2]};
      p.orientation = {rot[0], rot[1], rot[2], rot[3]};
      return p;
    }
    p.position = {0, kHeadHeight, 0};
    const double amp = s->inst->cfg.yaw_deg * M_PI / 180.0;
    if (amp > 0) {
      const double yaw = amp * std::sin((double) (t - s->start_ns) * 1e-9 * 2.0 * M_PI / 4.0);  // 4 秒一個來回
      p.orientation = {0, (float) std::sin(yaw / 2), 0, (float) std::cos(yaw / 2)};
    }
    g_head_sample = 0;
    return p;
  }

  XrPosef space_world(Space *sp, XrTime t) {
    XrPosef base = kIdentity;
    switch (sp->type) {
      case XR_REFERENCE_SPACE_TYPE_VIEW:
        base = head_world(sp->session, t);
        break;
      case XR_REFERENCE_SPACE_TYPE_LOCAL:
        base.position = {0, kHeadHeight, 0};
        break;
      default:  // STAGE、LOCAL_FLOOR
        break;
    }
    return pmul(base, sp->offset);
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

  const char *const kExtensions[] = {"XR_KHR_vulkan_enable", "XR_KHR_convert_timespec_time"};
  const uint32_t kExtensionVersions[] = {8, 1};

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
    auto *inst = new Instance();
    inst->cfg = load_config();
    g_instance = inst;
    *out = (XrInstance) inst;
    logf("xrCreateInstance app='%s' api=%u.%u ext=%u  eye=%ux%u hz=%.1f fov=%.0f ipd=%.1fmm gpu=%u pid=%d",
      ci->applicationInfo.applicationName, (unsigned) XR_VERSION_MAJOR(ci->applicationInfo.apiVersion), (unsigned) XR_VERSION_MINOR(ci->applicationInfo.apiVersion),
      ci->enabledExtensionCount, inst->cfg.width, inst->cfg.height, inst->cfg.hz, inst->cfg.fov_deg, inst->cfg.ipd_mm, inst->cfg.gpu_index, (int) getpid());
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySession(XrSession session);

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroyInstance(XrInstance instance) {
    CHECK_INSTANCE(instance);
    if (inst->session) rt_xrDestroySession((XrSession) inst->session);
    g_instance = nullptr;
    delete inst;
    logf("xrDestroyInstance");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetInstanceProperties(XrInstance instance, XrInstanceProperties *p) {
    CHECK_INSTANCE(instance);
    p->runtimeVersion = XR_MAKE_VERSION(0, 1, 0);
    snprintf(p->runtimeName, sizeof(p->runtimeName), "VipleStream VR");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrPollEvent(XrInstance instance, XrEventDataBuffer *ev) {
    CHECK_INSTANCE(instance);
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
    if (gi->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    *id = 1;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetSystemProperties(XrInstance instance, XrSystemId, XrSystemProperties *p) {
    CHECK_INSTANCE(instance);
    p->systemId = 1;
    p->vendorId = 0x5650;
    snprintf(p->systemName, sizeof(p->systemName), "VipleStream VR (Linux)");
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
    return two_call_str(cap, count, buf, "VK_KHR_get_memory_requirements2 VK_KHR_dedicated_allocation VK_KHR_external_memory VK_KHR_external_memory_fd VK_KHR_external_semaphore VK_KHR_external_semaphore_fd VK_KHR_timeline_semaphore");
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetVulkanGraphicsDeviceKHR(XrInstance instance, XrSystemId, VkInstance vk, VkPhysicalDevice *out) {
    CHECK_INSTANCE(instance);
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
    req->minApiVersionSupported = XR_MAKE_VERSION(1, 1, 0);
    req->maxApiVersionSupported = XR_MAKE_VERSION(1, 4, 1023);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrConvertTimespecTimeToTimeKHR(XrInstance, const timespec *ts, XrTime *t) {
    *t = (XrTime) ts->tv_sec * 1000000000ll + ts->tv_nsec;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrConvertTimeToTimespecTimeKHR(XrInstance, XrTime t, timespec *ts) {
    ts->tv_sec = (time_t) (t / 1000000000ll);
    ts->tv_nsec = (long) (t % 1000000000ll);
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- session

#define CHECK_SESSION(h) \
  Session *s = (Session *) (h); \
  if (!s || !g_instance || g_instance->session != s) return XR_ERROR_HANDLE_INVALID; \
  Instance *inst = s->inst; \
  (void) inst

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateSession(XrInstance instance, const XrSessionCreateInfo *ci, XrSession *out) {
    CHECK_INSTANCE(instance);
    const XrGraphicsBindingVulkanKHR *gb = nullptr;
    for (auto *n = (const XrBaseInStructure *) ci->next; n; n = n->next) {
      if (n->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) gb = (const XrGraphicsBindingVulkanKHR *) n;
    }
    if (!gb) {
      logf("xrCreateSession: 沒有 Vulkan graphics binding");
      return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }
    std::lock_guard lk(inst->m);
    if (inst->session) return XR_ERROR_LIMIT_REACHED;
    auto *s = new Session();
    s->inst = inst;
    s->vk_instance = gb->instance;
    s->phys = gb->physicalDevice;
    s->dev = gb->device;
    s->queue_family = gb->queueFamilyIndex;
    vkGetDeviceQueue(s->dev, gb->queueFamilyIndex, gb->queueIndex, &s->queue);
    s->start_ns = mono_ns();
    inst->session = s;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(s->phys, &props);
    logf("xrCreateSession gpu='%s' qfi=%u", props.deviceName, s->queue_family);
    s->capture.init(s->vk_instance, s->phys, s->dev, s->queue_family, s->queue);
    push_state(inst, s, XR_SESSION_STATE_IDLE);
    push_state(inst, s, XR_SESSION_STATE_READY);
    *out = (XrSession) s;
    return XR_SUCCESS;
  }

  void destroy_swapchain_locked(Swapchain *sc) {
    Session *s = sc->session;
    vkDeviceWaitIdle(s->dev);
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
      if (sc->images[i]) s->capture.forget_image(sc->images[i]);
    }
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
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
    s->capture.shutdown();
    while (!s->swapchains.empty()) destroy_swapchain_locked(s->swapchains.back());
    inst->session = nullptr;
    delete s;
    logf("xrDestroySession");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrBeginSession(XrSession session, const XrSessionBeginInfo *bi) {
    CHECK_SESSION(session);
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
    push_state(inst, s, XR_SESSION_STATE_IDLE);
    push_state(inst, s, XR_SESSION_STATE_EXITING);
    logf("xrEndSession");
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrRequestExitSession(XrSession session) {
    CHECK_SESSION(session);
    std::lock_guard lk(inst->m);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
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
    auto *sp = new Space();
    sp->session = s;
    sp->type = ci->referenceSpaceType;
    sp->offset = ci->poseInReferenceSpace;
    *out = (XrSpace) sp;
    logf("xrCreateReferenceSpace type=%d", (int) ci->referenceSpaceType);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetReferenceSpaceBoundsRect(XrSession session, XrReferenceSpaceType, XrExtent2Df *bounds) {
    CHECK_SESSION(session);
    *bounds = {0, 0};
    return XR_SPACE_BOUNDS_UNAVAILABLE;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo *ci, XrSpace *out) {
    CHECK_SESSION(session);
    auto *sp = new Space();
    sp->session = s;
    sp->is_action = true;
    sp->offset = ci->poseInActionSpace;
    *out = (XrSpace) sp;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySpace(XrSpace space) {
    delete (Space *) space;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation *loc) {
    auto *sp = (Space *) space;
    auto *bs = (Space *) base;
    if (!sp || !bs) return XR_ERROR_HANDLE_INVALID;
    for (auto *n = (XrBaseOutStructure *) loc->next; n; n = n->next) {
      if (n->type == XR_TYPE_SPACE_VELOCITY) {
        auto *v = (XrSpaceVelocity *) n;
        v->velocityFlags = 0;
        v->linearVelocity = {0, 0, 0};
        v->angularVelocity = {0, 0, 0};
      }
    }
    if (sp->is_action || bs->is_action) {
      // 控制器還沒接上：回報「沒在追蹤」，UEVR 會當作手把不存在
      loc->locationFlags = 0;
      loc->pose = kIdentity;
      return XR_SUCCESS;
    }
    loc->pose = pmul(pinv(space_world(bs, time)), space_world(sp, time));
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                         XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrLocateViews(XrSession session, const XrViewLocateInfo *li, XrViewState *vs, uint32_t cap, uint32_t *count, XrView *views) {
    CHECK_SESSION(session);
    if (!count) return XR_ERROR_VALIDATION_FAILURE;
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    if (cap < 2 || !views) return XR_ERROR_SIZE_INSUFFICIENT;
    auto *bs = (Space *) li->space;
    if (!bs) return XR_ERROR_HANDLE_INVALID;
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                         XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    XrPosef head = kIdentity;
    if (!bs->is_action) {
      const XrPosef hw = head_world(s, li->displayTime);
      s->located = true;
      s->located_time = li->displayTime;
      s->located_head = hw;
      s->located_sample = g_head_sample;
      head = pmul(pinv(space_world(bs, li->displayTime)), hw);
    }
    const float half_ipd = (float) (inst->cfg.ipd_mm * 0.0005);
    const float half_fov = (float) (inst->cfg.fov_deg * M_PI / 360.0);
    for (int e = 0; e < 2; e++) {
      XrPosef eye = kIdentity;
      eye.position.x = e == 0 ? -half_ipd : half_ipd;
      views[e].pose = pmul(head, eye);
      views[e].fov = {-half_fov, half_fov, half_fov, -half_fov};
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
    return two_call(cap, count, formats, kFormats, (uint32_t) (sizeof(kFormats) / sizeof(kFormats[0])));
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo *ci, XrSwapchain *out) {
    CHECK_SESSION(session);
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

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s->phys, &mp);
    for (uint32_t i = 0; i < kSwapchainImages; i++) {
      VkImageCreateInfo ici {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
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
      s->swapchains.push_back(sc);
    }
    logf("xrCreateSwapchain #%u %ux%u fmt=%lld xrUsage=0x%llx array=%u samples=%u mips=%u", sc->id, ci->width, ci->height,
      (long long) ci->format, (unsigned long long) ci->usageFlags, ci->arraySize, ci->sampleCount, ci->mipCount);
    *out = (XrSwapchain) sc;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroySwapchain(XrSwapchain swapchain) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    std::lock_guard lk(sc->session->inst->m);
    destroy_swapchain_locked(sc);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t cap, uint32_t *count, XrSwapchainImageBaseHeader *images) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc || !count) return XR_ERROR_VALIDATION_FAILURE;
    *count = kSwapchainImages;
    if (cap == 0) return XR_SUCCESS;
    if (cap < kSwapchainImages || !images) return XR_ERROR_SIZE_INSUFFICIENT;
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
    std::lock_guard lk(sc->session->inst->m);
    if (sc->acquired.size() >= kSwapchainImages) return XR_ERROR_CALL_ORDER_INVALID;
    *index = sc->next;
    sc->acquired.push_back(sc->next);
    sc->next = (sc->next + 1) % kSwapchainImages;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo *) {
    return swapchain ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo *) {
    auto *sc = (Swapchain *) swapchain;
    if (!sc) return XR_ERROR_HANDLE_INVALID;
    Session *s = sc->session;
    std::lock_guard lk(s->inst->m);
    if (sc->acquired.empty()) return XR_ERROR_CALL_ORDER_INVALID;
    sc->last_released = (int) sc->acquired.front();
    sc->acquired.pop_front();
    sc->releases++;
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- 幀迴圈

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrWaitFrame(XrSession session, const XrFrameWaitInfo *, XrFrameState *fs) {
    CHECK_SESSION(session);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    const int64_t period = (int64_t) (1e9 / inst->cfg.hz);
    int64_t target;
    {
      std::lock_guard lk(inst->m);
      const int64_t now = mono_ns();
      if (s->next_frame_ns == 0 || s->next_frame_ns < now - 4 * period) s->next_frame_ns = now;  // 第一次或落後太多：重新對齊
      target = s->next_frame_ns > now ? s->next_frame_ns : now;
      s->next_frame_ns = target + period;
      s->frames_waited++;
    }
    sleep_until_ns(target);
    fs->predictedDisplayTime = target + period;
    fs->predictedDisplayPeriod = period;
    fs->shouldRender = XR_TRUE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrBeginFrame(XrSession session, const XrFrameBeginInfo *) {
    CHECK_SESSION(session);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    std::lock_guard lk(inst->m);
    const bool discarded = s->frame_begun;
    s->frame_begun = true;
    s->capture.on_begin_frame();
    return discarded ? XR_FRAME_DISCARDED : XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEndFrame(XrSession session, const XrFrameEndInfo *fe) {
    CHECK_SESSION(session);
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    std::lock_guard lk(inst->m);
    s->frame_begun = false;
    s->frames_ended++;

    // 這一幀左右眼各用哪個 swapchain 的哪一塊（projection layer 的 views[0]／[1]），以及要疊上去的平面層。
    // wineopenxr 在 xrReleaseSwapchainImage 時已讓 DXVK 把指令送完，進到這裡時又鎖住送出佇列，所以可以直接用遊戲的 VkQueue。
    viple_xr::EyeSource eyes[2];
    Mat4 view_proj[2] {};
    bool have_proj = false;
    for (uint32_t i = 0; i < fe->layerCount && !have_proj; i++) {
      const XrCompositionLayerBaseHeader *l = fe->layers[i];
      if (!l || l->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
      auto *p = (const XrCompositionLayerProjection *) l;
      auto *psp = (Space *) p->space;
      for (uint32_t v = 0; v < p->viewCount && v < 2; v++) {
        auto *sc = (Swapchain *) p->views[v].subImage.swapchain;
        if (!sc || sc->last_released < 0 || is_depth(sc->ci.format)) continue;
        eyes[v].image = sc->images[sc->last_released];
        eyes[v].format = (VkFormat) sc->ci.format;
        eyes[v].rect = p->views[v].subImage.imageRect;
        eyes[v].array_index = p->views[v].subImage.imageArrayIndex;
        const XrPosef eye_world = psp && !psp->is_action ? pmul(space_world(psp, fe->displayTime), p->views[v].pose) : p->views[v].pose;
        view_proj[v] = mmul(proj_matrix(p->views[v].fov), pose_matrix(pinv(eye_world)));
      }
      have_proj = true;
    }
    std::vector<viple_xr::QuadDraw> quads;
    for (uint32_t i = 0; have_proj && i < fe->layerCount; i++) {
      const XrCompositionLayerBaseHeader *l = fe->layers[i];
      if (!l || l->type != XR_TYPE_COMPOSITION_LAYER_QUAD) continue;
      auto *q = (const XrCompositionLayerQuad *) l;
      auto *sc = (Swapchain *) q->subImage.swapchain;
      auto *qsp = (Space *) q->space;
      if (!sc || sc->last_released < 0 || is_depth(sc->ci.format) || !qsp || qsp->is_action) continue;
      viple_xr::QuadDraw d;
      d.image = sc->images[sc->last_released];
      d.format = (VkFormat) sc->ci.format;
      const XrRect2Di &r = q->subImage.imageRect;
      d.uv[0] = (float) r.offset.x / (float) sc->ci.width;
      d.uv[1] = (float) r.offset.y / (float) sc->ci.height;
      d.uv[2] = (float) r.extent.width / (float) sc->ci.width;
      d.uv[3] = (float) r.extent.height / (float) sc->ci.height;
      d.blend = !(q->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? 0 : (q->layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) ? 2 : 1;
      d.eye[0] = q->eyeVisibility != XR_EYE_VISIBILITY_RIGHT;
      d.eye[1] = q->eyeVisibility != XR_EYE_VISIBILITY_LEFT;
      const Mat4 model = pose_matrix(pmul(space_world(qsp, fe->displayTime), q->pose), q->size.width, q->size.height);
      for (int e = 0; e < 2; e++) {
        const Mat4 mvp = mmul(view_proj[e], model);
        memcpy(d.mvp[e], mvp.m, sizeof(mvp.m));
      }
      quads.push_back(d);
    }
    // 蓋章用這一幀 LocateViews 給遊戲的姿態；遊戲沒呼叫（或 displayTime 對不上）才退回當下的 head_world。
    if (s->located && s->located_time == fe->displayTime) {
      publish_stamp(s->capture.next_tick(), s->located_head, s->located_sample);
    } else {
      const XrPosef stamped = head_world(s, fe->displayTime);
      publish_stamp(s->capture.next_tick(), stamped, g_head_sample);
    }
    s->capture.on_end_frame(eyes, quads, fe->displayTime);

    const int64_t now = mono_ns();
    if (s->frames_ended == 1) {
      for (uint32_t i = 0; i < fe->layerCount; i++) {
        const XrCompositionLayerBaseHeader *l = fe->layers[i];
        if (!l) continue;
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
          auto *p = (const XrCompositionLayerProjection *) l;
          for (uint32_t v = 0; v < p->viewCount; v++) {
            auto *sc = (Swapchain *) p->views[v].subImage.swapchain;
            const XrRect2Di &r = p->views[v].subImage.imageRect;
            logf("第一幀 layer%u projection view%u swapchain#%u rect=%d,%d %dx%d array=%u", i, v, sc ? sc->id : 999, r.offset.x, r.offset.y, r.extent.width, r.extent.height, p->views[v].subImage.imageArrayIndex);
          }
        } else if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
          auto *q = (const XrCompositionLayerQuad *) l;
          auto *sc = (Swapchain *) q->subImage.swapchain;
          auto *qsp = (Space *) q->space;
          logf("第一幀 layer%u quad swapchain#%u size=%.2fx%.2f pos=%.2f,%.2f,%.2f space=%d flags=0x%llx vis=%d", i, sc ? sc->id : 999, q->size.width, q->size.height,
            q->pose.position.x, q->pose.position.y, q->pose.position.z, qsp ? (int) qsp->type : -1, (unsigned long long) q->layerFlags, (int) q->eyeVisibility);
        } else {
          logf("第一幀 layer%u type=%d", i, (int) l->type);
        }
      }
      s->last_stat_ns = now;
    } else if (now - s->last_stat_ns >= 5000000000ll) {
      const double fps = (double) (s->frames_ended - s->last_stat_frames) * 1e9 / (double) (now - s->last_stat_ns);
      logf("frames=%llu fps=%.1f layers=%u %s", (unsigned long long) s->frames_ended, fps, fe->layerCount, s->capture.stats().c_str());
      s->last_stat_ns = now;
      s->last_stat_frames = s->frames_ended;
    }
    return XR_SUCCESS;
  }

  // ---------------------------------------------------------------- 動作（控制器還沒接：全部回報沒有作用）

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo *, XrActionSet *out) {
    CHECK_INSTANCE(instance);
    auto *as = new ActionSet();
    as->inst = inst;
    *out = (XrActionSet) as;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroyActionSet(XrActionSet set) {
    delete (ActionSet *) set;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrCreateAction(XrActionSet set, const XrActionCreateInfo *ci, XrAction *out) {
    auto *a = new Action();
    a->set = (ActionSet *) set;
    a->type = ci->actionType;
    *out = (XrAction) a;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrDestroyAction(XrAction action) {
    delete (Action *) action;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrSuggestInteractionProfileBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding *) {
    CHECK_INSTANCE(instance);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo *) {
    CHECK_SESSION(session);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetCurrentInteractionProfile(XrSession session, XrPath, XrInteractionProfileState *st) {
    CHECK_SESSION(session);
    st->interactionProfile = XR_NULL_PATH;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStateBoolean(XrSession session, const XrActionStateGetInfo *, XrActionStateBoolean *st) {
    CHECK_SESSION(session);
    st->currentState = XR_FALSE;
    st->changedSinceLastSync = XR_FALSE;
    st->lastChangeTime = 0;
    st->isActive = XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStateFloat(XrSession session, const XrActionStateGetInfo *, XrActionStateFloat *st) {
    CHECK_SESSION(session);
    st->currentState = 0;
    st->changedSinceLastSync = XR_FALSE;
    st->lastChangeTime = 0;
    st->isActive = XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo *, XrActionStateVector2f *st) {
    CHECK_SESSION(session);
    st->currentState = {0, 0};
    st->changedSinceLastSync = XR_FALSE;
    st->lastChangeTime = 0;
    st->isActive = XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetActionStatePose(XrSession session, const XrActionStateGetInfo *, XrActionStatePose *st) {
    CHECK_SESSION(session);
    st->isActive = XR_FALSE;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrSyncActions(XrSession session, const XrActionsSyncInfo *) {
    CHECK_SESSION(session);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrEnumerateBoundSourcesForAction(XrSession session, const XrBoundSourcesForActionEnumerateInfo *, uint32_t, uint32_t *count, XrPath *) {
    CHECK_SESSION(session);
    if (count) *count = 0;
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrGetInputSourceLocalizedName(XrSession session, const XrInputSourceLocalizedNameGetInfo *, uint32_t cap, uint32_t *count, char *buf) {
    CHECK_SESSION(session);
    return two_call_str(cap, count, buf, "");
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrApplyHapticFeedback(XrSession session, const XrHapticActionInfo *, const XrHapticBaseHeader *) {
    CHECK_SESSION(session);
    return XR_SUCCESS;
  }

  XRAPI_ATTR XrResult XRAPI_CALL rt_xrStopHapticFeedback(XrSession session, const XrHapticActionInfo *) {
    CHECK_SESSION(session);
    return XR_SUCCESS;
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
    E(xrConvertTimespecTimeToTimeKHR), E(xrConvertTimeToTimespecTimeKHR),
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

extern "C" __attribute__((visibility("default"))) XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo *li, XrNegotiateRuntimeRequest *rr) {
  if (!li || !rr || li->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO || rr->structType != XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  if (li->minInterfaceVersion > XR_CURRENT_LOADER_RUNTIME_VERSION || li->maxInterfaceVersion < XR_CURRENT_LOADER_RUNTIME_VERSION) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  rr->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
  rr->runtimeApiVersion = XR_CURRENT_API_VERSION;
  rr->getInstanceProcAddr = rt_xrGetInstanceProcAddr;
  return XR_SUCCESS;
}
