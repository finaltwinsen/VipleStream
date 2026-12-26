// §LINUX-VR viple_xr_probe —— 驗 libviple_openxr.so 的動作系統與姿態數值的小程式（Linux，Vulkan）。
//
// 兩種模式：
//   --selftest   自己扮 server：把已知的姿態、速度、按鍵寫進 $XDG_RUNTIME_DIR/viple-vr/tracking，
//                再用 OpenXR 讀回來，跟算得出來的答案比（外插、角速度×力臂、門檻、changedSinceLastSync、
//                互動設定檔事件、不對稱視角、震動）。印出每一項的最大誤差與 PASS／FAIL。不需要 server 與 client。
//   --stream N   跑 N 秒的幀迴圈（兩眼各一張 swapchain，填單色），每 0.25 秒印一次兩手的姿態、速度與各動作的值，
//                給「server＋模擬頭盔（--vr-puppet）」的端到端測試用；右手扳機按下時送一次震動。
//
// 建置：build.sh（g++、libvulkan、libopenxr_loader）。XR_RUNTIME_JSON 指到要測的 runtime。
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../runtime/viple_xr_track.h"
#include "viple_xr_head_replay.h"

namespace {
  int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000ll + ts.tv_nsec;
  }
  void msleep(int ms) {
    usleep(ms * 1000);
  }

