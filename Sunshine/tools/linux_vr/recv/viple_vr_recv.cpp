// §LINUX-VR viple_vr_recv —— 擷取通道的測試用接收端（之後這段邏輯搬進 viplestream-server 的 Linux VR 後端）。
// 聽 $XDG_RUNTIME_DIR/viple-vr/capture.sock，收下 runtime（libviple_openxr.so）交來的可匯出影像，
// 在同一張卡上用 CUDA 匯入 → 轉 NV12 → NVENC 編成 HEVC，寫到檔案。協定見 ../runtime/viple_xr_proto.h。
// CUDA／NVENC 的載入方式沿用 P0 探針（dlopen，不需要 CUDA SDK）。
//
// 用法：viple_vr_recv [--out DIR] [--bitrate Mbps] [--fps N] [--seconds N] [--ptx bgra2nv12.ptx]

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

#include <ffnvcodec/dynlink_cuda.h>
#include <ffnvcodec/nvEncodeAPI.h>

#ifndef CUDA_ARRAY3D_SURFACE_LDST
  #define CUDA_ARRAY3D_SURFACE_LDST 0x02
#endif
#ifndef CUDA_EXTERNAL_MEMORY_DEDICATED
  #define CUDA_EXTERNAL_MEMORY_DEDICATED 0x1
#endif

// ───────────────────────── 共用小工具

static uint64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void sleep_until_ns(uint64_t t) {
  timespec ts;
  ts.tv_sec = t / 1000000000ull;
  ts.tv_nsec = t % 1000000000ull;
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

static std::mutex g_log_mtx;

static void logf(const char *fmt, ...) {
  std::lock_guard<std::mutex> lk(g_log_mtx);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stdout, fmt, ap);
  va_end(ap);
  fflush(stdout);
}

[[noreturn]] static void die(const char *fmt, ...) {
  {
    std::lock_guard<std::mutex> lk(g_log_mtx);
    fprintf(stdout, "[VIPLE-VR-RECV] FATAL ");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fprintf(stdout, "\n");
    fflush(stdout);
  }
  _exit(2);
}

struct Stats {
  double avg = 0, p50 = 0, p95 = 0, p99 = 0, max = 0;
  size_t n = 0;
};

static Stats stats_of(std::vector<double> v) {
  Stats s;
  s.n = v.size();
  if (v.empty()) return s;
  std::sort(v.begin(), v.end());
  double sum = 0;
  for (double x : v) sum += x;
  s.avg = sum / v.size();
  auto pct = [&](double p) { return v[std::min(v.size() - 1, (size_t) (p * (v.size() - 1) + 0.5))]; };
  s.p50 = pct(0.50);
  s.p95 = pct(0.95);
  s.p99 = pct(0.99);
  s.max = v.back();
  return s;
}

static void print_stats(const char *tag, const char *name, const std::vector<double> &v) {
  Stats s = stats_of(v);
  logf("%s %s n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f (ms)\n", tag, name, s.n, s.avg, s.p50, s.p95, s.p99, s.max);
}

#define VK_CHECK(x) \
  do { \
    VkResult _r = (x); \
    if (_r != VK_SUCCESS) die("%s 失敗：VkResult=%d (%s:%d)", #x, (int) _r, __FILE__, __LINE__); \
  } while (0)

static ssize_t recv_with_fds(int sock, void *buf, size_t len, std::vector<int> &fds, size_t max_fds) {
  msghdr msg {};
  iovec iov {buf, len};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  std::vector<char> ctrl(CMSG_SPACE(sizeof(int) * max_fds));
  msg.msg_control = ctrl.data();
  msg.msg_controllen = ctrl.size();
  ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  if (n <= 0) return n;
  for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      size_t cnt = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      int *p = (int *) CMSG_DATA(c);
      for (size_t i = 0; i < cnt; ++i) fds.push_back(p[i]);
    }
  }
  return n;
}

