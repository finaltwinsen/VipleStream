/**
 * @file src/platform/linux/vr_gpu_probe.cpp
 * @brief §VR-DUALGPU：用 NVML 看這台 Linux 主機有沒有兩張夠用的 NVIDIA 卡。
 */
// standard includes
#include "src/platform/linux/vr_gpu_probe.h"

#include "src/platform/linux/vr_linux_log.h"
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/platform/linux/nvenc_cuda.h"
#include "src/platform/linux/vr_pcie_sysfs.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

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

    struct nvmlPciInfo_t {
      char busIdLegacy[16];
      unsigned int domain;
      unsigned int bus;
      unsigned int device;
      unsigned int pciDeviceId;
      unsigned int pciSubSystemId;
      char busId[32];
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
      nvmlReturn_t (*pci_info)(nvmlDevice_t, nvmlPciInfo_t *) = nullptr;
      nvmlReturn_t (*cur_pcie_gen)(nvmlDevice_t, unsigned int *) = nullptr;
      nvmlReturn_t (*max_pcie_gen)(nvmlDevice_t, unsigned int *) = nullptr;
      nvmlReturn_t (*cur_pcie_width)(nvmlDevice_t, unsigned int *) = nullptr;
      nvmlReturn_t (*max_pcie_width)(nvmlDevice_t, unsigned int *) = nullptr;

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
        pci_info = (decltype(pci_info)) dlsym(lib, "nvmlDeviceGetPciInfo_v3");
        if (!pci_info) {
          pci_info = (decltype(pci_info)) dlsym(lib, "nvmlDeviceGetPciInfo_v2");
        }
        cur_pcie_gen = (decltype(cur_pcie_gen)) dlsym(lib, "nvmlDeviceGetCurrPcieLinkGeneration");
        max_pcie_gen = (decltype(max_pcie_gen)) dlsym(lib, "nvmlDeviceGetMaxPcieLinkGeneration");
        cur_pcie_width = (decltype(cur_pcie_width)) dlsym(lib, "nvmlDeviceGetCurrPcieLinkWidth");
        max_pcie_width = (decltype(max_pcie_width)) dlsym(lib, "nvmlDeviceGetMaxPcieLinkWidth");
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
          // §VR-PCIE-LINK：優先走 /sys/bus/pci/devices/<BDF> 沿 parent 爬整條拓撲，NVML 作為補齊
          unsigned int nv_cur_gen = 0;
          unsigned int nv_cur_width = 0;
          unsigned int nv_max_gen = 0;
          unsigned int nv_max_width = 0;
          if (n.cur_pcie_gen && n.cur_pcie_gen(d, &v) == NVML_SUCCESS) {
            nv_cur_gen = v;
          }
          if (n.cur_pcie_width && n.cur_pcie_width(d, &v) == NVML_SUCCESS) {
            nv_cur_width = v;
          }
          if (n.max_pcie_gen && n.max_pcie_gen(d, &v) == NVML_SUCCESS) {
            nv_max_gen = v;
          }
          if (n.max_pcie_width && n.max_pcie_width(d, &v) == NVML_SUCCESS) {
            nv_max_width = v;
          }
          pcie_sysfs::result_t sys;
          if (n.pci_info) {
            nvmlPciInfo_t pci {};
            if (n.pci_info(d, &pci) == NVML_SUCCESS) {
              uint32_t dom = 0, bus = 0, dev = 0, fn = 0;
              std::string bdf;
              if (pcie_sysfs::parse_bdf(pci.busId, dom, bus, dev, fn)) {
                bdf = pcie_sysfs::format_bdf(dom, bus, dev, fn);
              } else {
                bdf = pcie_sysfs::format_bdf(pci.domain, pci.bus, pci.device, 0);
              }
              sys = pcie_sysfs::probe_sysfs("/sys", bdf);
            }
          }
          g.pcie_cur_gen = sys.cur_gen ? sys.cur_gen : nv_cur_gen;
          g.pcie_cur_width = sys.cur_width ? sys.cur_width : nv_cur_width;
          g.pcie_max_gen = sys.max_gen ? sys.max_gen : nv_max_gen;
          g.pcie_max_width = sys.max_width ? sys.max_width : nv_max_width;
          g.pcie_narrowest_gen = sys.narrowest_gen ? sys.narrowest_gen : g.pcie_max_gen;
          g.pcie_narrowest_width = sys.narrowest_width ? sys.narrowest_width : g.pcie_max_width;
          g.pcie_chipset = sys.chipset;
          g.pcie_bw_gbps = sys.narrowest_bw_gbps > 0.0
                             ? sys.narrowest_bw_gbps
                             : ::vr::dualgpu::pcie_bandwidth_gbps(g.pcie_narrowest_gen, g.pcie_narrowest_width);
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

  // ── §VR-DUALGPU B5：Xid 事件 ──────────────────────────────────────
  namespace {
    using nvmlEventSet_t = struct nvmlEventSet_st *;

    /// nvmlEventData_t（v2 多兩個 unsigned int；這裡留大一點的空間，v1／v2 都裝得下）
    struct nvmlEventData_t {
      nvmlDevice_t device;
      unsigned long long eventType;
      unsigned long long eventData;
      unsigned int gpuInstanceId;
      unsigned int computeInstanceId;
      unsigned char pad[64];
    };

    constexpr unsigned long long nvmlEventTypeXidCriticalError = 0x0000000000000008ull;
    constexpr int NVML_ERROR_TIMEOUT = 10;
    constexpr int NVML_TEMPERATURE_GPU = 0;
    constexpr int NVML_TEMPERATURE_THRESHOLD_SLOWDOWN = 1;
    constexpr int NVML_TEMPERATURE_THRESHOLD_GPU_MAX = 3;
    constexpr int NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR = 5;
  }  // namespace

  struct xid_watch_t::impl_t {
    void *lib = nullptr;
    nvmlReturn_t (*init)() = nullptr;
    nvmlReturn_t (*shutdown)() = nullptr;
    nvmlReturn_t (*handle)(unsigned int, nvmlDevice_t *) = nullptr;
    nvmlReturn_t (*set_create)(nvmlEventSet_t *) = nullptr;
    nvmlReturn_t (*set_free)(nvmlEventSet_t) = nullptr;
    nvmlReturn_t (*reg)(nvmlDevice_t, unsigned long long, nvmlEventSet_t) = nullptr;
    nvmlReturn_t (*wait)(nvmlEventSet_t, nvmlEventData_t *, unsigned int) = nullptr;
    nvmlReturn_t (*pci_info)(nvmlDevice_t, nvmlPciInfo_t *) = nullptr;  ///< §XID-ATTRIB：事件那張卡的 PCI
    bool inited = false;
    nvmlEventSet_t set = nullptr;
    std::vector<nvmlDevice_t> devs;
    std::vector<std::string> pci;  ///< 跟 devs 對齊（"00000000:01:00.0"；查不到＝空字串）
    std::thread thread;
    std::atomic<bool> quit {false};
    std::mutex mu;
    std::vector<xid_event_t> pending;

    ~impl_t() {
      quit.store(true);
      if (thread.joinable()) {
        thread.join();
      }
      if (set && set_free) {
        set_free(set);
      }
      if (inited && shutdown) {
        shutdown();
      }
      if (lib) {
        dlclose(lib);
      }
    }

    void loop() {
      while (!quit.load()) {
        nvmlEventData_t ev {};
        const nvmlReturn_t r = wait(set, &ev, 500);
        if (r == NVML_ERROR_TIMEOUT) {
          continue;
        }
        if (r != NVML_SUCCESS) {
          // 不是逾時的錯誤（例：GPU 掉了）：不要空轉
          std::this_thread::sleep_for(std::chrono::milliseconds(500));
          continue;
        }
        if ((ev.eventType & nvmlEventTypeXidCriticalError) == 0) {
          continue;
        }
        xid_event_t x;
        x.xid = ev.eventData;
        x.gpu_index = ~0u;
        for (size_t i = 0; i < devs.size(); ++i) {
          if (devs[i] == ev.device) {
            x.gpu_index = (unsigned int) i;
            if (i < pci.size()) {
              x.pci = pci[i];
            }
          }
        }
        BOOST_LOG(error) << "[VIPLE-VR-DUAL] Xid " << x.xid << " on GPU " << (int) x.gpu_index << " pci=" << (x.pci.empty() ? "?" : x.pci);
        std::lock_guard lk(mu);
        pending.push_back(x);
      }
    }
  };

  xid_watch_t::~xid_watch_t() {
    stop();
  }

  bool xid_watch_t::start(unsigned int gpu_count, std::string *why) {
    stop();
    auto say = [&](const std::string &s) {
      if (why) {
        *why = s;
      }
    };
    auto *p = new impl_t;
    p->lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!p->lib) {
      delete p;
      say("NVIDIA driver library (libnvidia-ml.so.1) not available");
      return false;
    }
    p->init = (decltype(p->init)) dlsym(p->lib, "nvmlInit_v2");
    p->shutdown = (decltype(p->shutdown)) dlsym(p->lib, "nvmlShutdown");
    p->handle = (decltype(p->handle)) dlsym(p->lib, "nvmlDeviceGetHandleByIndex_v2");
    p->set_create = (decltype(p->set_create)) dlsym(p->lib, "nvmlEventSetCreate");
    p->set_free = (decltype(p->set_free)) dlsym(p->lib, "nvmlEventSetFree");
    p->reg = (decltype(p->reg)) dlsym(p->lib, "nvmlDeviceRegisterEvents");
    p->wait = (decltype(p->wait)) dlsym(p->lib, "nvmlEventSetWait_v2");
    p->pci_info = (decltype(p->pci_info)) dlsym(p->lib, "nvmlDeviceGetPciInfo_v3");
    if (!p->pci_info) {
      p->pci_info = (decltype(p->pci_info)) dlsym(p->lib, "nvmlDeviceGetPciInfo_v2");
    }
    if (!p->wait) {
      p->wait = (decltype(p->wait)) dlsym(p->lib, "nvmlEventSetWait");
    }
    if (!p->init || !p->shutdown || !p->handle || !p->set_create || !p->set_free || !p->reg || !p->wait) {
      delete p;
      say("NVML has no event API");
      return false;
    }
    if (p->init() != NVML_SUCCESS) {
      delete p;
      say("NVML did not initialise");
      return false;
    }
    p->inited = true;
    if (p->set_create(&p->set) != NVML_SUCCESS || !p->set) {
      p->set = nullptr;
      delete p;
      say("nvmlEventSetCreate failed");
      return false;
    }
    int registered = 0;
    std::string fails;
    for (unsigned int i = 0; i < gpu_count; ++i) {
      nvmlDevice_t d = nullptr;
      if (p->handle(i, &d) != NVML_SUCCESS) {
        p->devs.push_back(nullptr);
        p->pci.emplace_back();
        fails += " gpu" + std::to_string(i) + ":no-handle";
        continue;
      }
      p->devs.push_back(d);
      std::string pci;
      nvmlPciInfo_t pi {};
      if (p->pci_info && p->pci_info(d, &pi) == NVML_SUCCESS) {
        char buf[40];
        if (pi.busId[0] != '\0') {
          pci = pi.busId;
        } else {
          std::snprintf(buf, sizeof(buf), "%04x:%02x:%02x.0", pi.domain, pi.bus, pi.device);
          pci = buf;
        }
      }
      p->pci.push_back(pci);
      const nvmlReturn_t r = p->reg(d, nvmlEventTypeXidCriticalError, p->set);
      if (r == NVML_SUCCESS) {
        ++registered;
      } else {
        fails += " gpu" + std::to_string(i) + ":" + std::to_string(r);
      }
    }
    if (registered == 0) {
      delete p;
      say("no GPU accepted Xid event registration (" + fails + " )");
      return false;
    }
    p->thread = std::thread([p] {
      p->loop();
    });
    impl_ = p;
    say(std::to_string(registered) + " GPU(s) watched" + (fails.empty() ? std::string() : " (failed:" + fails + ")"));
    return true;
  }

  void xid_watch_t::stop() {
    delete impl_;
    impl_ = nullptr;
  }

  bool xid_watch_t::poll(xid_event_t *out) {
    if (!impl_) {
      return false;
    }
    std::lock_guard lk(impl_->mu);
    if (impl_->pending.empty()) {
      return false;
    }
    if (out) {
      *out = impl_->pending.front();
    }
    impl_->pending.erase(impl_->pending.begin());
    return true;
  }

  dual_gpu_probe_t probe_dual_gpu() {
    static std::mutex mu;
    static std::chrono::steady_clock::time_point at {};
    static dual_gpu_probe_t cached;
    std::lock_guard lk(mu);
    const auto now = std::chrono::steady_clock::now();
    if (at.time_since_epoch().count() == 0 || now - at > std::chrono::seconds(30)) {
      cached = probe_now();
      at = now;
      for (const auto &g : cached.gpus) {
        BOOST_LOG(info) << ::vr::dualgpu::format_pcie_log_line(g);
      }
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] GPUs: " << cached.gpus.size() << " NVIDIA, one GPU per eye " << (cached.ok ? "possible" : "not possible")
                      << " (" << cached.why << ")";
    }
    return cached;
  }

  // ── §VR-COMPAT（dual_overheat）：第二張卡溫度監看 ───────────────────────

  struct temp_watch_t::impl_t {
    struct dev_t {
      nvmlDevice_t handle = nullptr;
      bool has_uuid = false;
      uint8_t uuid[16] {};
      ::vr::compat::gpu_thermal_limits_t limits;
    };

    void *lib = nullptr;
    nvmlReturn_t (*init)() = nullptr;
    nvmlReturn_t (*shutdown)() = nullptr;
    nvmlReturn_t (*count)(unsigned int *) = nullptr;
    nvmlReturn_t (*handle)(unsigned int, nvmlDevice_t *) = nullptr;
    nvmlReturn_t (*uuid)(nvmlDevice_t, char *, unsigned int) = nullptr;
    nvmlReturn_t (*temp)(nvmlDevice_t, int, unsigned int *) = nullptr;
    nvmlReturn_t (*temp_threshold)(nvmlDevice_t, int, unsigned int *) = nullptr;  ///< 舊驅動可能沒有
    nvmlReturn_t (*clocks_reasons)(nvmlDevice_t, unsigned long long *) = nullptr;  ///< 優先 ClocksEventReasons，舊驅動退回 ClocksThrottleReasons
    bool inited = false;
    std::vector<dev_t> devs;

    ~impl_t() {
      if (inited && shutdown) {
        shutdown();
      }
      if (lib) {
        dlclose(lib);
      }
    }
  };

  temp_watch_t::~temp_watch_t() {
    stop();
  }

  bool temp_watch_t::start() {
    stop();
    auto *p = new impl_t;
    p->lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!p->lib) {
      delete p;
      return false;
    }
    p->init = (decltype(p->init)) dlsym(p->lib, "nvmlInit_v2");
    p->shutdown = (decltype(p->shutdown)) dlsym(p->lib, "nvmlShutdown");
    p->count = (decltype(p->count)) dlsym(p->lib, "nvmlDeviceGetCount_v2");
    p->handle = (decltype(p->handle)) dlsym(p->lib, "nvmlDeviceGetHandleByIndex_v2");
    p->uuid = (decltype(p->uuid)) dlsym(p->lib, "nvmlDeviceGetUUID");
    p->temp = (decltype(p->temp)) dlsym(p->lib, "nvmlDeviceGetTemperature");
    p->temp_threshold = (decltype(p->temp_threshold)) dlsym(p->lib, "nvmlDeviceGetTemperatureThreshold");
    p->clocks_reasons = (decltype(p->clocks_reasons)) dlsym(p->lib, "nvmlDeviceGetCurrentClocksEventReasons");
    if (!p->clocks_reasons) {
      p->clocks_reasons = (decltype(p->clocks_reasons)) dlsym(p->lib, "nvmlDeviceGetCurrentClocksThrottleReasons");
    }
    if (!p->init || !p->shutdown || !p->count || !p->handle || !p->temp || p->init() != NVML_SUCCESS) {
      delete p;
      return false;
    }
    p->inited = true;
    unsigned int n = 0;
    if (p->count(&n) != NVML_SUCCESS || n < 2) {
      delete p;
      return false;
    }
    for (unsigned int i = 0; i < n && i < 8; ++i) {
      nvmlDevice_t d = nullptr;
      if (p->handle(i, &d) != NVML_SUCCESS || !d) {
        continue;
      }
      impl_t::dev_t item;
      item.handle = d;
      char ubuf[96] = {};
      if (p->uuid && p->uuid(d, ubuf, sizeof(ubuf)) == NVML_SUCCESS) {
        item.has_uuid = parse_nvml_uuid(ubuf, item.uuid);
      }
      if (p->temp_threshold) {
        auto read_thresh = [&](int kind) -> std::optional<int> {
          unsigned int v = 0;
          if (p->temp_threshold(d, kind, &v) == NVML_SUCCESS && v > 0 && v < 200) {
            return static_cast<int>(v);
          }
          return std::nullopt;
        };
        item.limits.target_c = read_thresh(NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR);
        item.limits.max_op_c = read_thresh(NVML_TEMPERATURE_THRESHOLD_GPU_MAX);
        item.limits.slowdown_c = read_thresh(NVML_TEMPERATURE_THRESHOLD_SLOWDOWN);
      }
      p->devs.push_back(item);
    }
    if (p->devs.size() < 2) {
      delete p;
      return false;
    }
    impl_ = p;
    return true;
  }

  void temp_watch_t::stop() {
    delete impl_;
    impl_ = nullptr;
  }

  std::optional<gpu_thermal_reading_t> temp_watch_t::read_second_gpu(const uint8_t uuid16[16]) {
    if (!impl_ || impl_->devs.size() < 2) {
      return std::nullopt;
    }
    const impl_t::dev_t *target = nullptr;
    bool matched_by_uuid = false;
    if (uuid16 != nullptr) {
      bool non_zero = false;
      for (int i = 0; i < 16; ++i) {
        if (uuid16[i] != 0) {
          non_zero = true;
          break;
        }
      }
      if (non_zero) {
        for (const auto &d : impl_->devs) {
          if (d.has_uuid && std::memcmp(d.uuid, uuid16, 16) == 0) {
            target = &d;
            matched_by_uuid = true;
            break;
          }
        }
      }
    }
    if (!target) {
      target = &impl_->devs[1];
    }
    gpu_thermal_reading_t out;
    out.limits = target->limits;
    out.matched_by_uuid = matched_by_uuid;
    unsigned int t = 0;
    if (impl_->temp(target->handle, NVML_TEMPERATURE_GPU, &t) == NVML_SUCCESS) {
      out.temp_c = static_cast<int>(t);
    }
    if (impl_->clocks_reasons) {
      unsigned long long reasons = 0;
      if (impl_->clocks_reasons(target->handle, &reasons) == NVML_SUCCESS) {
        out.throttle_reasons = static_cast<uint64_t>(reasons);
      }
    }
    return out;
  }

  gpu_baseline_eligibility_t check_baseline_gpu_eligibility(const uint8_t uuid16[16]) {
    gpu_baseline_eligibility_t res;
    void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
      return res;
    }
    auto close_lib = [&]() {
      dlclose(lib);
    };
    auto init = (nvmlReturn_t(*)()) dlsym(lib, "nvmlInit_v2");
    auto shutdown = (nvmlReturn_t(*)()) dlsym(lib, "nvmlShutdown");
    auto count = (nvmlReturn_t(*)(unsigned int *)) dlsym(lib, "nvmlDeviceGetCount_v2");
    auto handle = (nvmlReturn_t(*)(unsigned int, nvmlDevice_t *)) dlsym(lib, "nvmlDeviceGetHandleByIndex_v2");
    if (!init || !shutdown || !count || !handle || init() != NVML_SUCCESS) {
      close_lib();
      return res;
    }
    auto get_uuid = (nvmlReturn_t(*)(nvmlDevice_t, char *, unsigned int)) dlsym(lib, "nvmlDeviceGetUUID");
    auto get_pl = (nvmlReturn_t(*)(nvmlDevice_t, unsigned int *)) dlsym(lib, "nvmlDeviceGetPowerManagementLimit");
    auto get_def_pl = (nvmlReturn_t(*)(nvmlDevice_t, unsigned int *)) dlsym(lib, "nvmlDeviceGetPowerManagementDefaultLimit");
    auto get_app_clk = (nvmlReturn_t(*)(nvmlDevice_t, int, unsigned int *)) dlsym(lib, "nvmlDeviceGetApplicationsClock");
    auto get_def_clk = (nvmlReturn_t(*)(nvmlDevice_t, int, unsigned int *)) dlsym(lib, "nvmlDeviceGetDefaultApplicationsClock");
    auto get_reasons = (nvmlReturn_t(*)(nvmlDevice_t, unsigned long long *)) dlsym(lib, "nvmlDeviceGetCurrentClocksEventReasons");
    if (!get_reasons) {
      get_reasons = (nvmlReturn_t(*)(nvmlDevice_t, unsigned long long *)) dlsym(lib, "nvmlDeviceGetCurrentClocksThrottleReasons");
    }

    bool want_uuid = false;
    if (uuid16 != nullptr) {
      for (int i = 0; i < 16; ++i) {
        if (uuid16[i] != 0) {
          want_uuid = true;
          break;
        }
      }
    }

    constexpr int kNvmlClockMem = 2;
    constexpr unsigned long long kAppsClockThrottleBit = 0x0000000000000002ull;

    unsigned int n = 0;
    if (count(&n) == NVML_SUCCESS) {
      for (unsigned int i = 0; i < n && i < 8; ++i) {
        nvmlDevice_t d = nullptr;
        if (handle(i, &d) != NVML_SUCCESS || !d) {
          continue;
        }
        if (want_uuid) {
          char ubuf[96] = {};
          uint8_t du[16] {};
          if (!get_uuid || get_uuid(d, ubuf, sizeof(ubuf)) != NVML_SUCCESS || !parse_nvml_uuid(ubuf, du) ||
              std::memcmp(du, uuid16, 16) != 0) {
            continue;
          }
        }
        unsigned int lim_mw = 0;
        unsigned int def_mw = 0;
        if (get_pl && get_def_pl && get_pl(d, &lim_mw) == NVML_SUCCESS && get_def_pl(d, &def_mw) == NVML_SUCCESS &&
            def_mw > 0 && lim_mw > 0 && lim_mw + 1000 < def_mw) {
          res.eligible = false;
          res.why = "power limit " + std::to_string(lim_mw / 1000) + " W < default " + std::to_string(def_mw / 1000) + " W";
          break;
        }
        if (get_app_clk && get_def_clk) {
          for (const int clk_type : {NVML_CLOCK_GRAPHICS, kNvmlClockMem}) {
            unsigned int app = 0;
            unsigned int def = 0;
            if (get_app_clk(d, clk_type, &app) == NVML_SUCCESS && get_def_clk(d, clk_type, &def) == NVML_SUCCESS &&
                def > 0 && app > 0 && app < def) {
              res.eligible = false;
              res.why = std::string(clk_type == NVML_CLOCK_GRAPHICS ? "graphics" : "memory") + " applications clock " +
                        std::to_string(app) + " MHz < default " + std::to_string(def) + " MHz";
              break;
            }
          }
          if (!res.eligible) {
            break;
          }
        }
        if (get_reasons) {
          unsigned long long reasons = 0;
          if (get_reasons(d, &reasons) == NVML_SUCCESS && (reasons & kAppsClockThrottleBit) != 0ull) {
            res.eligible = false;
            res.why = "GPU clocks locked or limited by applications clock setting";
            break;
          }
        }
        if (want_uuid) {
          break;
        }
      }
    }
    shutdown();
    close_lib();
    return res;
  }

  // §XID-ATTRIB：右眼編碼器那張卡的 PCI 位址。右眼編碼器跟著右眼的擷取環走（layer 送來的 device UUID），
  // 所以先用 UUID 對到 CUDA 裝置，再問它的 PCI 位址。
  bool second_eye_gpu_pci(std::string *out, std::string *why) {
    auto say = [&](const std::string &s) {
      if (why) {
        *why = s;
      }
    };
    if (out) {
      out->clear();
    }
    uint8_t uuid[16] {};
    if (!capture_second_gpu_uuid(uuid)) {
      say("no second-eye capture GPU UUID yet");
      return false;
    }
    std::string err;
    const int dev = NvencCuda::find_device_by_uuid(uuid, nullptr, 0, &err);
    if (dev < 0) {
      say("the second-eye capture GPU has no CUDA device (" + err + ")");
      return false;
    }
    char pci[32] = {};
    if (!NvencCuda::device_pci_bus_id(dev, pci, sizeof(pci))) {
      say("cuDeviceGetPCIBusId failed for CUDA device " + std::to_string(dev));
      return false;
    }
    if (out) {
      *out = pci;
    }
    return true;
  }

}  // namespace platf::linux_vr