#define CHK(call) \
  do { \
    XrResult _r = (call); \
    if (XR_FAILED(_r)) { \
      fprintf(stderr, "FAILED %s -> %d (line %d)\n", #call, (int) _r, __LINE__); \
      exit(2); \
    } \
  } while (0)

  XrInstance inst;
  XrSystemId sys_id;
  XrSession session;
  VkInstance vk;
  VkPhysicalDevice phys;
  VkDevice dev;
  VkQueue queue;
  uint32_t qfi = 0;

  // 擴充函式不在 loader 的匯出表裡，要自己向 instance 要
  PFN_xrGetVulkanInstanceExtensionsKHR pfn_inst_ext;
  PFN_xrGetVulkanDeviceExtensionsKHR pfn_dev_ext;
  PFN_xrGetVulkanGraphicsDeviceKHR pfn_gfx_dev;
  PFN_xrGetVulkanGraphicsRequirementsKHR pfn_gfx_req;
#define xrGetVulkanInstanceExtensionsKHR pfn_inst_ext
#define xrGetVulkanDeviceExtensionsKHR pfn_dev_ext
#define xrGetVulkanGraphicsDeviceKHR pfn_gfx_dev
#define xrGetVulkanGraphicsRequirementsKHR pfn_gfx_req

  std::vector<const char *> split(std::string &buf) {
    std::vector<const char *> out;
    char *p = buf.data();
    while (*p) {
      out.push_back(p);
      while (*p && *p != ' ') p++;
      if (*p) *p++ = 0;
    }
    return out;
  }

  XrPath path(const char *s) {
    XrPath p;
    CHK(xrStringToPath(inst, s, &p));
    return p;
  }

  void init_xr_vk() {
    const char *exts[] = {"XR_KHR_vulkan_enable"};
    XrInstanceCreateInfo ici {XR_TYPE_INSTANCE_CREATE_INFO};
    snprintf(ici.applicationInfo.applicationName, sizeof(ici.applicationInfo.applicationName), "viple_xr_probe");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 1;
    ici.enabledExtensionNames = exts;
    CHK(xrCreateInstance(&ici, &inst));
    CHK(xrGetInstanceProcAddr(inst, "xrGetVulkanInstanceExtensionsKHR", (PFN_xrVoidFunction *) &pfn_inst_ext));
    CHK(xrGetInstanceProcAddr(inst, "xrGetVulkanDeviceExtensionsKHR", (PFN_xrVoidFunction *) &pfn_dev_ext));
    CHK(xrGetInstanceProcAddr(inst, "xrGetVulkanGraphicsDeviceKHR", (PFN_xrVoidFunction *) &pfn_gfx_dev));
    CHK(xrGetInstanceProcAddr(inst, "xrGetVulkanGraphicsRequirementsKHR", (PFN_xrVoidFunction *) &pfn_gfx_req));
    XrSystemGetInfo sgi {XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    CHK(xrGetSystem(inst, &sgi, &sys_id));

    uint32_t n = 0;
    CHK(xrGetVulkanInstanceExtensionsKHR(inst, sys_id, 0, &n, nullptr));
    std::string iext(n, 0);
    CHK(xrGetVulkanInstanceExtensionsKHR(inst, sys_id, n, &n, iext.data()));
    auto iexts = split(iext);
    VkApplicationInfo ai {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo vici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    vici.pApplicationInfo = &ai;
    vici.enabledExtensionCount = (uint32_t) iexts.size();
    vici.ppEnabledExtensionNames = iexts.data();
    if (vkCreateInstance(&vici, nullptr, &vk) != VK_SUCCESS) {
      fprintf(stderr, "vkCreateInstance failed\n");
      exit(2);
    }
    XrGraphicsRequirementsVulkanKHR req {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    CHK(xrGetVulkanGraphicsRequirementsKHR(inst, sys_id, &req));
    CHK(xrGetVulkanGraphicsDeviceKHR(inst, sys_id, vk, &phys));
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qp(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qp.data());
    for (uint32_t i = 0; i < qn; i++) {
      if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        qfi = i;
        break;
      }
    }
    CHK(xrGetVulkanDeviceExtensionsKHR(inst, sys_id, 0, &n, nullptr));
    std::string dext(n, 0);
    CHK(xrGetVulkanDeviceExtensionsKHR(inst, sys_id, n, &n, dext.data()));
    auto dexts = split(dext);
    float prio = 1;
    VkDeviceQueueCreateInfo qci {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t) dexts.size();
    dci.ppEnabledExtensionNames = dexts.data();
    if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) {
      fprintf(stderr, "vkCreateDevice failed\n");
      exit(2);
    }
    vkGetDeviceQueue(dev, qfi, 0, &queue);
    XrGraphicsBindingVulkanKHR gb {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    gb.instance = vk;
    gb.physicalDevice = phys;
    gb.device = dev;
    gb.queueFamilyIndex = qfi;
    gb.queueIndex = 0;
    XrSessionCreateInfo sci {XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = sys_id;
    CHK(xrCreateSession(inst, &sci, &session));
  }

  // ── 動作 ──
  XrActionSet set;
  XrAction a_grip, a_aim, a_trig, a_trig_b, a_sq, a_sq_b, a_stick, a_stick_click, a_a, a_b, a_menu, a_haptic;
  XrPath hand_path[2];
  XrSpace sp_stage, sp_local, sp_view, sp_grip[2], sp_grip_off[2], sp_aim[2];
  const XrPosef kId {{0, 0, 0, 1}, {0, 0, 0}};
  const XrVector3f kOff {0.03f, -0.02f, -0.10f};  // 驗力臂用的偏移（grip 本地座標）

  XrAction mk(const char *name, XrActionType type) {
    XrActionCreateInfo ci {XR_TYPE_ACTION_CREATE_INFO};
    snprintf(ci.actionName, sizeof(ci.actionName), "%s", name);
    snprintf(ci.localizedActionName, sizeof(ci.localizedActionName), "%s", name);
    ci.actionType = type;
    ci.countSubactionPaths = 2;
    ci.subactionPaths = hand_path;
    XrAction a;
    CHK(xrCreateAction(set, &ci, &a));
    return a;
  }

  void init_actions() {
    hand_path[0] = path("/user/hand/left");
    hand_path[1] = path("/user/hand/right");
    XrActionSetCreateInfo sci {XR_TYPE_ACTION_SET_CREATE_INFO};
    snprintf(sci.actionSetName, sizeof(sci.actionSetName), "probe");
    snprintf(sci.localizedActionSetName, sizeof(sci.localizedActionSetName), "probe");
    CHK(xrCreateActionSet(inst, &sci, &set));
    a_grip = mk("grip", XR_ACTION_TYPE_POSE_INPUT);
    a_aim = mk("aim", XR_ACTION_TYPE_POSE_INPUT);
    a_trig = mk("trigger", XR_ACTION_TYPE_FLOAT_INPUT);
    a_trig_b = mk("trigger_bool", XR_ACTION_TYPE_BOOLEAN_INPUT);
    a_sq = mk("squeeze", XR_ACTION_TYPE_FLOAT_INPUT);
    a_sq_b = mk("squeeze_bool", XR_ACTION_TYPE_BOOLEAN_INPUT);
    a_stick = mk("stick", XR_ACTION_TYPE_VECTOR2F_INPUT);
    a_stick_click = mk("stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT);
    a_a = mk("a_x", XR_ACTION_TYPE_BOOLEAN_INPUT);
    a_b = mk("b_y", XR_ACTION_TYPE_BOOLEAN_INPUT);
    a_menu = mk("menu", XR_ACTION_TYPE_BOOLEAN_INPUT);
    a_haptic = mk("haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT);
    std::vector<XrActionSuggestedBinding> b = {
      {a_grip, path("/user/hand/left/input/grip/pose")}, {a_grip, path("/user/hand/right/input/grip/pose")},
      {a_aim, path("/user/hand/left/input/aim/pose")}, {a_aim, path("/user/hand/right/input/aim/pose")},
      {a_trig, path("/user/hand/left/input/trigger/value")}, {a_trig, path("/user/hand/right/input/trigger/value")},
      {a_trig_b, path("/user/hand/left/input/trigger/value")}, {a_trig_b, path("/user/hand/right/input/trigger/value")},
      {a_sq, path("/user/hand/left/input/squeeze/value")}, {a_sq, path("/user/hand/right/input/squeeze/value")},
      {a_sq_b, path("/user/hand/left/input/squeeze/value")}, {a_sq_b, path("/user/hand/right/input/squeeze/value")},
      {a_stick, path("/user/hand/left/input/thumbstick")}, {a_stick, path("/user/hand/right/input/thumbstick")},
      {a_stick_click, path("/user/hand/left/input/thumbstick/click")}, {a_stick_click, path("/user/hand/right/input/thumbstick/click")},
      {a_a, path("/user/hand/left/input/x/click")}, {a_a, path("/user/hand/right/input/a/click")},
      {a_b, path("/user/hand/left/input/y/click")}, {a_b, path("/user/hand/right/input/b/click")},
      {a_menu, path("/user/hand/left/input/menu/click")},
      {a_haptic, path("/user/hand/left/output/haptic")}, {a_haptic, path("/user/hand/right/output/haptic")},
    };
    XrInteractionProfileSuggestedBinding sb {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
    sb.countSuggestedBindings = (uint32_t) b.size();
    sb.suggestedBindings = b.data();
    CHK(xrSuggestInteractionProfileBindings(inst, &sb));
    XrSessionActionSetsAttachInfo at {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    at.countActionSets = 1;
    at.actionSets = &set;
    CHK(xrAttachSessionActionSets(session, &at));

    auto ref = [](XrReferenceSpaceType t) {
      XrReferenceSpaceCreateInfo ci {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
      ci.referenceSpaceType = t;
      ci.poseInReferenceSpace = kId;
      XrSpace s;
      CHK(xrCreateReferenceSpace(session, &ci, &s));
      return s;
    };
    sp_stage = ref(XR_REFERENCE_SPACE_TYPE_STAGE);
    sp_local = ref(XR_REFERENCE_SPACE_TYPE_LOCAL);
    sp_view = ref(XR_REFERENCE_SPACE_TYPE_VIEW);
    for (int h = 0; h < 2; h++) {
      XrActionSpaceCreateInfo ci {XR_TYPE_ACTION_SPACE_CREATE_INFO};
      ci.action = a_grip;
      ci.subactionPath = hand_path[h];
      ci.poseInActionSpace = kId;
      CHK(xrCreateActionSpace(session, &ci, &sp_grip[h]));
      ci.poseInActionSpace.position = kOff;
      CHK(xrCreateActionSpace(session, &ci, &sp_grip_off[h]));
      ci.action = a_aim;
      ci.poseInActionSpace = kId;
      CHK(xrCreateActionSpace(session, &ci, &sp_aim[h]));
    }
  }

  int pump_events(bool *profile_changed = nullptr) {
    int n = 0;
    XrEventDataBuffer ev {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(inst, &ev) == XR_SUCCESS) {
      n++;
      if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        auto *sc = (XrEventDataSessionStateChanged *) &ev;
        if (sc->state == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi {XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          CHK(xrBeginSession(session, &bi));
        }
      } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
        if (profile_changed) *profile_changed = true;
      }
      ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    return n;
  }

  void sync() {
    XrActiveActionSet as {set, XR_NULL_PATH};
    XrActionsSyncInfo si {XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    CHK(xrSyncActions(session, &si));
  }

  XrActionStateBoolean get_b(XrAction a, int h) {
    XrActionStateGetInfo gi {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = h < 2 ? hand_path[h] : XR_NULL_PATH;
    XrActionStateBoolean st {XR_TYPE_ACTION_STATE_BOOLEAN};
    CHK(xrGetActionStateBoolean(session, &gi, &st));
    return st;
  }
  XrActionStateFloat get_f(XrAction a, int h) {
    XrActionStateGetInfo gi {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = h < 2 ? hand_path[h] : XR_NULL_PATH;
    XrActionStateFloat st {XR_TYPE_ACTION_STATE_FLOAT};
    CHK(xrGetActionStateFloat(session, &gi, &st));
    return st;
  }
  XrActionStateVector2f get_v(XrAction a, int h) {
    XrActionStateGetInfo gi {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = h < 2 ? hand_path[h] : XR_NULL_PATH;
    XrActionStateVector2f st {XR_TYPE_ACTION_STATE_VECTOR2F};
    CHK(xrGetActionStateVector2f(session, &gi, &st));
    return st;
  }
  bool get_pose_active(XrAction a, int h) {
    XrActionStateGetInfo gi {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = hand_path[h];
    XrActionStatePose st {XR_TYPE_ACTION_STATE_POSE};
    CHK(xrGetActionStatePose(session, &gi, &st));
    return st.isActive;
  }
  std::string cur_profile(int h) {
    XrInteractionProfileState st {XR_TYPE_INTERACTION_PROFILE_STATE};
    CHK(xrGetCurrentInteractionProfile(session, hand_path[h], &st));
    if (st.interactionProfile == XR_NULL_PATH) return "(null)";
    char buf[256];
    uint32_t n;
    CHK(xrPathToString(inst, st.interactionProfile, sizeof(buf), &n, buf));
    return buf;
  }

  struct Loc {
    XrSpaceLocation l {XR_TYPE_SPACE_LOCATION};
    XrSpaceVelocity v {XR_TYPE_SPACE_VELOCITY};
  };
  Loc locate(XrSpace s, XrSpace base, XrTime t) {
    Loc r;
    r.l.next = &r.v;
    CHK(xrLocateSpace(s, base, t, &r.l));
    r.l.next = nullptr;
    return r;
  }

  // ── 數學（double，當作答案）──
  struct V3 {
    double x, y, z;
  };
  struct Q {
    double x, y, z, w;
  };
  V3 add(V3 a, V3 b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
  }
  V3 sub(V3 a, V3 b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
  }
  V3 mul(V3 a, double k) {
    return {a.x * k, a.y * k, a.z * k};
  }
  V3 cross(V3 a, V3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  }
  double len(V3 a) {
    return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
  }
  Q qm(Q a, Q b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
  }
  Q axis_angle(V3 axis, double ang) {
    const double n = len(axis);
    if (n < 1e-12) return {0, 0, 0, 1};
    const double s = std::sin(ang / 2) / n;
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(ang / 2)};
  }
  V3 rot(Q q, V3 v) {
    const Q p {v.x, v.y, v.z, 0}, qi {-q.x, -q.y, -q.z, q.w};
    const Q r = qm(qm(q, p), qi);
    return {r.x, r.y, r.z};
  }
  double qangle_deg(Q a, XrQuaternionf b) {
    // 差的四元數的向量部分（夾角很小時用內積算會損失精度）
    const Q d = qm(a, {-(double) b.x, -(double) b.y, -(double) b.z, (double) b.w});
    return 2.0 * std::asin(std::min(1.0, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z))) * 180.0 / M_PI;
  }
  V3 v3(XrVector3f v) {
    return {v.x, v.y, v.z};
  }

  // ── selftest ──
  int fails = 0;
  void report(const char *what, double err, double tol, const char *unit) {
    const bool ok = err <= tol;
    if (!ok) fails++;
    printf("%-58s max_err=%.6g %s (tol %.3g) %s\n", what, err, unit, tol, ok ? "PASS" : "FAIL");
  }
  void expect(const char *what, bool ok) {
    if (!ok) fails++;
    printf("%-58s %s\n", what, ok ? "PASS" : "FAIL");
  }

  viple_xr::TrackShm *g_trk = nullptr;
  void trk_write(const viple_xr::TrackShm &v) {
    __atomic_fetch_add(&g_trk->seq, 1u, __ATOMIC_RELAXED);
    const uint32_t seq = g_trk->seq;
    *g_trk = v;
    g_trk->seq = seq;
    g_trk->magic = viple_xr::kTrackMagic;
    g_trk->version = viple_xr::kTrackVersion;
    __atomic_fetch_add(&g_trk->seq, 1u, __ATOMIC_RELEASE);
  }
  void set_pose(viple_xr::TrackPose &p, V3 pos, Q q, V3 lin, V3 ang) {
    p = {{(float) pos.x, (float) pos.y, (float) pos.z}, {(float) q.x, (float) q.y, (float) q.z, (float) q.w}, {(float) lin.x, (float) lin.y, (float) lin.z},
         {(float) ang.x, (float) ang.y, (float) ang.z}};
  }

  int selftest() {
    // §REVIEW-1215 R032：不再用大家共用的 /tmp/viple-vr；沒有 XDG_RUNTIME_DIR 時用每位 uid 專屬目錄，
    // 並以 openat＋O_NOFOLLOW＋fstat 確認目錄／檔案都是自己的（避免跟隨 symlink 截斷任意檔案），
    // mmap 結果也要先檢查 MAP_FAILED。
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    const std::string dir = (xdg && xdg[0]) ? std::string(xdg) + "/viple-vr" : std::string("/tmp/viple-vr-") + std::to_string((unsigned long) getuid());
    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
      fprintf(stderr, "建立 %s 失敗：%s\n", dir.c_str(), strerror(errno));
      return 2;
    }
    const int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0) {
      fprintf(stderr, "目錄 %s 開不了：%s\n", dir.c_str(), strerror(errno));
      return 2;
    }
    struct stat dst {};
    if (fstat(dfd, &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != getuid()) {
      fprintf(stderr, "目錄 %s 不是自己的目錄\n", dir.c_str());
      close(dfd);
      return 2;
    }
    int fd = openat(dfd, "tracking", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    close(dfd);
    if (fd < 0) {
      fprintf(stderr, "tracking 檔開不了：%s\n", strerror(errno));
      return 2;
    }
    struct stat fst {};
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_uid != getuid()) {
      fprintf(stderr, "tracking 檔不是自己的一般檔案\n");
      close(fd);
      return 2;
    }
    if (ftruncate(fd, viple_xr::kTrackMapBytes) != 0) {
      fprintf(stderr, "tracking 檔截斷失敗：%s\n", strerror(errno));
      close(fd);
      return 2;
    }
    void *trk_map = mmap(nullptr, viple_xr::kTrackMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (trk_map == MAP_FAILED) {
      fprintf(stderr, "tracking mmap 失敗：%s\n", strerror(errno));
      return 2;
    }
    g_trk = (viple_xr::TrackShm *) trk_map;
    viple_xr::TrackShm t {};
    trk_write(t);  // session_open=0：沒有場次

    init_xr_vk();
    init_actions();
    for (int i = 0; i < 20; i++) {
      pump_events();
      msleep(5);
    }

    // 1. 沒有場次：手把離線、設定檔是空的
    sync();
    expect("沒有場次：左右手的互動設定檔都是空的", cur_profile(0) == "(null)" && cur_profile(1) == "(null)");
    expect("沒有場次：grip 動作 isActive=false", !get_pose_active(a_grip, 0) && !get_pose_active(a_grip, 1));
    expect("沒有場次：xrLocateSpace(grip) 旗標為 0", locate(sp_grip[1], sp_stage, mono_ns()).l.locationFlags == 0);

    // 2. 場次開始、兩手上線：送 InteractionProfileChanged，設定檔變成 touch
    const V3 w {0.7, -2.1, 1.3};  // 右手角速度（世界座標，rad/s）
    const V3 lv {0.8, -0.4, 1.7};  // 右手線速度
    const V3 p0 {0.25, 1.21, -0.37};
    const Q q0 = axis_angle({0.3, 1.0, -0.2}, 0.9);
    const V3 hp {0.02, 1.63, 0.05};
    const Q hq = axis_angle({0, 1, 0}, 0.4);
    const V3 hlin {0.1, 0.0, -0.2}, hang {0.0, 0.5, 0.0};
    auto fill = [&](viple_xr::TrackShm &s, int64_t pose_time) {
      s.session_open = 1;
      s.pose_time_ns = pose_time;
      s.arrival_ns = mono_ns();
      s.sample_id++;
      s.flags = viple_xr::kTrkHmd | viple_xr::kTrkLeft | viple_xr::kTrkRight;
      set_pose(s.pose[0], hp, hq, hlin, hang);
      set_pose(s.pose[1], {-0.2, 1.1, -0.3}, {0, 0, 0, 1}, {0, 0, 0}, {0, 0, 0});
      set_pose(s.pose[2], p0, q0, lv, w);
      s.input[0].flags = s.input[1].flags = viple_xr::kCtrlActive;
      s.input[0].battery = s.input[1].battery = 100;
    };
    int64_t T = mono_ns();
    fill(t, T);
    trk_write(t);
    bool changed = false;
    sync();
    pump_events(&changed);
    expect("兩手上線：收到 InteractionProfileChanged 事件", changed);
    expect("兩手上線：設定檔＝oculus/touch_controller", cur_profile(0) == "/interaction_profiles/oculus/touch_controller" && cur_profile(1) == cur_profile(0));
    expect("兩手上線：grip／aim 動作 isActive", get_pose_active(a_grip, 0) && get_pose_active(a_grip, 1) && get_pose_active(a_aim, 1));
    changed = false;
    sync();
    pump_events(&changed);
    expect("狀態沒變時不重送事件", !changed);

    // 3. 姿態外插與速度（對 STAGE）：查詢時刻＝姿態時刻 + δ
    double e_pos = 0, e_rot = 0, e_lin = 0, e_ang = 0, e_opos = 0, e_olin = 0, e_local = 0;
    for (double delta_ms : {0.0, 5.0, 13.9, 27.8, 60.0, -20.0}) {
      const double d = delta_ms * 1e-3;
      const XrTime tq = T + (int64_t) (delta_ms * 1e6);
      const V3 ep = add(p0, mul(lv, d));
      const Q eq = qm(axis_angle(w, len(w) * d), q0);
      const Loc g = locate(sp_grip[1], sp_stage, tq);
      e_pos = std::max(e_pos, len(sub(v3(g.l.pose.position), ep)));
      e_rot = std::max(e_rot, qangle_deg(eq, g.l.pose.orientation));
      e_lin = std::max(e_lin, len(sub(v3(g.v.linearVelocity), lv)));
      e_ang = std::max(e_ang, len(sub(v3(g.v.angularVelocity), w)));
      // 有偏移的空間：位置＝手 + R·off，線速度＝v + ω × (R·off)
      const V3 arm = rot(eq, {kOff.x, kOff.y, kOff.z});
      const Loc o = locate(sp_grip_off[1], sp_stage, tq);
      e_opos = std::max(e_opos, len(sub(v3(o.l.pose.position), add(ep, arm))));
      e_olin = std::max(e_olin, len(sub(v3(o.v.linearVelocity), add(lv, cross(w, arm)))));
      // LOCAL＝STAGE 往上 1.6 m
      const Loc lc = locate(sp_grip[1], sp_local, tq);
      e_local = std::max(e_local, len(sub(v3(lc.l.pose.position), sub(ep, {0, 1.6, 0}))));
    }
    report("grip 位置（外插 -20～+60 ms）", e_pos * 1000, 0.01, "mm");
    report("grip 方向（外插）", e_rot, 0.01, "deg");
    report("grip 線速度", e_lin, 1e-5, "m/s");
    report("grip 角速度", e_ang, 1e-5, "rad/s");
    report("偏移空間的位置（poseInActionSpace）", e_opos * 1000, 0.01, "mm");
    report("偏移空間的線速度（v + ω×力臂）", e_olin, 1e-5, "m/s");
    report("以 LOCAL 為基準的位置", e_local * 1000, 0.01, "mm");
    {
      const double arm_speed = len(cross(w, rot(q0, {kOff.x, kOff.y, kOff.z})));
      printf("  （力臂項的大小 %.4f m/s：漏掉它的話上面那一項會差這麼多）\n", arm_speed);
    }
    // 外插上限：+100 ms、-50 ms
    {
      const Loc far = locate(sp_grip[1], sp_stage, T + 500000000ll);
      report("外插夾在 +100 ms", len(sub(v3(far.l.pose.position), add(p0, mul(lv, 0.1)))) * 1000, 0.01, "mm");
      const Loc back = locate(sp_grip[1], sp_stage, T - 500000000ll);
      report("外插夾在 -50 ms", len(sub(v3(back.l.pose.position), add(p0, mul(lv, -0.05)))) * 1000, 0.01, "mm");
    }
    // 以 VIEW 為基準：v = R_B⁻¹ (v_S − v_B − ω_B × (p_S − p_B))
    {
      const Loc g = locate(sp_grip[1], sp_view, T);
      const Q hqi {-hq.x, -hq.y, -hq.z, hq.w};
      const V3 rel = sub(p0, hp);
      report("以 VIEW 為基準的位置", len(sub(v3(g.l.pose.position), rot(hqi, rel))) * 1000, 0.01, "mm");
      report("以 VIEW 為基準的線速度", len(sub(v3(g.v.linearVelocity), rot(hqi, sub(sub(lv, hlin), cross(hang, rel))))), 1e-5, "m/s");
      report("以 VIEW 為基準的角速度", len(sub(v3(g.v.angularVelocity), rot(hqi, sub(w, hang)))), 1e-5, "rad/s");
    }

    // 4. 視角與眼距：先是 runtime.conf 的對稱值，寫入協商結果後變成不對稱
    {
      XrViewLocateInfo li {XR_TYPE_VIEW_LOCATE_INFO};
      li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      li.displayTime = T;
      li.space = sp_view;
      XrViewState vs {XR_TYPE_VIEW_STATE};
      XrView views[2] {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      uint32_t n = 0;
      CHK(xrLocateViews(session, &li, &vs, 2, &n, views));
      printf("  沒有協商結果時：fovL=[%.4f %.4f %.4f %.4f] ipd=%.2f mm\n", views[0].fov.angleLeft, views[0].fov.angleRight, views[0].fov.angleUp, views[0].fov.angleDown,
        (views[1].pose.position.x - views[0].pose.position.x) * 1000);
      const float tan_l[4] {1.2799f, 0.7265f, 0.9657f, 1.1918f}, tan_r[4] {0.7265f, 1.2799f, 0.9657f, 1.1918f};
      memcpy(t.fov_tan[0], tan_l, sizeof(tan_l));
      memcpy(t.fov_tan[1], tan_r, sizeof(tan_r));
      t.ipd_m = 0.0672f;
      t.cfg_gen = 1;
      t.eye_width = t.eye_height = 1440;
      t.hz = 72;
      fill(t, T);
      trk_write(t);
      CHK(xrLocateViews(session, &li, &vs, 2, &n, views));
      double e = 0;
      for (int eye = 0; eye < 2; eye++) {
        const float *tn = eye ? tan_r : tan_l;
        e = std::max(e, (double) std::fabs(std::tan(-views[eye].fov.angleLeft) - tn[0]));
        e = std::max(e, (double) std::fabs(std::tan(views[eye].fov.angleRight) - tn[1]));
        e = std::max(e, (double) std::fabs(std::tan(views[eye].fov.angleUp) - tn[2]));
        e = std::max(e, (double) std::fabs(std::tan(-views[eye].fov.angleDown) - tn[3]));
      }
      report("協商的視角（每眼四個 tan，不對稱）", e, 1e-5, "tan");
      report("協商的眼距", std::fabs((views[1].pose.position.x - views[0].pose.position.x) - 0.0672) * 1000, 0.001, "mm");
      // 以 STAGE 為基準時，兩眼的中點＝頭的位置
      li.space = sp_stage;
      CHK(xrLocateViews(session, &li, &vs, 2, &n, views));
      const V3 mid = mul(add(v3(views[0].pose.position), v3(views[1].pose.position)), 0.5);
      report("頭的位置（兩眼中點，對 STAGE）", len(sub(mid, hp)) * 1000, 0.01, "mm");
      report("頭的方向", qangle_deg(hq, views[0].pose.orientation), 0.01, "deg");
    }

    // 5. 類比與布林
    auto push_input = [&](int h, uint16_t trig, uint16_t grip, uint32_t buttons, int16_t sx, int16_t sy) {
      t.input[h].trigger = trig;
      t.input[h].grip = grip;
      t.input[h].buttons = buttons;
      t.input[h].touches = buttons;
      t.input[h].stick_x = sx;
      t.input[h].stick_y = sy;
      fill(t, mono_ns());
      trk_write(t);
      sync();
    };
    push_input(1, 0, 0, 0, 0, 0);
    push_input(1, 0, 0, 0, 0, 0);
    {
      double e = 0;
      bool thresh_ok = true, changed_ok = true;
      bool prev = false;
      int rises = 0, falls = 0;
      // 扳機 0→1→0 的三角波，每步 1/100
      for (int i = 0; i <= 200; i++) {
        const double x = i <= 100 ? i / 100.0 : (200 - i) / 100.0;
        const uint16_t raw = (uint16_t) std::lround(x * 65535.0);
        push_input(1, raw, 0, 0, 0, 0);
        const auto f = get_f(a_trig, 1);
        const auto b = get_b(a_trig_b, 1);
        e = std::max(e, std::fabs(f.currentState - raw / 65535.0));
        const float xv = (float) raw / 65535.0f;  // runtime 看到的值
        const bool want = prev ? xv >= 0.45f : xv >= 0.55f;
        thresh_ok = thresh_ok && (bool) b.currentState == want;
        changed_ok = changed_ok && (bool) b.changedSinceLastSync == (want != prev);
        changed_ok = changed_ok && (bool) f.changedSinceLastSync == (i != 0);
        if (want && !prev) rises++;
        if (!want && prev) falls++;
        prev = want;
      }
      report("扳機類比值", e, 1e-6, "");
      expect("扳機轉布林：按下 ≥0.55、放開 <0.45（遲滯）", thresh_ok && rises == 1 && falls == 1);
      expect("changedSinceLastSync：只在值改變的那一次 sync 為 true", changed_ok);
      expect("左手不受右手扳機影響", get_f(a_trig, 0).currentState == 0 && !get_b(a_trig_b, 0).currentState);
    }
    {
      push_input(1, 0, 40000, viple_xr::kBtnA | viple_xr::kBtnThumbstick, 16384, -32767);
      const auto v = get_v(a_stick, 1);
      bool ok = std::fabs(v.currentState.x - 16384 / 32767.0) < 1e-6 && std::fabs(v.currentState.y + 1.0) < 1e-6;
      ok = ok && get_b(a_a, 1).currentState && get_b(a_a, 1).changedSinceLastSync && !get_b(a_b, 1).currentState && get_b(a_stick_click, 1).currentState;
      ok = ok && std::fabs(get_f(a_sq, 1).currentState - 40000 / 65535.0) < 1e-6 && get_b(a_sq_b, 1).currentState;
      ok = ok && get_b(a_a, 2).currentState && !get_b(a_a, 0).currentState;  // 不分手＝兩手合併
      expect("搖桿、A、搖桿按下、握把（值與布林）、不分手的合併", ok);
      push_input(1, 0, 40000, viple_xr::kBtnA | viple_xr::kBtnThumbstick, 16384, -32767);
      expect("同樣的值再 sync 一次：changedSinceLastSync=false", !get_b(a_a, 1).changedSinceLastSync && !get_v(a_stick, 1).changedSinceLastSync);
      push_input(0, 0, 0, viple_xr::kBtnB | viple_xr::kBtnMenu, 0, 0);
      expect("左手 Y、選單鍵", get_b(a_b, 0).currentState && get_b(a_menu, 0).currentState && !get_b(a_b, 1).currentState);
      push_input(0, 0, 0, 0, 0, 0);
      push_input(1, 0, 0, 0, 0, 0);
    }

    // 6. 震動：寫進 haptic 檔
    {
      // §REVIEW-1215 R032：haptic 檔改用 O_NOFOLLOW＋fstat 檢查，mmap 失敗時不可解參考 MAP_FAILED（原本先讀 ring->head）
      auto map_haptic = [&]() -> const viple_xr::HapticShm * {
        const int hfd = open((dir + "/haptic").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (hfd < 0) return nullptr;
        struct stat st {};
        if (fstat(hfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid()) {
          close(hfd);
          return nullptr;
        }
        void *p = mmap(nullptr, viple_xr::kTrackMapBytes, PROT_READ, MAP_SHARED, hfd, 0);
        close(hfd);
        return p == MAP_FAILED ? nullptr : (const viple_xr::HapticShm *) p;
      };
      const viple_xr::HapticShm *ring = map_haptic();
      uint64_t before = ring ? ring->head : 0;
      XrHapticVibration hv {XR_TYPE_HAPTIC_VIBRATION};
      hv.duration = 30000000;
      hv.frequency = 170;
      hv.amplitude = 0.6f;
      XrHapticActionInfo hi {XR_TYPE_HAPTIC_ACTION_INFO};
      hi.action = a_haptic;
      hi.subactionPath = hand_path[1];
      CHK(xrApplyHapticFeedback(session, &hi, (const XrHapticBaseHeader *) &hv));
      if (!ring) ring = map_haptic();
      bool ok = ring && ring->magic == viple_xr::kHapticMagic && ring->head == before + 1;
      if (ok) {
        const auto &e = ring->evt[before % viple_xr::kHapticSlots];
        ok = e.device == 2 && e.duration_us == 30000 && e.frequency_hz == 170.0f && std::fabs(e.amplitude - 0.6f) < 1e-6;
      }
      expect("震動：右手 30 ms／170 Hz／0.6 寫進 haptic 檔", ok);
      hi.subactionPath = XR_NULL_PATH;
      CHK(xrStopHapticFeedback(session, &hi));
      expect("停止震動（不分手）：兩手各一筆 duration=0", ring && ring->head == before + 3 && ring->evt[(before + 1) % viple_xr::kHapticSlots].duration_us == 0);
    }

    // 7. 資料過期（0.5 秒沒有新樣本）→ 手把離線＋事件；右手旗標拿掉 → 只有右手離線
    {
      t.flags = viple_xr::kTrkHmd | viple_xr::kTrkLeft;
      t.arrival_ns = mono_ns();
      trk_write(t);
      changed = false;
      sync();
      pump_events(&changed);
      expect("右手沒有追蹤旗標：只有右手離線、送事件", changed && cur_profile(1) == "(null)" && cur_profile(0) != "(null)" && !get_pose_active(a_grip, 1) && get_pose_active(a_grip, 0));
      msleep(600);
      changed = false;
      sync();
      pump_events(&changed);
      expect("0.6 秒沒有新樣本：左手也離線、送事件", changed && cur_profile(0) == "(null)" && locate(sp_grip[0], sp_stage, mono_ns()).l.locationFlags == 0);
    }
    t.session_open = 0;
    trk_write(t);
    printf("RESULT %s (fails=%d)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
  }

  // ── stream ──
  struct Eye {
    XrSwapchain sc;
    std::vector<XrSwapchainImageVulkanKHR> images;
  };

  int stream(int seconds) {
    init_xr_vk();
    init_actions();
    uint32_t n = 0;
    XrViewConfigurationView vcv[2] {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    CHK(xrEnumerateViewConfigurationViews(inst, sys_id, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vcv));
    const uint32_t w = vcv[0].recommendedImageRectWidth, h = vcv[0].recommendedImageRectHeight;
    Eye eyes[2];
    VkCommandPoolCreateInfo pci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = qfi;
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, nullptr, &pool);
    VkCommandBufferAllocateInfo cai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    for (int e = 0; e < 2; e++) {
      XrSwapchainCreateInfo sci {XR_TYPE_SWAPCHAIN_CREATE_INFO};
      sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
      sci.format = VK_FORMAT_R8G8B8A8_SRGB;
      sci.sampleCount = 1;
      sci.width = w;
      sci.height = h;
      sci.faceCount = 1;
      sci.arraySize = 1;
      sci.mipCount = 1;
      CHK(xrCreateSwapchain(session, &sci, &eyes[e].sc));
      CHK(xrEnumerateSwapchainImages(eyes[e].sc, 0, &n, nullptr));
      eyes[e].images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
      CHK(xrEnumerateSwapchainImages(eyes[e].sc, n, &n, (XrSwapchainImageBaseHeader *) eyes[e].images.data()));
      for (auto &img : eyes[e].images) {
        // 填單色（左紅右藍），留在 COLOR_ATTACHMENT_OPTIMAL（runtime 複製時預期的 layout）
        VkImageSubresourceRange range {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange = range;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        const VkClearColorValue col = e == 0 ? VkClearColorValue {{0.5f, 0.1f, 0.1f, 1}} : VkClearColorValue {{0.1f, 0.1f, 0.5f, 1}};
        vkCmdClearColorImage(cb, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &col, 1, &range);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
      }
    }
    vkEndCommandBuffer(cb);
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);

    const int64_t t0 = mono_ns();
    int64_t last_print = 0;
    uint64_t frames = 0;
    bool trig_prev = false;
    while (mono_ns() - t0 < (int64_t) seconds * 1000000000ll) {
      bool changed = false;
      pump_events(&changed);
      if (changed) printf("EVENT profile_changed L=%s R=%s\n", cur_profile(0).c_str(), cur_profile(1).c_str());
      XrFrameState fs {XR_TYPE_FRAME_STATE};
      if (XR_FAILED(xrWaitFrame(session, nullptr, &fs))) {
        msleep(10);
        continue;
      }
      CHK(xrBeginFrame(session, nullptr));
      sync();
      XrViewLocateInfo li {XR_TYPE_VIEW_LOCATE_INFO};
      li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      li.displayTime = fs.predictedDisplayTime;
      li.space = sp_stage;
      XrViewState vs {XR_TYPE_VIEW_STATE};
      XrView views[2] {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      CHK(xrLocateViews(session, &li, &vs, 2, &n, views));
      XrCompositionLayerProjectionView pv[2] {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
      for (int e = 0; e < 2; e++) {
        uint32_t idx;
        CHK(xrAcquireSwapchainImage(eyes[e].sc, nullptr, &idx));
        XrSwapchainImageWaitInfo wi {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        CHK(xrWaitSwapchainImage(eyes[e].sc, &wi));
        CHK(xrReleaseSwapchainImage(eyes[e].sc, nullptr));
        pv[e].pose = views[e].pose;
        pv[e].fov = views[e].fov;
        pv[e].subImage.swapchain = eyes[e].sc;
        pv[e].subImage.imageRect = {{0, 0}, {(int32_t) w, (int32_t) h}};
      }
      XrCompositionLayerProjection layer {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
      layer.space = sp_stage;
      layer.viewCount = 2;
      layer.views = pv;
      const XrCompositionLayerBaseHeader *layers[] = {(const XrCompositionLayerBaseHeader *) &layer};
      XrFrameEndInfo fe {XR_TYPE_FRAME_END_INFO};
      fe.displayTime = fs.predictedDisplayTime;
      fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      fe.layerCount = 1;
      fe.layers = layers;
      CHK(xrEndFrame(session, &fe));
      frames++;

      const bool trig = get_b(a_trig_b, 1).currentState;
      if (trig && !trig_prev) {
        XrHapticVibration hv {XR_TYPE_HAPTIC_VIBRATION};
        hv.duration = 50000000;
        hv.frequency = 160;
        hv.amplitude = 0.8f;
        XrHapticActionInfo hi {XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = a_haptic;
        hi.subactionPath = hand_path[1];
        CHK(xrApplyHapticFeedback(session, &hi, (const XrHapticBaseHeader *) &hv));
        printf("HAPTIC sent (right trigger pressed) t=%.3f\n", (mono_ns() - t0) * 1e-9);
      }
      trig_prev = trig;

      const int64_t now = mono_ns();
      if (now - last_print >= 250000000ll) {
        last_print = now;
        const double ts = (now - t0) * 1e-9;
        const V3 mid = mul(add(v3(views[0].pose.position), v3(views[1].pose.position)), 0.5);
        printf("T %.3f frames=%llu HEAD pos=%.4f,%.4f,%.4f rot=%.4f,%.4f,%.4f,%.4f fovL=%.4f,%.4f,%.4f,%.4f fovR=%.4f,%.4f,%.4f,%.4f ipd_mm=%.2f\n", ts, (unsigned long long) frames,
          mid.x, mid.y, mid.z, views[0].pose.orientation.x, views[0].pose.orientation.y, views[0].pose.orientation.z, views[0].pose.orientation.w,
          std::tan(-views[0].fov.angleLeft), std::tan(views[0].fov.angleRight), std::tan(views[0].fov.angleUp), std::tan(-views[0].fov.angleDown),
          std::tan(-views[1].fov.angleLeft), std::tan(views[1].fov.angleRight), std::tan(views[1].fov.angleUp), std::tan(-views[1].fov.angleDown),
          len(sub(v3(views[1].pose.position), v3(views[0].pose.position))) * 1000);
        for (int hnd = 0; hnd < 2; hnd++) {
          const Loc g = locate(sp_grip[hnd], sp_stage, fs.predictedDisplayTime);
          const auto st = get_v(a_stick, hnd);
          printf("T %.3f %s active=%d flags=0x%x pos=%.4f,%.4f,%.4f rot=%.4f,%.4f,%.4f,%.4f lin=%.4f,%.4f,%.4f ang=%.4f,%.4f,%.4f trig=%.3f trigb=%d sq=%.3f sqb=%d stick=%.3f,%.3f click=%d a=%d b=%d menu=%d\n",
            ts, hnd ? "R" : "L", (int) get_pose_active(a_grip, hnd), (unsigned) g.l.locationFlags, g.l.pose.position.x, g.l.pose.position.y, g.l.pose.position.z,
            g.l.pose.orientation.x, g.l.pose.orientation.y, g.l.pose.orientation.z, g.l.pose.orientation.w, g.v.linearVelocity.x, g.v.linearVelocity.y, g.v.linearVelocity.z,
            g.v.angularVelocity.x, g.v.angularVelocity.y, g.v.angularVelocity.z, get_f(a_trig, hnd).currentState, (int) get_b(a_trig_b, hnd).currentState,
            get_f(a_sq, hnd).currentState, (int) get_b(a_sq_b, hnd).currentState, st.currentState.x, st.currentState.y, (int) get_b(a_stick_click, hnd).currentState,
            (int) get_b(a_a, hnd).currentState, (int) get_b(a_b, hnd).currentState, hnd == 0 ? (int) get_b(a_menu, 0).currentState : 0);
        }
        fflush(stdout);
      }
    }
    printf("DONE frames=%llu\n", (unsigned long long) frames);
    return 0;
  }

  // §VR-HEAD-SMOOTH：--head-replay <a|b|lan> [on|off]
  // 自己扮 server，照 vr_head_replay_data.h 的外插長度在幀時刻寫樣本；正常幀迴圈讀回 VIEW 的位置。
  int head_replay(const char *mode, bool on) {
    const vr_head_replay::row_t *rows = nullptr;
    size_t nrows = 0;
    if (!vr_head_probe::pick_rows(mode, rows, nrows)) return 2;
    const std::string dir = viple_xr::plat::runtime_dir();
    viple_xr::plat::ensure_dir(dir);
    auto *trk = (viple_xr::TrackShm *) viple_xr::plat::map_shared_file(viple_xr::plat::runtime_path("tracking"), viple_xr::kTrackMapBytes, true);
    if (!trk) {
      fprintf(stderr, "head-replay：tracking 共享檔開不了\n");
      return 2;
    }
    viple_xr::TrackShm empty {};
    empty.magic = viple_xr::kTrackMagic;
    empty.version = viple_xr::kTrackVersion;
    vr_head_probe::publish_track(trk, empty);

    init_xr_vk();
    for (int i = 0; i < 100; i++) {
      pump_events();
      msleep(2);
    }
    XrReferenceSpaceCreateInfo rci {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rci.poseInReferenceSpace.orientation.w = 1;
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    XrSpace sp_stage_local = XR_NULL_HANDLE, sp_view_local = XR_NULL_HANDLE;
    CHK(xrCreateReferenceSpace(session, &rci, &sp_stage_local));
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    CHK(xrCreateReferenceSpace(session, &rci, &sp_view_local));

    const viple_xr::StampShm *stamp = (const viple_xr::StampShm *) viple_xr::plat::map_shared_file(viple_xr::plat::runtime_path("stamp"),
                                                                                                  viple_xr::kTrackMapBytes, false);
    vr_head_probe::Accum acc;
    vr_head_probe::Check chk;
    uint64_t writes = 0;
    size_t row_idx = 0;
    const int64_t started = mono_ns();
    while (mono_ns() - started < vr_head_probe::kReplayNs) {
      pump_events();
      XrFrameState fs {XR_TYPE_FRAME_STATE};
      CHK(xrWaitFrame(session, nullptr, &fs));
      CHK(xrBeginFrame(session, nullptr));
      if (acc.ref_ns == 0) acc.ref_ns = fs.predictedDisplayTime;
      const vr_head_replay::row_t &row = rows[row_idx % nrows];
      row_idx++;
      writes++;
      const int64_t sample_ns = fs.predictedDisplayTime - (int64_t) row.extrap_us * 1000ll;
      const viple_xr::TrackShm sm = vr_head_probe::make_sample(fs.predictedDisplayTime, sample_ns, acc.ref_ns, writes, (uint32_t) writes, on, 0.7f, mono_ns());
      vr_head_probe::publish_track(trk, sm);

      XrViewLocateInfo li {XR_TYPE_VIEW_LOCATE_INFO};
      li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      li.displayTime = fs.predictedDisplayTime;
      li.space = sp_stage_local;
      XrViewState vs {XR_TYPE_VIEW_STATE};
      XrView views[2] {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      uint32_t nv = 0;
      CHK(xrLocateViews(session, &li, &vs, 2, &nv, views));
      XrSpaceLocation loc {XR_TYPE_SPACE_LOCATION};
      CHK(xrLocateSpace(sp_view_local, sp_stage_local, fs.predictedDisplayTime, &loc));
      const float mx = (views[0].pose.position.x + views[1].pose.position.x) * 0.5f;
      const float my = (views[0].pose.position.y + views[1].pose.position.y) * 0.5f;
      const float mz = (views[0].pose.position.z + views[1].pose.position.z) * 0.5f;
      if (!(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) || !vr_head_probe::near3(loc.pose.position.x, loc.pose.position.y, loc.pose.position.z, mx, my, mz, 1e-5))
        chk.bad_space++;

      XrFrameEndInfo fe {XR_TYPE_FRAME_END_INFO};
      fe.displayTime = fs.predictedDisplayTime;
      fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      CHK(xrEndFrame(session, &fe));

      if (!stamp)
        stamp = (const viple_xr::StampShm *) viple_xr::plat::map_shared_file(viple_xr::plat::runtime_path("stamp"), viple_xr::kTrackMapBytes, false);
      viple_xr::StampShm st {};
      if (!stamp || !vr_head_probe::read_stamp(stamp, st)) {
        chk.stamp_missing++;
      } else {
        if (!vr_head_probe::near3(st.pos[0], st.pos[1], st.pos[2], loc.pose.position.x, loc.pose.position.y, loc.pose.position.z, 1e-6)) chk.bad_stamp++;
        if (st.tick != chk.frames + 1 || st.sample_id != (uint32_t) writes) chk.bad_tick++;
      }
      acc.add(fs.predictedDisplayTime, loc.pose.position.x, loc.pose.position.y);
      chk.frames++;
    }
    if (acc.ref_ns == 0) return 2;
    acc.print(mode, on);
    const int rc = vr_head_probe::finish_checks(chk);
    CHK(xrDestroySpace(sp_view_local));
    CHK(xrDestroySpace(sp_stage_local));
    xrEndSession(session);
    CHK(xrDestroySession(session));
    CHK(xrDestroyInstance(inst));
    return rc;
  }
}  // namespace

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc >= 2 && !strcmp(argv[1], "--selftest")) return selftest();
  if (argc >= 3 && !strcmp(argv[1], "--stream")) return stream(atoi(argv[2]));
  if (argc >= 3 && !strcmp(argv[1], "--head-replay")) {
    bool on = true;
    if (argc >= 4) {
      if (!strcmp(argv[3], "off")) on = false;
      else if (strcmp(argv[3], "on") != 0) {
        fprintf(stderr, "用法：viple_xr_probe --head-replay <a|b|lan> [on|off]\n");
        return 64;
      }
    }
    return head_replay(argv[2], on);
  }
  fprintf(stderr, "用法：viple_xr_probe --selftest | --stream <秒數> | --head-replay <a|b|lan> [on|off]\n");
  return 64;
}