static std::vector<char> read_file(const std::string &path) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) die("讀不到 %s：%s", path.c_str(), strerror(errno));
  std::vector<char> d;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
  fclose(f);
  return d;
}

// ───────────────────────── CUDA（dlopen） ─────────────────────────

typedef unsigned long long CUsurfObject_t;
typedef CUresult CUDAAPI tcuSurfObjectCreate(CUsurfObject_t *, const CUDA_RESOURCE_DESC *);
typedef CUresult CUDAAPI tcuSurfObjectDestroy(CUsurfObject_t);
typedef CUresult CUDAAPI tcuDeviceGetPCIBusId(char *, int, CUdevice);
typedef CUresult CUDAAPI tcuMemGetInfo(size_t *, size_t *);

struct Cu {
  void *lib = nullptr;
  tcuInit *cuInit;
  tcuDeviceGetCount *cuDeviceGetCount;
  tcuDeviceGet *cuDeviceGet;
  tcuDeviceGetName *cuDeviceGetName;
  tcuDeviceGetUuid *cuDeviceGetUuid;
  tcuDeviceGetPCIBusId *cuDeviceGetPCIBusId;
  tcuCtxCreate_v2 *cuCtxCreate;
  tcuCtxDestroy_v2 *cuCtxDestroy;
  tcuCtxPushCurrent_v2 *cuCtxPushCurrent;
  tcuCtxPopCurrent_v2 *cuCtxPopCurrent;
  tcuMemAlloc_v2 *cuMemAlloc;
  tcuMemAllocPitch_v2 *cuMemAllocPitch;
  tcuMemFree_v2 *cuMemFree;
  tcuMemcpyDtoH_v2 *cuMemcpyDtoH;
  tcuMemGetInfo *cuMemGetInfo;
  tcuStreamCreate *cuStreamCreate;
  tcuStreamSynchronize *cuStreamSynchronize;
  tcuModuleLoadData *cuModuleLoadData;
  tcuModuleGetFunction *cuModuleGetFunction;
  tcuLaunchKernel *cuLaunchKernel;
  tcuGetErrorName *cuGetErrorName;
  tcuImportExternalMemory *cuImportExternalMemory;
  tcuDestroyExternalMemory *cuDestroyExternalMemory;
  tcuExternalMemoryGetMappedMipmappedArray *cuExternalMemoryGetMappedMipmappedArray;
  tcuMipmappedArrayGetLevel *cuMipmappedArrayGetLevel;
  tcuMipmappedArrayDestroy *cuMipmappedArrayDestroy;
  tcuImportExternalSemaphore *cuImportExternalSemaphore;
  tcuWaitExternalSemaphoresAsync *cuWaitExternalSemaphoresAsync;
  tcuSignalExternalSemaphoresAsync *cuSignalExternalSemaphoresAsync;
  tcuSurfObjectCreate *cuSurfObjectCreate;
  tcuSurfObjectDestroy *cuSurfObjectDestroy;
} cu;

static void cu_load() {
  cu.lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!cu.lib) die("dlopen libcuda.so.1 失敗：%s", dlerror());
