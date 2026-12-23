// SPDX-License-Identifier: GPL-3.0-only
// 接收端：把 runtime／合成程式匯出的擷取環用 CUDA 匯入，讀條碼，轉 NV12，NVENC HEVC。
//   --mode sbs  既有 VXR1 協定（一張卡、左右並排、一個 CUDA context、一個 NVENC）
//   --mode dual VXR2 協定（兩張卡各一個 context、各一個 NVENC，像素不跨卡）
//   --mode vxr1x2 兩條 VXR1 連線（capture.sock），InitMsg.reserved 帶 layout=SeparateEyes 與眼別，各帶自己的 device_uuid；
//                 左眼在 uuid 對到的 CUDA 卡、右眼在另一張，依 tick 配對，量兩路就緒時間差
// 不寫 HEVC 檔（避免磁碟把編碼時間拖長）。數字印到 stdout 與 --out/recv_summary.txt。
#include <vulkan/vulkan.h>

#include <ffnvcodec/dynlink_cuda.h>
#include <ffnvcodec/nvEncodeAPI.h>

#ifndef CUDA_ARRAY3D_SURFACE_LDST
  #define CUDA_ARRAY3D_SURFACE_LDST 0x02
#endif
#ifndef CUDA_EXTERNAL_MEMORY_DEDICATED
  #define CUDA_EXTERNAL_MEMORY_DEDICATED 0x1
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../common/viple_vr_ipc.h"
#include "../runtime/viple_xr_proto.h"
#include "viple_dual_proto.h"

using viple_xr::kSlots;

static uint64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static std::mutex g_log_mu;
static void logf(const char *fmt, ...) {
  std::lock_guard lk(g_log_mu);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stdout, fmt, ap);
  va_end(ap);
  fputc('\n', stdout);
  fflush(stdout);
}

[[noreturn]] static void die(const char *fmt, ...) {
  std::lock_guard lk(g_log_mu);
  fprintf(stdout, "[EYE-RECV-FATAL] ");
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stdout, fmt, ap);
  va_end(ap);
  fputc('\n', stdout);
  fflush(stdout);
  _exit(2);
}

struct Stat {
  double avg = 0, p50 = 0, p95 = 0, p99 = 0, max = 0;
  size_t n = 0;
};

static Stat stat_of(std::vector<double> v) {
  Stat s;
  s.n = v.size();
  if (v.empty()) return s;
  std::sort(v.begin(), v.end());
  double sum = 0;
  for (double x : v) sum += x;
  s.avg = sum / (double) v.size();
  auto pct = [&](double p) { return v[std::min(v.size() - 1, (size_t) (p * (v.size() - 1) + 0.5))]; };
  s.p50 = pct(0.50);
  s.p95 = pct(0.95);
  s.p99 = pct(0.99);
  s.max = v.back();
  return s;
}

static void fmt_stat(char *b, size_t n, const char *name, const std::vector<double> &v) {
  Stat s = stat_of(v);
  snprintf(b, n, "%s n=%zu avg=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f", name, s.n, s.avg, s.p50, s.p95, s.p99, s.max);
}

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
  const size_t old_fds = fds.size();
  for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      size_t cnt = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      int *p = (int *) CMSG_DATA(c);
      for (size_t i = 0; i < cnt; i++) fds.push_back(p[i]);
    }
  }
  // §REVIEW-1215 R030：超過緩衝區的訊息會被截斷，不可把殘缺內容當成合法 InitMsg；關掉已收到的 fd 並丟棄整則
  if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) {
    for (size_t i = old_fds; i < fds.size(); i++) close(fds[i]);
    fds.resize(old_fds);
    errno = EMSGSIZE;
    return -1;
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
  d.push_back(0);
  return d;
}

static uint64_t want_code(uint64_t tick, uint32_t eye) {
  return (0x5650ull << 48) | ((uint64_t) eye << 40) | (tick & 0xFFFFFFFFFFull);
}

// ───────────────────────── CUDA／NVENC ─────────────────────────

typedef unsigned long long CUsurfObject_t;
typedef CUresult CUDAAPI tcuSurfObjectCreate(CUsurfObject_t *, const CUDA_RESOURCE_DESC *);

struct Cu {
  void *lib = nullptr;
  tcuInit *cuInit;
  tcuDeviceGetCount *cuDeviceGetCount;
  tcuDeviceGet *cuDeviceGet;
  tcuDeviceGetUuid *cuDeviceGetUuid;
  tcuCtxCreate_v2 *cuCtxCreate;
  tcuCtxDestroy_v2 *cuCtxDestroy;
  tcuCtxPushCurrent_v2 *cuCtxPushCurrent;
  tcuMemAlloc_v2 *cuMemAlloc;
  tcuMemAllocPitch_v2 *cuMemAllocPitch;
  tcuMemFree_v2 *cuMemFree;
  tcuMemcpyDtoH_v2 *cuMemcpyDtoH;
  tcuStreamCreate *cuStreamCreate;
  tcuStreamSynchronize *cuStreamSynchronize;
  tcuModuleLoadData *cuModuleLoadData;
  tcuModuleGetFunction *cuModuleGetFunction;
  tcuLaunchKernel *cuLaunchKernel;
  tcuGetErrorName *cuGetErrorName;
  tcuImportExternalMemory *cuImportExternalMemory;
  tcuExternalMemoryGetMappedMipmappedArray *cuExternalMemoryGetMappedMipmappedArray;
  tcuMipmappedArrayGetLevel *cuMipmappedArrayGetLevel;
  tcuSurfObjectCreate *cuSurfObjectCreate;
} cu;

static void cu_load() {
  cu.lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!cu.lib) die("dlopen libcuda.so.1 失敗：%s", dlerror());
