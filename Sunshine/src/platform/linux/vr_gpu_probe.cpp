/**
 * @file src/platform/linux/vr_gpu_probe.cpp
 * @brief §VR-DUALGPU：用 NVML 看這台 Linux 主機有沒有兩張夠用的 NVIDIA 卡。
 */
// standard includes
#include "src/platform/linux/vr_gpu_probe.h"

#include "src/platform/linux/vr_linux_log.h"

#include <chrono>
#include <cstring>
#include <mutex>

// platform includes
#include <dlfcn.h>

namespace platf::linux_vr {

  namespace {
    // NVML 的型別與函式自己宣告（只用到這幾個，ABI 穩定）
    using nvmlReturn_t = int;
    using nvmlDevice_t = struct nvmlDevice_st *;

    struct nvmlMemory_t {
      unsigned long long total;
      unsigned long long free;
      unsigned long long used;
    };

    constexpr int NVML_SUCCESS = 0;
    constexpr int NVML_CLOCK_GRAPHICS = 0;

    struct nvml_t {
      void *lib = nullptr;
      nvmlReturn_t (*init)() = nullptr;
      nvmlReturn_t (*shutdown)() = nullptr;
      nvmlReturn_t (*count)(unsigned int *) = nullptr;
      nvmlReturn_t (*handle)(unsigned int, nvmlDevice_t *) = nullptr;
      nvmlReturn_t (*name)(nvmlDevice_t, char *, unsigned int) = nullptr;
      nvmlReturn_t (*memory)(nvmlDevice_t, nvmlMemory_t *) = nullptr;
      nvmlReturn_t (*max_clock)(nvmlDevice_t, int, unsigned int *) = nullptr;
      nvmlReturn_t (*cores)(nvmlDevice_t, unsigned int *) = nullptr;  ///< 較新的驅動才有

      bool load() {
        lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
          return false;
        }
        init = (decltype(init)) dlsym(lib, "nvmlInit_v2");
        shutdown = (decltype(shutdown)) dlsym(lib, "nvmlShutdown");
        count = (decltype(count)) dlsym(lib, "nvmlDeviceGetCount_v2");
        handle = (decltype(handle)) dlsym(lib, "nvmlDeviceGetHandleByIndex_v2");
        name = (decltype(name)) dlsym(lib, "nvmlDeviceGetName");
        memory = (decltype(memory)) dlsym(lib, "nvmlDeviceGetMemoryInfo");
        max_clock = (decltype(max_clock)) dlsym(lib, "nvmlDeviceGetMaxClockInfo");
        cores = (decltype(cores)) dlsym(lib, "nvmlDeviceGetNumGpuCores");
        return init && shutdown && count && handle && name && memory;
      }

      ~nvml_t() {
        if (lib) {
          dlclose(lib);
        }
      }
    };

    dual_gpu_probe_t probe_now() {
      dual_gpu_probe_t r;
      nvml_t n;
      if (!n.load()) {
        r.why = "NVIDIA driver library (libnvidia-ml.so.1) not available";
        return r;
      }
      if (n.init() != NVML_SUCCESS) {
        r.why = "NVML did not initialise";
        return r;
      }
      r.nvml = true;
      unsigned int count = 0;
      if (n.count(&count) == NVML_SUCCESS) {
        for (unsigned int i = 0; i < count && i < 8; ++i) {
          nvmlDevice_t d = nullptr;
          if (n.handle(i, &d) != NVML_SUCCESS) {
            continue;
          }
          ::vr::dualgpu::gpu_info_t g;
          char name[96] = {};
          if (n.name(d, name, sizeof(name)) == NVML_SUCCESS) {
            g.name = name;
          }
          nvmlMemory_t mem {};
          if (n.memory(d, &mem) == NVML_SUCCESS) {
            g.vram_bytes = mem.total;
          }
          unsigned int v = 0;
          if (n.max_clock && n.max_clock(d, NVML_CLOCK_GRAPHICS, &v) == NVML_SUCCESS) {
            g.max_clock_mhz = v;
          }
          v = 0;
          if (n.cores && n.cores(d, &v) == NVML_SUCCESS) {
            g.cores = v;
          }
          r.gpus.push_back(std::move(g));
        }
      }
      n.shutdown();
      if (r.gpus.size() < 2) {
        r.why = "only " + std::to_string(r.gpus.size()) + " NVIDIA GPU";
        return r;
      }
      // layer 的第二張卡＝遊戲用的那張以外的另一張；三張以上時先只看前兩張（第一版只驗過兩張的主機）
      r.ok = ::vr::dualgpu::pair_ok(r.gpus[0], r.gpus[1], &r.why);
      if (r.gpus.size() > 2) {
        r.why += " (" + std::to_string(r.gpus.size()) + " NVIDIA GPUs; only the first two are considered)";
      }
      return r;
    }
  }  // namespace

  dual_gpu_probe_t probe_dual_gpu() {
    static std::mutex mu;
    static std::chrono::steady_clock::time_point at {};
    static dual_gpu_probe_t cached;
    std::lock_guard lk(mu);
    const auto now = std::chrono::steady_clock::now();
    if (at.time_since_epoch().count() == 0 || now - at > std::chrono::seconds(30)) {
      cached = probe_now();
      at = now;
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] GPUs: " << cached.gpus.size() << " NVIDIA, one GPU per eye " << (cached.ok ? "possible" : "not possible")
                      << " (" << cached.why << ")";
    }
    return cached;
  }

}  // namespace platf::linux_vr