#define L(field, sym) \
  do { \
    *(void **) &cu.field = dlsym(cu.lib, sym); \
    if (!cu.field) die("libcuda 缺符號 %s", sym); \
  } while (0)
  L(cuInit, "cuInit");
  L(cuDeviceGetCount, "cuDeviceGetCount");
  L(cuDeviceGet, "cuDeviceGet");
  L(cuDeviceGetName, "cuDeviceGetName");
  L(cuDeviceGetUuid, "cuDeviceGetUuid");
  L(cuDeviceGetPCIBusId, "cuDeviceGetPCIBusId");
  L(cuCtxCreate, "cuCtxCreate_v2");
  L(cuCtxDestroy, "cuCtxDestroy_v2");
  L(cuCtxPushCurrent, "cuCtxPushCurrent_v2");
  L(cuCtxPopCurrent, "cuCtxPopCurrent_v2");
  L(cuMemAlloc, "cuMemAlloc_v2");
  L(cuMemAllocPitch, "cuMemAllocPitch_v2");
  L(cuMemFree, "cuMemFree_v2");
  L(cuMemcpyDtoH, "cuMemcpyDtoH_v2");
  L(cuMemGetInfo, "cuMemGetInfo_v2");
  L(cuStreamCreate, "cuStreamCreate");
  L(cuStreamSynchronize, "cuStreamSynchronize");
  L(cuModuleLoadData, "cuModuleLoadData");
  L(cuModuleGetFunction, "cuModuleGetFunction");
  L(cuLaunchKernel, "cuLaunchKernel");
  L(cuGetErrorName, "cuGetErrorName");
  L(cuImportExternalMemory, "cuImportExternalMemory");
  L(cuDestroyExternalMemory, "cuDestroyExternalMemory");
  L(cuExternalMemoryGetMappedMipmappedArray, "cuExternalMemoryGetMappedMipmappedArray");
  L(cuMipmappedArrayGetLevel, "cuMipmappedArrayGetLevel");
  L(cuMipmappedArrayDestroy, "cuMipmappedArrayDestroy");
  L(cuImportExternalSemaphore, "cuImportExternalSemaphore");
  L(cuWaitExternalSemaphoresAsync, "cuWaitExternalSemaphoresAsync");
  L(cuSignalExternalSemaphoresAsync, "cuSignalExternalSemaphoresAsync");
  L(cuSurfObjectCreate, "cuSurfObjectCreate");
  L(cuSurfObjectDestroy, "cuSurfObjectDestroy");
#undef L
}