#define L(field, sym) \
  do { \
    *(void **) &cu.field = dlsym(cu.lib, sym); \
    if (!cu.field) die("libcuda 缺 %s", sym); \
  } while (0)
  L(cuInit, "cuInit");
  L(cuDeviceGetCount, "cuDeviceGetCount");
  L(cuDeviceGet, "cuDeviceGet");
  L(cuDeviceGetUuid, "cuDeviceGetUuid");
  L(cuCtxCreate, "cuCtxCreate_v2");
  L(cuCtxDestroy, "cuCtxDestroy_v2");
  L(cuCtxPushCurrent, "cuCtxPushCurrent_v2");
  L(cuMemAlloc, "cuMemAlloc_v2");
  L(cuMemAllocPitch, "cuMemAllocPitch_v2");
  L(cuMemFree, "cuMemFree_v2");
  L(cuMemcpyDtoH, "cuMemcpyDtoH_v2");
  L(cuStreamCreate, "cuStreamCreate");
  L(cuStreamSynchronize, "cuStreamSynchronize");
  L(cuModuleLoadData, "cuModuleLoadData");
  L(cuModuleGetFunction, "cuModuleGetFunction");
  L(cuLaunchKernel, "cuLaunchKernel");
  L(cuGetErrorName, "cuGetErrorName");
  L(cuImportExternalMemory, "cuImportExternalMemory");
  L(cuExternalMemoryGetMappedMipmappedArray, "cuExternalMemoryGetMappedMipmappedArray");
  L(cuMipmappedArrayGetLevel, "cuMipmappedArrayGetLevel");
  L(cuSurfObjectCreate, "cuSurfObjectCreate");
#undef L
}

#define CU_CHECK(x) \
  do { \
    CUresult _r = (x); \
    if (_r != CUDA_SUCCESS) { \
      const char *_n = "?"; \
      cu.cuGetErrorName(_r, &_n); \
      die("%s 失敗：%s (%d)", #x, _n, (int) _r); \
    } \
  } while (0)

static NV_ENCODE_API_FUNCTION_LIST g_nv {};

static void nvenc_load() {
  void *lib = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) die("dlopen libnvidia-encode.so.1 失敗：%s", dlerror());
  typedef NVENCSTATUS(NVENCAPI * PCreate)(NV_ENCODE_API_FUNCTION_LIST *);
  auto create = (PCreate) dlsym(lib, "NvEncodeAPICreateInstance");
  if (!create) die("缺 NvEncodeAPICreateInstance");
  g_nv.version = NV_ENCODE_API_FUNCTION_LIST_VER;
  if (create(&g_nv) != NV_ENC_SUCCESS) die("NvEncodeAPICreateInstance 失敗");
}

