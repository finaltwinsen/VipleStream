/**
 * @file src/platform/linux/gpu_load.cpp
 * @brief §FRUC-HOSTHZ：Linux 的顯示卡使用率（NVIDIA 用 NVML dlopen，AMD 用 sysfs 的 gpu_busy_percent）。
 */
#include "src/gpu_load.h"

#include "src/platform/linux/gpu_load_logic.h"

#include <algorithm>
#include <vector>

#include <dlfcn.h>

namespace gpu_load {
  namespace {
    // NVML 的型別與函式自己宣告（只用到這幾個，ABI 穩定）
    using nvmlReturn_t = int;
    using nvmlDevice_t = struct nvmlDevice_st *;

    struct nvmlUtilization_t {
      unsigned int gpu;
      unsigned int memory;
    };

    constexpr int NVML_SUCCESS = 0;

    class linux_sampler_t : public sampler_t {
    public:
      linux_sampler_t() {
        lib_ = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) {
          return;
        }
        init_ = reinterpret_cast<decltype(init_)>(dlsym(lib_, "nvmlInit_v2"));
        shutdown_ = reinterpret_cast<decltype(shutdown_)>(dlsym(lib_, "nvmlShutdown"));
        count_ = reinterpret_cast<decltype(count_)>(dlsym(lib_, "nvmlDeviceGetCount_v2"));
        handle_ = reinterpret_cast<decltype(handle_)>(dlsym(lib_, "nvmlDeviceGetHandleByIndex_v2"));
        utilization_ = reinterpret_cast<decltype(utilization_)>(dlsym(lib_, "nvmlDeviceGetUtilizationRates"));
        if (!init_ || !shutdown_ || !count_ || !handle_ || !utilization_) {
          dlclose(lib_);
          lib_ = nullptr;
          return;
        }
        if (init_() != NVML_SUCCESS) {
          dlclose(lib_);
          lib_ = nullptr;
          return;
        }
        inited_ = true;
        unsigned int count = 0;
        if (count_(&count) == NVML_SUCCESS) {
          for (unsigned int i = 0; i < count; ++i) {
            nvmlDevice_t device = nullptr;
            if (handle_(i, &device) == NVML_SUCCESS && device) {
              devices_.push_back(device);
            }
          }
        }
      }

      ~linux_sampler_t() override {
        if (inited_ && shutdown_) {
          shutdown_();
        }
        if (lib_) {
          dlclose(lib_);
        }
      }

      std::optional<double> sample() override {
        std::optional<double> best;
        const auto take = [&](double pct) {
          pct = std::clamp(pct, 0.0, 100.0);
          if (!best || pct > *best) {
            best = pct;
          }
        };
        if (inited_ && utilization_) {
          for (const nvmlDevice_t device : devices_) {
            nvmlUtilization_t utilization {};
            if (utilization_(device, &utilization) == NVML_SUCCESS) {
              take(static_cast<double>(utilization.gpu));
            }
          }
        }
        if (const auto amd = linux_logic::read_busy_percent()) {
          take(*amd);
        }
        return best;
      }

    private:
      void *lib_ = nullptr;
      nvmlReturn_t (*init_)() = nullptr;
      nvmlReturn_t (*shutdown_)() = nullptr;
      nvmlReturn_t (*count_)(unsigned int *) = nullptr;
      nvmlReturn_t (*handle_)(unsigned int, nvmlDevice_t *) = nullptr;
      nvmlReturn_t (*utilization_)(nvmlDevice_t, nvmlUtilization_t *) = nullptr;
      bool inited_ = false;
      std::vector<nvmlDevice_t> devices_;
    };
  }  // namespace

  std::unique_ptr<sampler_t> make() {
    return std::make_unique<linux_sampler_t>();
  }
}  // namespace gpu_load