#define CU_CHECK(x) \
  do { \
    CUresult _r = (x); \
    if (_r != CUDA_SUCCESS) { \
      const char *_n = "?"; \
      cu.cuGetErrorName(_r, &_n); \
      die("%s 失敗：%s (%d) (%s:%d)", #x, _n, (int) _r, __FILE__, __LINE__); \
    } \
  } while (0)

static std::string uuid_hex(const uint8_t *u) {
  char b[40];
  snprintf(b, sizeof b, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
  return b;
}

// ───────────────────────── NVENC（dlopen） ─────────────────────────

static NV_ENCODE_API_FUNCTION_LIST g_nv {};

static void nvenc_load() {
  void *lib = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) die("dlopen libnvidia-encode.so.1 失敗：%s", dlerror());
  typedef NVENCSTATUS(NVENCAPI * PCreate)(NV_ENCODE_API_FUNCTION_LIST *);
  PCreate create = (PCreate) dlsym(lib, "NvEncodeAPICreateInstance");
  if (!create) die("缺 NvEncodeAPICreateInstance");
  g_nv.version = NV_ENCODE_API_FUNCTION_LIST_VER;
  NVENCSTATUS st = create(&g_nv);
  if (st != NV_ENC_SUCCESS) die("NvEncodeAPICreateInstance=%d", (int) st);
}

#define NV_CHECK(x) \
  do { \
    NVENCSTATUS _s = (x); \
    if (_s != NV_ENC_SUCCESS) die("%s 失敗：NVENCSTATUS=%d (%s:%d)", #x, (int) _s, __FILE__, __LINE__); \
  } while (0)

static void *nvenc_open(CUcontext ctx) {
  NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS p {};
  p.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
  p.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
  p.device = ctx;
  p.apiVersion = NVENCAPI_VERSION;
  void *enc = nullptr;
  NV_CHECK(g_nv.nvEncOpenEncodeSessionEx(&p, &enc));
  return enc;
}

static int nvenc_cap(void *enc, NV_ENC_CAPS cap) {
  NV_ENC_CAPS_PARAM cp {};
  cp.version = NV_ENC_CAPS_PARAM_VER;
  cp.capsToQuery = cap;
  int v = -1;
  if (g_nv.nvEncGetEncodeCaps(enc, NV_ENC_CODEC_HEVC_GUID, &cp, &v) != NV_ENC_SUCCESS) return -1;
  return v;
}


#include <sys/stat.h>
#include <sys/un.h>
#include <poll.h>
#include "../runtime/viple_xr_proto.h"

using namespace viple_xr;

struct RecvOpts {
  std::string out = ".";
  std::string ptx = "bgra2nv12.ptx";
  int bitrate_mbps = 100;
  int fps = 90;
  int seconds = 0;
};

struct Enc {
  void *enc = nullptr;
  NV_ENC_CREATE_BITSTREAM_BUFFER cbb {};
  NV_ENC_REGISTER_RESOURCE rr {};
  CUdeviceptr nv12 = 0;
  size_t pitch = 0;
  uint32_t w = 0, h = 0;
};

static void enc_open(Enc &E, CUcontext ctx, uint32_t w, uint32_t h, const RecvOpts &o) {
  E.w = w;
  E.h = h;
  CU_CHECK(cu.cuMemAllocPitch(&E.nv12, &E.pitch, w, h * 3 / 2, 16));
  E.enc = nvenc_open(ctx);
  NV_ENC_PRESET_CONFIG pc {};
  pc.version = NV_ENC_PRESET_CONFIG_VER;
  pc.presetCfg.version = NV_ENC_CONFIG_VER;
  NV_CHECK(g_nv.nvEncGetEncodePresetConfigEx(E.enc, NV_ENC_CODEC_HEVC_GUID, NV_ENC_PRESET_P1_GUID, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc));
  NV_ENC_CONFIG cfg = pc.presetCfg;
  cfg.version = NV_ENC_CONFIG_VER;
  cfg.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
  cfg.gopLength = NVENC_INFINITE_GOPLENGTH;
  cfg.frameIntervalP = 1;
  cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
  cfg.rcParams.averageBitRate = (uint32_t) o.bitrate_mbps * 1000000u;
  cfg.rcParams.maxBitRate = cfg.rcParams.averageBitRate;
  cfg.rcParams.vbvBufferSize = cfg.rcParams.averageBitRate / o.fps;
  cfg.rcParams.vbvInitialDelay = cfg.rcParams.vbvBufferSize;
  auto &hc = cfg.encodeCodecConfig.hevcConfig;
  hc.repeatSPSPPS = 1;
  hc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
  hc.chromaFormatIDC = 1;
  hc.maxNumRefFramesInDPB = 5;
  hc.numRefL0 = NV_ENC_NUM_REF_FRAMES_1;
  NV_ENC_INITIALIZE_PARAMS ip {};
  ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
  ip.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
  ip.presetGUID = NV_ENC_PRESET_P1_GUID;
  ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
  ip.encodeWidth = ip.darWidth = ip.maxEncodeWidth = w;
  ip.encodeHeight = ip.darHeight = ip.maxEncodeHeight = h;
  ip.frameRateNum = o.fps;
  ip.frameRateDen = 1;
  ip.enablePTD = 1;
  ip.encodeConfig = &cfg;
  NV_CHECK(g_nv.nvEncInitializeEncoder(E.enc, &ip));
  E.cbb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
  NV_CHECK(g_nv.nvEncCreateBitstreamBuffer(E.enc, &E.cbb));
  E.rr.version = NV_ENC_REGISTER_RESOURCE_VER;
  E.rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
  E.rr.width = w;
  E.rr.height = h;
  E.rr.pitch = (uint32_t) E.pitch;
  E.rr.resourceToRegister = (void *) E.nv12;
  E.rr.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
  E.rr.bufferUsage = NV_ENC_INPUT_IMAGE;
  NV_CHECK(g_nv.nvEncRegisterResource(E.enc, &E.rr));
}

static void enc_close(Enc &E) {
  if (!E.enc) return;
  g_nv.nvEncUnregisterResource(E.enc, E.rr.registeredResource);
  g_nv.nvEncDestroyBitstreamBuffer(E.enc, E.cbb.bitstreamBuffer);
  g_nv.nvEncDestroyEncoder(E.enc);
  cu.cuMemFree(E.nv12);
  E = Enc {};
}

// 一條連線（＝一個遊戲行程的一個 session）
static void serve(int sock, const RecvOpts &o, const std::vector<char> &ptx, uint64_t deadline_ns) {
  CUcontext ctx = nullptr;
  CUmodule mod = nullptr;
  CUfunction fn = nullptr;
  CUstream stream = nullptr;
  CUsurfObject_t surf[kSlots] {};
  CUexternalMemory ext_mem[kSlots] {};
  CUmipmappedArray mip_arr[kSlots] {};
  InitMsg init {};
  bool have_init = false;
  Enc E;
  FILE *fo = nullptr;
  // §REVIEW-1215 R032：保存每個 slot 的 CUDA external memory／mipmapped array／surface，後續 InitMsg 重建擷取環或
  // serve 收尾時依序釋放，避免每次重建都洩漏 3 份資源。
  auto release_slots = [&]() {
    for (int s = 0; s < kSlots; ++s) {
      if (surf[s]) {
        cu.cuSurfObjectDestroy(surf[s]);
        surf[s] = 0;
      }
      if (mip_arr[s]) {
        cu.cuMipmappedArrayDestroy(mip_arr[s]);
        mip_arr[s] = nullptr;
      }
      if (ext_mem[s]) {
        cu.cuDestroyExternalMemory(ext_mem[s]);
        ext_mem[s] = nullptr;
      }
    }
  };
  uint64_t frames = 0, bytes = 0, last_frames = 0, last_bytes = 0, tick_gaps = 0, last_tick = 0;
  uint64_t last_stat = now_ns();
  double sum_copy = 0, sum_conv = 0, sum_enc = 0;
  int segment = 0;

  for (;;) {
    if (deadline_ns && now_ns() > deadline_ns) break;
    pollfd pfd {sock, POLLIN, 0};
    if (poll(&pfd, 1, 500) <= 0) continue;
    union {
      InitMsg i;
      FrameMsg f;
    } buf;
    std::vector<int> fds;
    // §REVIEW-1215 R032：SCM_RIGHTS 收到的 FD 只有在 InitMsg 成功匯入 CUDA 時才轉移所有權；
    // 其餘路徑（FrameMsg、magic 不符、未知長度）離開作用域時一定要 close，避免重複送出耗盡 FD。
    struct FdCloser {
      std::vector<int> &v;
      ~FdCloser() {
        for (int fd : v) ::close(fd);
      }
    } fd_closer {fds};
    ssize_t n = recv_with_fds(sock, &buf, sizeof buf, fds, 8);
    if (n <= 0) {
      logf("[VIPLE-VR-RECV] 對端關閉（%zd）\n", n);
      break;
    }
    if (n == (ssize_t) sizeof(InitMsg) && buf.i.magic == kProtoMagic) {
      if ((int) fds.size() != kSlots) die("InitMsg 帶了 %zu 個 FD（預期 %d）", fds.size(), kSlots);
      release_slots();  // §REVIEW-1215 R032：同一條連線後續 InitMsg 先釋放舊的 CUDA 資源再匯入新的
      init = buf.i;
      if (!ctx) {
        int cnt = 0;
        CU_CHECK(cu.cuDeviceGetCount(&cnt));
        CUdevice dev = -1;
        int idx = -1;
        for (int i = 0; i < cnt; ++i) {
          CUdevice d;
          cu.cuDeviceGet(&d, i);
          CUuuid uu;
          cu.cuDeviceGetUuid(&uu, d);
          if (!memcmp(uu.bytes, init.device_uuid, 16)) {
            dev = d;
            idx = i;
          }
        }
        if (dev < 0) die("Vulkan uuid %s 對不到 CUDA 裝置", uuid_hex(init.device_uuid).c_str());
        CU_CHECK(cu.cuCtxCreate(&ctx, 0, dev));  // 建立後就是這條執行緒的 current context
        CU_CHECK(cu.cuModuleLoadData(&mod, ptx.data()));
        CU_CHECK(cu.cuModuleGetFunction(&fn, mod, "bgra_to_nv12"));
        CU_CHECK(cu.cuStreamCreate(&stream, 1));
        logf("[VIPLE-VR-RECV] 遊戲 pid=%u 在 cuda%d（uuid %s）\n", init.pid, idx, uuid_hex(init.device_uuid).c_str());
      }
      for (int s = 0; s < kSlots; ++s) {
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd {};
        hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
        hd.handle.fd = fds[s];
        hd.size = init.alloc_size[s];
        hd.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
        CUexternalMemory em;
        // §REVIEW-1215 R032：成功後 FD 所有權歸 CUDA（與 Sunshine/src/platform/linux/nvenc_cuda.cpp 相同：失敗才 close）；不可再關
        CU_CHECK(cu.cuImportExternalMemory(&em, &hd));
        ext_mem[s] = em;
        CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC md {};
        md.arrayDesc.Width = init.width;
        md.arrayDesc.Height = init.height;
        md.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
        md.arrayDesc.NumChannels = 4;
        md.arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST;
        md.numLevels = 1;
        CUmipmappedArray mip;
        CU_CHECK(cu.cuExternalMemoryGetMappedMipmappedArray(&mip, em, &md));
        mip_arr[s] = mip;
        CUarray arr;
        CU_CHECK(cu.cuMipmappedArrayGetLevel(&arr, mip, 0));
        CUDA_RESOURCE_DESC rd {};
        rd.resType = CU_RESOURCE_TYPE_ARRAY;
        rd.res.array.hArray = arr;
        CU_CHECK(cu.cuSurfObjectCreate(&surf[s], &rd));
      }
      fds.clear();  // 移交給 CUDA（上面的失敗由 die→_exit 收尾），FdCloser 不再關這些 FD
      enc_close(E);
      enc_open(E, ctx, init.width, init.height, o);
      if (fo) fclose(fo);
      char path[512];
      snprintf(path, sizeof path, "%s/cap_%d_%ux%u.hevc", o.out.c_str(), segment++, init.width, init.height);
      fo = fopen(path, "wb");
      have_init = true;
      logf("[VIPLE-VR-RECV] epoch=%u %ux%u（每眼寬 %u）vk_format=%u → NVENC HEVC %d Mbps，輸出 %s\n", init.epoch, init.width, init.height, init.eye_width, init.vk_format, o.bitrate_mbps, path);
      continue;
    }
    if (n != (ssize_t) sizeof(FrameMsg) || !have_init) {
      if (!fds.empty()) logf("[VIPLE-VR-RECV] 非 InitMsg 訊息帶了 %zu 個 FD，視為協定錯誤並關閉\n", fds.size());
      logf("[VIPLE-VR-RECV] 不認得的訊息（%zd bytes）\n", n);
      continue;
    }
    if (!fds.empty()) {
      logf("[VIPLE-VR-RECV] FrameMsg 帶了 %zu 個 FD，視為協定錯誤並關閉\n", fds.size());
      continue;
    }
    const FrameMsg fm = buf.f;
    if (fm.epoch != init.epoch || fm.slot >= (uint32_t) kSlots) continue;
    const uint64_t t_recv = now_ns();
    int w = (int) init.width, h = (int) init.height, p = (int) E.pitch;
    int bgr = init.vk_format == 44 ? 1 : 0;  // VK_FORMAT_B8G8R8A8_UNORM
    CUdeviceptr yp = E.nv12, uvp = E.nv12 + E.pitch * init.height;
    void *args[] = {&surf[fm.slot], &yp, &uvp, &p, &w, &h, &bgr};
    CU_CHECK(cu.cuLaunchKernel(fn, (init.width / 2 + 15) / 16, (init.height / 2 + 15) / 16, 1, 16, 16, 1, 0, stream, args, nullptr));
    CU_CHECK(cu.cuStreamSynchronize(stream));
    const uint64_t t_conv = now_ns();
    // 轉完 NV12 就不再需要那個 slot：先回 ack，讓 runtime 可以重用
    AckMsg ack {fm.epoch, fm.slot};
    send(sock, &ack, sizeof ack, MSG_NOSIGNAL);

    NV_ENC_MAP_INPUT_RESOURCE mi {};
    mi.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mi.registeredResource = E.rr.registeredResource;
    NV_CHECK(g_nv.nvEncMapInputResource(E.enc, &mi));
    NV_ENC_PIC_PARAMS pp {};
    pp.version = NV_ENC_PIC_PARAMS_VER;
    pp.inputBuffer = mi.mappedResource;
    pp.bufferFmt = mi.mappedBufferFmt;
    pp.inputWidth = init.width;
    pp.inputHeight = init.height;
    pp.inputPitch = (uint32_t) E.pitch;
    pp.outputBitstream = E.cbb.bitstreamBuffer;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.inputTimeStamp = fm.tick;
    NV_CHECK(g_nv.nvEncEncodePicture(E.enc, &pp));
    NV_ENC_LOCK_BITSTREAM lb {};
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = E.cbb.bitstreamBuffer;
    NV_CHECK(g_nv.nvEncLockBitstream(E.enc, &lb));
    const uint64_t t_end = now_ns();
    if (fo) fwrite(lb.bitstreamBufferPtr, 1, lb.bitstreamSizeInBytes, fo);
    bytes += lb.bitstreamSizeInBytes;
    NV_CHECK(g_nv.nvEncUnlockBitstream(E.enc, E.cbb.bitstreamBuffer));
    NV_CHECK(g_nv.nvEncUnmapInputResource(E.enc, mi.mappedResource));

    if (frames && fm.tick != last_tick + 1) tick_gaps += fm.tick - last_tick - 1;
    last_tick = fm.tick;
    ++frames;
    sum_copy += (fm.t_ready_ns - fm.t_submit_ns) / 1e6;
    sum_conv += (t_conv - t_recv) / 1e6;
    sum_enc += (t_end - t_conv) / 1e6;
    if (t_end - last_stat >= 5000000000ull) {
      const double n2 = (double) (frames - last_frames), secs = (t_end - last_stat) / 1e9;
      logf("[VIPLE-VR-RECV] frames=%" PRIu64 " fps=%.1f 碼率=%.1fMbps 複製=%.2fms 轉NV12=%.2fms 編碼=%.2fms 漏幀=%" PRIu64 "\n", frames, n2 / secs,
           (bytes - last_bytes) * 8 / secs / 1e6, sum_copy / n2, sum_conv / n2, sum_enc / n2, tick_gaps);
      last_stat = t_end;
      last_frames = frames;
      last_bytes = bytes;
      sum_copy = sum_conv = sum_enc = 0;
    }
  }
  if (fo) fclose(fo);
  enc_close(E);
  release_slots();  // §REVIEW-1215 R032：serve 結束時也釋放所有 CUDA external memory／mipmapped array／surface
  logf("[VIPLE-VR-RECV] 這條連線共 %" PRIu64 " 幀、%.1f MB、漏幀 %" PRIu64 "\n", frames, bytes / 1e6, tick_gaps);
  // CUDA context／module／stream 隨行程結束釋放（測試工具一次只服務一個 session）
}

int main(int argc, char **argv) {
  RecvOpts o;
  auto usage = [] {
    printf("usage: viple_vr_recv [--out DIR] [--bitrate Mbps] [--fps N] [--seconds N] [--ptx FILE]\n");
    return 2;
  };
  auto parse_int = [](const char *s, int *out) -> bool {
    if (!s || !*s) return false;
    errno = 0;
    char *end = nullptr;
    const long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < INT_MIN || v > INT_MAX) return false;
    *out = (int) v;
    return true;
  };
  bool bad_opt = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--out") {
      const char *v = next();
      if (!*v) bad_opt = true;
      else o.out = v;
    } else if (a == "--ptx") {
      const char *v = next();
      if (!*v) bad_opt = true;
      else o.ptx = v;
    } else if (a == "--bitrate") {
      if (!parse_int(next(), &o.bitrate_mbps)) bad_opt = true;
    } else if (a == "--fps") {
      if (!parse_int(next(), &o.fps)) bad_opt = true;
    } else if (a == "--seconds") {
      if (!parse_int(next(), &o.seconds)) bad_opt = true;
    } else {
      return usage();
    }
  }
  // §REVIEW-1215 R032：--fps 0 會讓 enc_open 的 averageBitRate / o.fps 除以零（SIGFPE）；其他非正數／超界值也一併拒絕
  if (bad_opt || o.bitrate_mbps <= 0 || o.bitrate_mbps > 10000 || o.fps <= 0 || o.fps > 1000 || o.seconds < 0) return usage();
  std::vector<char> ptx = read_file(o.ptx);
  ptx.push_back(0);
  cu_load();
  CU_CHECK(cu.cuInit(0));
  nvenc_load();

  const char *xdg = getenv("XDG_RUNTIME_DIR");
  // §REVIEW-1213 M9：沒有 XDG_RUNTIME_DIR 時用每個 uid 一個目錄（與 server、runtime 相同的規則）
  std::string dir = (xdg && xdg[0]) ? std::string(xdg) + "/" + kSocketDir : std::string("/tmp/") + kSocketDir + "-" + std::to_string((unsigned long) getuid());
  // §REVIEW-1215 R032（待確認第 3 項）：mkdir 失敗不可忽略；確認目錄存在、是同 uid 的目錄且沒有開放其他帳號權限
  if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) die("建立 %s 失敗：%s", dir.c_str(), strerror(errno));
  {
    struct stat dst {};
    if (lstat(dir.c_str(), &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != getuid() || (dst.st_mode & 077) != 0) {
      die("擷取 socket 目錄 %s 不安全（必須是自己擁有、權限 0700 的目錄）", dir.c_str());
    }
  }
  sockaddr_un addr {};
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/%s", dir.c_str(), kSocketName);
  unlink(addr.sun_path);
  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (ls < 0 || bind(ls, (sockaddr *) &addr, sizeof addr) != 0 || listen(ls, 1) != 0) die("聽 %s 失敗：%s", addr.sun_path, strerror(errno));
  chmod(addr.sun_path, 0600);
  logf("[VIPLE-VR-RECV] 等待 runtime 連線：%s\n", addr.sun_path);
  const uint64_t deadline = o.seconds > 0 ? now_ns() + (uint64_t) o.seconds * 1000000000ull : 0;
  for (;;) {
    pollfd pfd {ls, POLLIN, 0};
    if (poll(&pfd, 1, 500) <= 0) {
      if (deadline && now_ns() > deadline) break;
      continue;
    }
    int c = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) continue;
    {
      struct ucred cred {};
      socklen_t clen = sizeof(cred);
      if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || clen != sizeof(cred) || cred.uid != getuid()) {
        logf("[VIPLE-VR-RECV] 拒絕不同帳號的連線\n");
        close(c);
        continue;
      }
    }
    logf("[VIPLE-VR-RECV] runtime 已連線\n");
    serve(c, o, ptx, deadline);
    close(c);
    break;  // 一次一個 session：CUDA context 不重用
  }
  unlink(addr.sun_path);
  return 0;
}