#define NV_CHECK(x) \
  do { \
    NVENCSTATUS _s = (x); \
    if (_s != NV_ENC_SUCCESS) die("%s 失敗：NVENCSTATUS=%d", #x, (int) _s); \
  } while (0)

struct Enc {
  void *enc = nullptr;
  NV_ENC_CREATE_BITSTREAM_BUFFER cbb {};
  NV_ENC_REGISTER_RESOURCE rr {};
  CUdeviceptr nv12 = 0;
  size_t pitch = 0;
};

static void enc_open(Enc &E, CUcontext ctx, uint32_t w, uint32_t h, int bitrate_mbps, int fps) {
  CU_CHECK(cu.cuMemAllocPitch(&E.nv12, &E.pitch, w, h * 3 / 2, 16));
  NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op {};
  op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
  op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
  op.device = ctx;
  op.apiVersion = NVENCAPI_VERSION;
  NV_CHECK(g_nv.nvEncOpenEncodeSessionEx(&op, &E.enc));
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
  cfg.rcParams.averageBitRate = (uint32_t) bitrate_mbps * 1000000u;
  cfg.rcParams.maxBitRate = cfg.rcParams.averageBitRate;
  cfg.rcParams.vbvBufferSize = cfg.rcParams.averageBitRate / (uint32_t) fps;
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
  ip.frameRateNum = (uint32_t) fps;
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

static double enc_one(Enc &E, uint32_t w, uint32_t h, uint64_t tick) {
  NV_ENC_MAP_INPUT_RESOURCE mi {};
  mi.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
  mi.registeredResource = E.rr.registeredResource;
  NV_CHECK(g_nv.nvEncMapInputResource(E.enc, &mi));
  NV_ENC_PIC_PARAMS pp {};
  pp.version = NV_ENC_PIC_PARAMS_VER;
  pp.inputBuffer = mi.mappedResource;
  pp.bufferFmt = mi.mappedBufferFmt;
  pp.inputWidth = w;
  pp.inputHeight = h;
  pp.inputPitch = (uint32_t) E.pitch;
  pp.outputBitstream = E.cbb.bitstreamBuffer;
  pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
  pp.inputTimeStamp = tick;
  if (tick <= 1) pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
  uint64_t t0 = now_ns();
  NV_CHECK(g_nv.nvEncEncodePicture(E.enc, &pp));
  NV_ENC_LOCK_BITSTREAM lb {};
  lb.version = NV_ENC_LOCK_BITSTREAM_VER;
  lb.outputBitstream = E.cbb.bitstreamBuffer;
  NV_CHECK(g_nv.nvEncLockBitstream(E.enc, &lb));
  double ms = (now_ns() - t0) / 1e6;
  NV_CHECK(g_nv.nvEncUnlockBitstream(E.enc, E.cbb.bitstreamBuffer));
  NV_CHECK(g_nv.nvEncUnmapInputResource(E.enc, mi.mappedResource));
  return ms;
}

static int cuda_index_for_uuid(const uint8_t uuid[16]) {
  int cnt = 0;
  CU_CHECK(cu.cuDeviceGetCount(&cnt));
  for (int i = 0; i < cnt; i++) {
    CUdevice d;
    CU_CHECK(cu.cuDeviceGet(&d, i));
    CUuuid u;
    CU_CHECK(cu.cuDeviceGetUuid(&u, d));
    if (!memcmp(u.bytes, uuid, 16)) return i;
  }
  return -1;
}

static CUsurfObject_t import_surf(int fd, uint64_t size, uint32_t w, uint32_t h) {
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd {};
  hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
  hd.handle.fd = fd;
  hd.size = size;
  hd.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
  CUexternalMemory em;
  CU_CHECK(cu.cuImportExternalMemory(&em, &hd));
  CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC md {};
  md.arrayDesc.Width = w;
  md.arrayDesc.Height = h;
  md.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
  md.arrayDesc.NumChannels = 4;
  md.arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST;
  md.numLevels = 1;
  CUmipmappedArray mip;
  CU_CHECK(cu.cuExternalMemoryGetMappedMipmappedArray(&mip, em, &md));
  CUarray arr;
  CU_CHECK(cu.cuMipmappedArrayGetLevel(&arr, mip, 0));
  CUDA_RESOURCE_DESC rd {};
  rd.resType = CU_RESOURCE_TYPE_ARRAY;
  rd.res.array.hArray = arr;
  CUsurfObject_t surf = 0;
  CU_CHECK(cu.cuSurfObjectCreate(&surf, &rd));
  return surf;
}

struct Opts {
  std::string mode = "sbs";
  std::string out = ".";
  std::string ptx_bgra;
  std::string ptx_bar;
  int bitrate = 150;
  int fps = 90;
  int seconds = 70;
  int warmup = 10;
};

struct Totals {
  uint64_t frames = 0, barcode_bad = 0, inversion = 0, tick_mismatch = 0, pair_mismatch = 0, gaps = 0;
  std::vector<double> enc[2], conv[2], render[2];
  // 第 1c 階段：每一眼的時間都花在哪裡。時間點是同一台機器的 CLOCK_MONOTONIC。
  //   gpu_wait＝layer 佔到擷取槽、送出拷貝 → 這一眼的拷貝做完（含排在繪圖後面）
  //   pair＝這一眼的拷貝做完 → 兩眼都做完；start＝兩眼都做完 → 這一眼的轉換開始
  //   hold＝佔到擷取槽 → 兩眼都編完、要送 ack（整個槽被佔住多久）
  std::vector<double> gpu_wait[2], pair_wait[2], start[2], hold;
  struct Trace {
    uint64_t tick;
    int eye, slot;
    int64_t t_claim, t_ready, t_start, t_conv, t_done;
  };
  std::vector<Trace> trace;
  std::mutex mu;
};

static void note_sample(Totals &T, int eye, uint64_t tick, uint64_t code, double conv, double enc, int64_t render_ns, bool count_time) {
  uint64_t want = want_code(tick, (uint32_t) eye);
  bool ok = code == want;
  uint32_t got_eye = (uint32_t) ((code >> 40) & 0xFF);
  uint64_t got_tick = code & 0xFFFFFFFFFFull;
  uint32_t got_magic = (uint32_t) ((code >> 48) & 0xFFFF);
  std::lock_guard lk(T.mu);
  if (!ok) {
    if (T.barcode_bad < 8)
      logf("[EYE-RECV] 條碼不符 eye=%d tick=%llu got=%016llx want=%016llx magic=%x got_eye=%u got_tick=%llu", eye, (unsigned long long) tick,
        (unsigned long long) code, (unsigned long long) want, got_magic, got_eye, (unsigned long long) got_tick);
    T.barcode_bad++;
    if (got_magic == 0x5650 && got_eye < 2 && got_eye != (uint32_t) eye) T.inversion++;
    if (got_magic == 0x5650 && got_tick != tick) T.tick_mismatch++;
  }
  if (count_time) {
    T.conv[eye].push_back(conv);
    T.enc[eye].push_back(enc);
    if (render_ns > 0) T.render[eye].push_back(render_ns / 1e6);
  }
}

static void launch_bgra(CUfunction fn, CUstream stream, CUsurfObject_t surf, Enc &E, int w, int h, int bgr) {
  int p = (int) E.pitch;
  CUdeviceptr yp = E.nv12, uvp = E.nv12 + E.pitch * (size_t) h;
  void *args[] = {&surf, &yp, &uvp, &p, &w, &h, &bgr};
  CU_CHECK(cu.cuLaunchKernel(fn, (w / 2 + 15) / 16, (h / 2 + 15) / 16, 1, 16, 16, 1, 0, stream, args, nullptr));
}

static uint64_t launch_barcode(CUfunction fn, CUstream stream, CUsurfObject_t surf, CUdeviceptr dev, int origin) {
  void *args[] = {&surf, &dev, &origin};
  CU_CHECK(cu.cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, stream, args, nullptr));
  CU_CHECK(cu.cuStreamSynchronize(stream));
  uint64_t code = 0;
  CU_CHECK(cu.cuMemcpyDtoH(&code, dev, 8));
  return code;
}

// ───────────────────────── SBS（既有 runtime） ─────────────────────────

static void serve_sbs(int sock, const Opts &o, const std::vector<char> &ptx_bgra, const std::vector<char> &ptx_bar, Totals &T, uint64_t deadline) {
  using namespace viple_xr;
  CUcontext ctx = nullptr;
  CUfunction fn_bgra = nullptr, fn_bar = nullptr;
  CUstream stream = nullptr;
  CUsurfObject_t surf[kSlots] {};
  CUdeviceptr barcode = 0;
  InitMsg init {};
  bool have = false;
  Enc E;
  uint64_t last_tick = 0;
  while (now_ns() < deadline) {
    pollfd pfd {sock, POLLIN, 0};
    if (poll(&pfd, 1, 200) <= 0) continue;
    union {
      InitMsg i;
      FrameMsg f;
    } buf;
    std::vector<int> fds;
    ssize_t n = recv_with_fds(sock, &buf, sizeof buf, fds, 8);
    if (n <= 0) break;
    if (n == (ssize_t) sizeof(InitMsg) && buf.i.magic == kProtoMagic) {
      // §REVIEW-1215 R030：只接受一次 InitMsg；重送時會再次 import_surf／enc_open 覆寫並洩漏 CUDA／NVENC 資源
      if (have) die("SBS InitMsg received twice");
      if ((int) fds.size() != kSlots) die("SBS InitMsg FD=%zu", fds.size());
      init = buf.i;
      if (!ctx) {
        int idx = cuda_index_for_uuid(init.device_uuid);
        if (idx < 0) die("SBS uuid 對不到 CUDA");
        CUdevice dev;
        CU_CHECK(cu.cuDeviceGet(&dev, idx));
        CU_CHECK(cu.cuCtxCreate(&ctx, 0, dev));
        CUmodule mb, mr;
        CU_CHECK(cu.cuModuleLoadData(&mb, ptx_bgra.data()));
        CU_CHECK(cu.cuModuleLoadData(&mr, ptx_bar.data()));
        CU_CHECK(cu.cuModuleGetFunction(&fn_bgra, mb, "bgra_to_nv12"));
        CU_CHECK(cu.cuModuleGetFunction(&fn_bar, mr, "read_barcode"));
        CU_CHECK(cu.cuStreamCreate(&stream, 1));
        CU_CHECK(cu.cuMemAlloc(&barcode, 8));
        logf("[EYE-RECV] SBS cuda%d %ux%u eye_w=%u", idx, init.width, init.height, init.eye_width);
      }
      for (int s = 0; s < kSlots; s++) surf[s] = import_surf(fds[s], init.alloc_size[s], init.width, init.height);
      enc_open(E, ctx, init.width, init.height, o.bitrate, o.fps);
      have = true;
      continue;
    }
    if (!have || n != (ssize_t) sizeof(FrameMsg)) continue;
    FrameMsg fm = buf.f;
    if (fm.epoch != init.epoch || fm.slot >= (uint32_t) kSlots) continue;
    uint64_t t0 = now_ns();
    int bgr = init.vk_format == 44 ? 1 : 0;
    uint64_t c0 = launch_barcode(fn_bar, stream, surf[fm.slot], barcode, 0);
    uint64_t c1 = launch_barcode(fn_bar, stream, surf[fm.slot], barcode, (int) init.eye_width);
    launch_bgra(fn_bgra, stream, surf[fm.slot], E, (int) init.width, (int) init.height, bgr);
    CU_CHECK(cu.cuStreamSynchronize(stream));
    double conv = (now_ns() - t0) / 1e6;
    AckMsg ack {fm.epoch, fm.slot};
    send(sock, &ack, sizeof ack, MSG_NOSIGNAL);
    double enc = enc_one(E, init.width, init.height, fm.tick);
    bool warm = fm.tick > (uint64_t) o.warmup;
    note_sample(T, 0, fm.tick, c0, conv, enc, 0, warm);
    note_sample(T, 1, fm.tick, c1, 0, 0, 0, false);  // 右眼條碼；SBS 只有一次編碼，不把編碼時間算進右眼
    {
      std::lock_guard lk(T.mu);
      if (T.frames && fm.tick != last_tick + 1) T.gaps += fm.tick - last_tick - 1;
      last_tick = fm.tick;
      // 右眼條碼的時間不重複計 frames
      if (warm) {
        // frames 以立體對計
      }
      T.frames++;
    }
    uint64_t rt = 0, rb = 0;
    {
      std::lock_guard lk(T.mu);
      rt = T.tick_mismatch;
      rb = T.barcode_bad;
    }
    (void) rt;
    (void) rb;
    if ((T.frames % 500) == 0) logf("[EYE-RECV] SBS frames=%llu barcode_bad=%llu gaps=%llu", (unsigned long long) T.frames, (unsigned long long) T.barcode_bad, (unsigned long long) T.gaps);
  }
}

// ───────────────────────── 雙卡 ─────────────────────────

struct DualJob {
  viple_dual::FrameMsg fm;
};

struct EyeWorker {
  int eye = 0;
  int cuda_index = -1;
  uint32_t w = 0, h = 0;
  int bgr = 0;
  int fds[3] {-1, -1, -1};
  uint64_t sizes[3] {};
  CUsurfObject_t surf[3] {};
  std::mutex mu;
  std::condition_variable cv;
  std::deque<DualJob> q;
  bool stop = false;
  std::thread th;
  std::atomic<int> *eyes_done = nullptr;
  std::mutex *ack_mu = nullptr;
  std::condition_variable *ack_cv = nullptr;
  std::deque<uint32_t> *ack_q = nullptr;
  Totals *T = nullptr;
  const Opts *o = nullptr;
  const std::vector<char> *ptx_bgra = nullptr;
  const std::vector<char> *ptx_bar = nullptr;
  int bitrate = 75;
};

static void eye_thread(EyeWorker *W) {
  CUdevice dev;
  CU_CHECK(cu.cuDeviceGet(&dev, W->cuda_index));
  CUcontext ctx = nullptr;
  CU_CHECK(cu.cuCtxCreate(&ctx, 0, dev));
  CUmodule mb, mr;
  CU_CHECK(cu.cuModuleLoadData(&mb, W->ptx_bgra->data()));
  CU_CHECK(cu.cuModuleLoadData(&mr, W->ptx_bar->data()));
  CUfunction fn_bgra, fn_bar;
  CU_CHECK(cu.cuModuleGetFunction(&fn_bgra, mb, "bgra_to_nv12"));
  CU_CHECK(cu.cuModuleGetFunction(&fn_bar, mr, "read_barcode"));
  CUstream stream;
  CU_CHECK(cu.cuStreamCreate(&stream, 1));
  CUdeviceptr barcode;
  CU_CHECK(cu.cuMemAlloc(&barcode, 8));
  for (int s = 0; s < 3; s++) W->surf[s] = import_surf(W->fds[s], W->sizes[s], W->w, W->h);
  Enc E;
  enc_open(E, ctx, W->w, W->h, W->bitrate, W->o->fps);
  logf("[EYE-RECV] dual eye%d cuda%d %ux%u NVENC 就緒", W->eye, W->cuda_index, W->w, W->h);
  for (;;) {
    DualJob job;
    {
      std::unique_lock lk(W->mu);
      W->cv.wait(lk, [&] { return W->stop || !W->q.empty(); });
      if (W->q.empty()) break;
      job = W->q.front();
      W->q.pop_front();
    }
    int slot = (int) job.fm.slot;
    uint64_t t0 = now_ns();
    uint64_t code = launch_barcode(fn_bar, stream, W->surf[slot], barcode, 0);
    launch_bgra(fn_bgra, stream, W->surf[slot], E, (int) W->w, (int) W->h, W->bgr);
    CU_CHECK(cu.cuStreamSynchronize(stream));
    double conv = (now_ns() - t0) / 1e6;
    double enc = enc_one(E, W->w, W->h, job.fm.tick);
    bool warm = job.fm.tick > (uint64_t) W->o->warmup;
    note_sample(*W->T, W->eye, job.fm.tick, code, conv, enc, job.fm.render_ns[W->eye], warm);
    int done = W->eyes_done[slot].fetch_add(1) + 1;
    if (warm && job.fm.t_submit_ns[0] && job.fm.t_ready_ns[0]) {
      const int e = W->eye;
      int64_t both = std::max(job.fm.t_ready_ns[0], job.fm.t_ready_ns[1]), now = (int64_t) now_ns();
      std::lock_guard lk(W->T->mu);
      W->T->gpu_wait[e].push_back((job.fm.t_ready_ns[e] - job.fm.t_submit_ns[e]) / 1e6);
      W->T->pair_wait[e].push_back((both - job.fm.t_ready_ns[e]) / 1e6);
      W->T->start[e].push_back(((int64_t) t0 - both) / 1e6);
      if (done == 2) W->T->hold.push_back((now - job.fm.t_submit_ns[0]) / 1e6);
      W->T->trace.push_back({job.fm.tick, e, slot, job.fm.t_submit_ns[e], job.fm.t_ready_ns[e], (int64_t) t0, (int64_t) (t0 + (uint64_t) (conv * 1e6)), now});
    }
    if (done != 1 && done != 2) {
      static std::atomic<int> odd {0};
      int n = odd.fetch_add(1);
      if (n < 12) logf("[EYE-RECV] eyes_done 異常 eye=%d slot=%d tick=%llu done=%d", W->eye, slot, (unsigned long long) job.fm.tick, done);
    }
    if (done == 2) {
      std::lock_guard lk(*W->ack_mu);
      W->ack_q->push_back(job.fm.slot);
      W->ack_cv->notify_one();
    }
  }
}

static void serve_dual(int sock, const Opts &o, const std::vector<char> &ptx_bgra, const std::vector<char> &ptx_bar, Totals &T, uint64_t deadline) {
  using namespace viple_dual;
  viple_dual::InitMsg init {};
  bool have = false;
  EyeWorker workers[2];
  std::atomic<int> eyes_done[3];
  for (int i = 0; i < 3; i++) eyes_done[i].store(0);
  std::mutex ack_mu;
  std::condition_variable ack_cv;
  std::deque<uint32_t> ack_q;
  std::thread acker;
  uint64_t last_tick = 0;
  auto stop_workers = [&] {
    for (int e = 0; e < 2; e++) {
      if (!workers[e].th.joinable()) continue;
      {
        std::lock_guard lk(workers[e].mu);
        workers[e].stop = true;
      }
      workers[e].cv.notify_all();
      workers[e].th.join();
    }
    if (acker.joinable()) {
      {
        std::lock_guard lk(ack_mu);
        ack_q.push_back(0xFFFFFFFFu);
      }
      ack_cv.notify_all();
      acker.join();
    }
  };
  while (now_ns() < deadline) {
    pollfd pfd {sock, POLLIN, 0};
    if (poll(&pfd, 1, 200) <= 0) continue;
    union {
      InitMsg i;
      FrameMsg f;
    } buf;
    std::vector<int> fds;
    ssize_t n = recv_with_fds(sock, &buf, sizeof buf, fds, 8);
    if (n <= 0) break;
    if (n == (ssize_t) sizeof(InitMsg) && buf.i.magic == kMagic) {
      if (fds.size() != 6) die("dual InitMsg FD=%zu", fds.size());
      // §REVIEW-1207：第二則 InitMsg 會對還在跑的 std::thread 重新指派（std::terminate）；只接受一次
      if (acker.joinable()) die("dual InitMsg received twice");
      init = buf.i;
      for (int e = 0; e < 2; e++) {
        workers[e].eye = e;
        workers[e].cuda_index = cuda_index_for_uuid(init.device_uuid[e]);
        if (workers[e].cuda_index < 0) die("dual eye%d uuid 對不到 CUDA", e);
        if (e == 1 && workers[1].cuda_index == workers[0].cuda_index) die("兩眼匯入同一張 CUDA 卡");
        workers[e].w = init.width;
        workers[e].h = init.height;
        workers[e].bgr = init.vk_format == 44 ? 1 : 0;
        for (int s = 0; s < 3; s++) {
          workers[e].fds[s] = fds[e * 3 + s];
          workers[e].sizes[s] = init.alloc_size[e][s];
        }
        workers[e].eyes_done = eyes_done;
        workers[e].ack_mu = &ack_mu;
        workers[e].ack_cv = &ack_cv;
        workers[e].ack_q = &ack_q;
        workers[e].T = &T;
        workers[e].o = &o;
        workers[e].ptx_bgra = &ptx_bgra;
        workers[e].ptx_bar = &ptx_bar;
        workers[e].bitrate = o.bitrate;
        workers[e].th = std::thread(eye_thread, &workers[e]);
      }
      acker = std::thread([&] {
        for (;;) {
          uint32_t slot;
          {
            std::unique_lock lk(ack_mu);
            ack_cv.wait(lk, [&] { return !ack_q.empty(); });
            slot = ack_q.front();
            ack_q.pop_front();
          }
          if (slot == 0xFFFFFFFFu) return;
          AckMsg a {init.epoch, slot};
          ssize_t sn = send(sock, &a, sizeof a, MSG_NOSIGNAL);
          static std::atomic<uint64_t> ack_n {0};
          static std::atomic<uint64_t> ack_fail {0};
          if (sn != (ssize_t) sizeof a) {
            uint64_t f = ack_fail.fetch_add(1) + 1;
            if (f <= 8) logf("[EYE-RECV] ack 送出失敗 slot=%u errno=%d", slot, errno);
          } else {
            uint64_t n = ack_n.fetch_add(1) + 1;
            if (n % 500 == 0) logf("[EYE-RECV] ack_sent=%llu", (unsigned long long) n);
          }
        }
      });
      have = true;
      logf("[EYE-RECV] dual %ux%u cuda %d 與 %d", init.width, init.height, workers[0].cuda_index, workers[1].cuda_index);
      continue;
    }
    if (!have || n != (ssize_t) sizeof(FrameMsg)) continue;
    FrameMsg fm = buf.f;
    if (fm.epoch != init.epoch || fm.slot >= 3) continue;
    uint64_t frames = 0, barcode_bad = 0, gaps = 0;
    {
      std::lock_guard lk(T.mu);
      if (T.frames && fm.tick != last_tick + 1) T.gaps += fm.tick - last_tick - 1;
      last_tick = fm.tick;
      T.frames++;
      // §REVIEW-1215 R030：worker 執行緒同時會寫 barcode_bad，統計要在鎖內複製後再於鎖外輸出
      frames = T.frames;
      barcode_bad = T.barcode_bad;
      gaps = T.gaps;
    }
    if ((frames % 500) == 0)
      logf("[EYE-RECV] dual frames=%llu barcode_bad=%llu gaps=%llu", (unsigned long long) frames, (unsigned long long) barcode_bad, (unsigned long long) gaps);
    eyes_done[fm.slot].store(0);
    for (int e = 0; e < 2; e++) {
      {
        std::lock_guard lk(workers[e].mu);
        workers[e].q.push_back({fm});
      }
      workers[e].cv.notify_one();
    }
  }
  stop_workers();
}

// ───────────────────────── vxr1x2：兩條 VXR1 ─────────────────────────
static std::vector<double> g_x2_ready_diff;
static uint64_t g_x2_unpaired = 0, g_x2_slot_mismatch = 0;

static void serve_x2(int socks[2], const Opts &o, const std::vector<char> &ptx_bgra, const std::vector<char> &ptx_bar, Totals &T, uint64_t deadline) {
  // socks[] 是接受順序；眼別一律看 InitMsg.reserved bit16（不靠連線順序）
  int eye_sock[2] {-1, -1};
  int sock_eye[2] {-1, -1};
  viple_xr::InitMsg init[2] {};
  std::vector<int> init_fds[2];
  bool have_init[2] {false, false};
  EyeWorker workers[2];
  std::atomic<int> eyes_done[3];
  for (int i = 0; i < 3; i++) eyes_done[i].store(0);
  std::mutex ack_mu;
  std::condition_variable ack_cv;
  std::deque<uint32_t> ack_q;
  std::thread acker;
  bool started = false;
  uint64_t last_tick = 0;
  struct Half {
    bool have[2] {false, false};
    viple_xr::FrameMsg m[2];
  };
  std::map<uint64_t, Half> pend;
  uint32_t epoch = 0;
  while (now_ns() < deadline) {
    pollfd pfd[2] {{socks[0], POLLIN, 0}, {socks[1], POLLIN, 0}};
    if (poll(pfd, 2, 200) <= 0) continue;
    bool closed = false;
    for (int k = 0; k < 2; k++) {
      if (!(pfd[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      union {
        viple_xr::InitMsg i;
        viple_xr::FrameMsg f;
      } buf;
      std::vector<int> fds;
      ssize_t n = recv_with_fds(socks[k], &buf, sizeof buf, fds, 8);
      if (n <= 0) {
        closed = true;
        break;
      }
      if (n == (ssize_t) sizeof(viple_xr::InitMsg) && buf.i.magic == viple_xr::kProtoMagic) {
        uint32_t r = buf.i.reserved;
        uint32_t ver = r & 0xff, src = (r >> 8) & 0xf, lay = (r >> 12) & 0xf;
        int eye = (r >> 16) & 1;
        if (ver < 1 || lay != 1) die("vxr1x2：InitMsg reserved=0x%x 不是 SeparateEyes", r);
        if (fds.size() != 3) die("vxr1x2：InitMsg FD=%zu", fds.size());
        // §REVIEW-1215 R030：每條連線只能綁定一眼，避免同一條 socket 先後綁兩眼造成 eye_sock 相同、路由與 ack 錯亂
        if (sock_eye[k] >= 0) die("vxr1x2：連線#%d 重複 InitMsg", k);
        if (have_init[eye]) die("vxr1x2：眼別 %d 收到兩次 InitMsg", eye);
        init[eye] = buf.i;
        init_fds[eye] = fds;
        have_init[eye] = true;
        sock_eye[k] = eye;
        eye_sock[eye] = socks[k];
        logf("[EYE-RECV] vxr1x2 連線#%d InitMsg reserved=0x%x（version=%u source=%u layout=%u eye=%d）%ux%u fmt=%u", k, r, ver, src, lay, eye, buf.i.width, buf.i.height,
          buf.i.vk_format);
        if (have_init[0] && have_init[1] && !started) {
          if (init[0].epoch != init[1].epoch) die("vxr1x2：兩眼 epoch 不同");
          epoch = init[0].epoch;
          for (int e = 0; e < 2; e++) {
            workers[e].eye = e;
            workers[e].cuda_index = cuda_index_for_uuid(init[e].device_uuid);
            if (workers[e].cuda_index < 0) die("vxr1x2 eye%d uuid 對不到 CUDA", e);
            workers[e].w = init[e].width;
            workers[e].h = init[e].height;
            workers[e].bgr = init[e].vk_format == 44 ? 1 : 0;
            for (int s = 0; s < 3; s++) {
              workers[e].fds[s] = init_fds[e][s];
              workers[e].sizes[s] = init[e].alloc_size[s];
            }
            workers[e].eyes_done = eyes_done;
            workers[e].ack_mu = &ack_mu;
            workers[e].ack_cv = &ack_cv;
            workers[e].ack_q = &ack_q;
            workers[e].T = &T;
            workers[e].o = &o;
            workers[e].ptx_bgra = &ptx_bgra;
            workers[e].ptx_bar = &ptx_bar;
            workers[e].bitrate = o.bitrate;
          }
          if (workers[1].cuda_index == workers[0].cuda_index) die("vxr1x2：兩眼對到同一張 CUDA 卡");
          for (int e = 0; e < 2; e++) workers[e].th = std::thread(eye_thread, &workers[e]);
          acker = std::thread([&] {
            for (;;) {
              uint32_t slot;
              {
                std::unique_lock lk(ack_mu);
                ack_cv.wait(lk, [&] { return !ack_q.empty(); });
                slot = ack_q.front();
                ack_q.pop_front();
              }
              if (slot == 0xFFFFFFFFu) return;
              viple_xr::AckMsg a {epoch, slot};
              for (int e = 0; e < 2; e++) {
                if (send(eye_sock[e], &a, sizeof a, MSG_NOSIGNAL) != (ssize_t) sizeof a) {
                  static std::atomic<int> f {0};
                  if (f.fetch_add(1) < 8) logf("[EYE-RECV] vxr1x2 ack 送出失敗 eye=%d slot=%u errno=%d", e, slot, errno);
                }
              }
            }
          });
          started = true;
          logf("[EYE-RECV] vxr1x2 %ux%u 左眼 cuda%d、右眼 cuda%d", init[0].width, init[0].height, workers[0].cuda_index, workers[1].cuda_index);
        }
        continue;
      }
      if (!started || n != (ssize_t) sizeof(viple_xr::FrameMsg)) continue;
      // §REVIEW-1215 R030：FrameMsg 只接受已用 InitMsg 綁定該眼的 socket，不再把未綁定的連線當成 eye=1
      const int eye = sock_eye[k];
      if (eye < 0) continue;
      viple_xr::FrameMsg fm = buf.f;
      if (fm.epoch != epoch || fm.slot >= 3) continue;
      Half &h = pend[fm.tick];
      h.have[eye] = true;
      h.m[eye] = fm;
      if (!(h.have[0] && h.have[1])) continue;
      Half pair = h;
      // 比這個 tick 舊、還沒配成對的都丟掉（另一眼不會再來了）
      for (auto it = pend.begin(); it != pend.end() && it->first < fm.tick;) {
        g_x2_unpaired++;
        it = pend.erase(it);
      }
      pend.erase(fm.tick);
      if (pair.m[0].slot != pair.m[1].slot) {
        g_x2_slot_mismatch++;
        std::lock_guard lk(T.mu);
        T.pair_mismatch++;
        continue;
      }
      int64_t d = pair.m[0].t_ready_ns - pair.m[1].t_ready_ns;
      if (fm.tick > (uint64_t) o.warmup) g_x2_ready_diff.push_back((double) (d < 0 ? -d : d) / 1e6);
      uint64_t frames = 0, barcode_bad = 0, gaps = 0;
      {
        std::lock_guard lk(T.mu);
        if (T.frames && fm.tick != last_tick + 1) T.gaps += fm.tick - last_tick - 1;
        last_tick = fm.tick;
        T.frames++;
        // §REVIEW-1215 R030：同 dual，worker 可能同時更新 barcode_bad，鎖內複製後再輸出
        frames = T.frames;
        barcode_bad = T.barcode_bad;
        gaps = T.gaps;
      }
      if ((frames % 500) == 0)
        logf("[EYE-RECV] vxr1x2 frames=%llu barcode_bad=%llu gaps=%llu", (unsigned long long) frames, (unsigned long long) barcode_bad, (unsigned long long) gaps);
      viple_dual::FrameMsg dm {};
      dm.tick = fm.tick;
      dm.epoch = epoch;
      dm.slot = pair.m[0].slot;
      for (int e = 0; e < 2; e++) {
        dm.t_submit_ns[e] = pair.m[e].t_submit_ns;
        dm.t_ready_ns[e] = pair.m[e].t_ready_ns;
      }
      eyes_done[dm.slot].store(0);
      for (int e = 0; e < 2; e++) {
        {
          std::lock_guard lk(workers[e].mu);
          workers[e].q.push_back({dm});
        }
        workers[e].cv.notify_one();
      }
    }
    if (closed) break;
  }
  for (int e = 0; e < 2; e++) {
    if (!workers[e].th.joinable()) continue;
    {
      std::lock_guard lk(workers[e].mu);
      workers[e].stop = true;
    }
    workers[e].cv.notify_all();
    workers[e].th.join();
  }
  if (acker.joinable()) {
    {
      std::lock_guard lk(ack_mu);
      ack_q.push_back(0xFFFFFFFFu);
    }
    ack_cv.notify_all();
    acker.join();
  }
}

static int listen_sock(const char *name) {
  // §REVIEW-1224 S4-7：跟 layer 的 conn_connect_dir() 同一個目錄規則；目錄要是自己的
  const std::string dir = viple_vr_ipc::runtime_socket_dir(getenv("XDG_RUNTIME_DIR"), getuid());
  mkdir(dir.c_str(), 0700);
  struct stat st {};
  if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) die("%s 不是自己的目錄", dir.c_str());
  sockaddr_un addr {};
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/%s", dir.c_str(), name);
  unlink(addr.sun_path);
  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (ls < 0 || bind(ls, (sockaddr *) &addr, sizeof addr) != 0 || listen(ls, 2) != 0) die("聽 %s 失敗：%s", addr.sun_path, strerror(errno));
  chmod(addr.sun_path, 0600);
  logf("[EYE-RECV] 等待連線 %s", addr.sun_path);
  return ls;
}

int main(int argc, char **argv) {
  Opts o;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--mode") o.mode = next();
    else if (a == "--out") o.out = next();
    else if (a == "--ptx-bgra") o.ptx_bgra = next();
    else if (a == "--ptx-bar") o.ptx_bar = next();
    else if (a == "--bitrate") o.bitrate = atoi(next());
    else if (a == "--fps") o.fps = atoi(next());
    else if (a == "--seconds") o.seconds = atoi(next());
    else if (a == "--warmup") o.warmup = atoi(next());
    else {
      fprintf(stderr, "usage: viple_eye_recv --mode sbs|dual|vxr1x2 --out DIR --ptx-bgra F --ptx-bar F [--bitrate N] [--seconds N]\n");
      return 2;
    }
  }
  // §REVIEW-1215 SV-R030：--fps 0／非數字／後面沒有值時 enc_open 的 averageBitRate / fps 會除以零（SIGFPE），先擋掉
  if (o.fps <= 0) die("--fps 要是正整數");
  if (o.ptx_bgra.empty() || o.ptx_bar.empty()) die("需要 --ptx-bgra 與 --ptx-bar");
  mkdir(o.out.c_str(), 0755);
  auto ptx_b = read_file(o.ptx_bgra);
  auto ptx_r = read_file(o.ptx_bar);
  cu_load();
  CU_CHECK(cu.cuInit(0));
  nvenc_load();
  const char *sockname = o.mode == "dual" ? viple_dual::kSocketName : viple_xr::kSocketName;  // sbs 與 vxr1x2 都是 capture.sock
  int ls = listen_sock(sockname);
  uint64_t deadline = now_ns() + (uint64_t) o.seconds * 1000000000ull;
  Totals T;
  int c = -1;
  while (now_ns() < deadline) {
    pollfd pfd {ls, POLLIN, 0};
    if (poll(&pfd, 1, 200) <= 0) continue;
    c = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (c >= 0) break;
  }
  if (c >= 0 && o.mode == "vxr1x2") {
    int c2 = -1;
    while (now_ns() < deadline && c2 < 0) {
      pollfd pfd {ls, POLLIN, 0};
      if (poll(&pfd, 1, 200) <= 0) continue;
      c2 = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    }
    if (c2 >= 0) {
      logf("[EYE-RECV] 已連線 mode=vxr1x2（兩條）");
      int ss[2] {c, c2};
      serve_x2(ss, o, ptx_b, ptx_r, T, deadline);
      close(c2);
    }
    close(c);
    c = -1;
  }
  if (c >= 0) {
    logf("[EYE-RECV] 已連線 mode=%s", o.mode.c_str());
    if (o.mode == "dual") serve_dual(c, o, ptx_b, ptx_r, T, deadline);
    else serve_sbs(c, o, ptx_b, ptx_r, T, deadline);
    close(c);
  }
  close(ls);
  char line[4][192];
  fmt_stat(line[0], sizeof line[0], "encode_eye0_ms", T.enc[0]);
  fmt_stat(line[1], sizeof line[1], "encode_eye1_ms", T.enc[1]);
  fmt_stat(line[2], sizeof line[2], "conv_eye0_ms", T.conv[0]);
  fmt_stat(line[3], sizeof line[3], "render_ms_from_msg", T.render[0]);
  char line_r1[192];
  fmt_stat(line_r1, sizeof line_r1, "render_eye1_ms_from_msg", T.render[1]);
  bool pass = T.frames > 0 && T.barcode_bad == 0 && T.inversion == 0 && T.tick_mismatch == 0 && T.pair_mismatch == 0;
  logf("[EYE-RECV] RESULT %s mode=%s frames=%llu barcode_bad=%llu inversion=%llu tick_mismatch=%llu pair_mismatch=%llu gaps=%llu", pass ? "PASS" : "FAIL", o.mode.c_str(),
    (unsigned long long) T.frames, (unsigned long long) T.barcode_bad, (unsigned long long) T.inversion, (unsigned long long) T.tick_mismatch,
    (unsigned long long) T.pair_mismatch, (unsigned long long) T.gaps);
  logf("[EYE-RECV] %s", line[0]);
  logf("[EYE-RECV] %s", line[1]);
  logf("[EYE-RECV] %s", line[2]);
  logf("[EYE-RECV] %s", line[3]);
  logf("[EYE-RECV] %s", line_r1);
  if (o.mode == "vxr1x2") {
    char lr[192];
    fmt_stat(lr, sizeof lr, "ready_diff_LR_ms", g_x2_ready_diff);
    logf("[EYE-RECV] %s unpaired=%llu slot_mismatch=%llu", lr, (unsigned long long) g_x2_unpaired, (unsigned long long) g_x2_slot_mismatch);
    auto st = [&](const std::string &n, const std::vector<double> &v) {
      if (v.empty()) return;
      char b[192];
      fmt_stat(b, sizeof b, n.c_str(), v);
      logf("[EYE-RECV] timing %s", b);
    };
    for (int e = 0; e < 2; e++) {
      std::string x = std::to_string(e);
      st("eye" + x + "_gpu_wait_ms", T.gpu_wait[e]);
      st("eye" + x + "_pair_wait_ms", T.pair_wait[e]);
      st("eye" + x + "_start_ms", T.start[e]);
      st("eye" + x + "_conv_ms", T.conv[e]);
      st("eye" + x + "_enc_ms", T.enc[e]);
    }
    st("slot_hold_ms", T.hold);
    if (FILE *tf = fopen((o.out + "/slot_trace.csv").c_str(), "w")) {
      fprintf(tf, "tick,eye,slot,t_claim,t_ready,t_start,t_conv,t_done\n");
      for (auto &r : T.trace)
        fprintf(tf, "%llu,%d,%d,%lld,%lld,%lld,%lld,%lld\n", (unsigned long long) r.tick, r.eye, r.slot, (long long) r.t_claim, (long long) r.t_ready, (long long) r.t_start, (long long) r.t_conv, (long long) r.t_done);
      fclose(tf);
    }
  }
  std::string path = o.out + "/recv_summary.txt";
  FILE *f = fopen(path.c_str(), "w");
  if (f) {
    fprintf(f, "result=%s\nmode=%s\nframes=%llu\nbarcode_bad=%llu\ninversion=%llu\ntick_mismatch=%llu\npair_mismatch=%llu\ngaps=%llu\nbitrate=%d\nfps=%d\nwarmup=%d\n",
      pass ? "PASS" : "FAIL", o.mode.c_str(), (unsigned long long) T.frames, (unsigned long long) T.barcode_bad, (unsigned long long) T.inversion,
      (unsigned long long) T.tick_mismatch, (unsigned long long) T.pair_mismatch, (unsigned long long) T.gaps, o.bitrate, o.fps, o.warmup);
    fprintf(f, "%s\n%s\n%s\n%s\n%s\n", line[0], line[1], line[2], line[3], line_r1);
    Stat e0 = stat_of(T.enc[0]);
    Stat e1 = stat_of(T.enc[1]);
    fprintf(f, "encode_eye0_avg=%.4f\nencode_eye0_p99=%.4f\nencode_eye1_avg=%.4f\nencode_eye1_p99=%.4f\n", e0.avg, e0.p99, e1.avg, e1.p99);
    fclose(f);
  }
  _exit(pass ? 0 : 1);
}
