/**
 * @file src/platform/windows/vr_win_gpu_probe.cpp
 * @brief §VR-WIN-DUAL（異色瞳 Windows M2）：src/platform/linux/vr_gpu_probe.h 的 Windows 實作——用 NVML 看這台主機有沒有兩張
 *        夠用的 NVIDIA 卡（同一個 pair_ok()），以及一卡一眼場次期間聽 Xid 事件。
 *
 * 跟 Linux 版（vr_gpu_probe.cpp）一樣不帶 NVIDIA 標頭、執行期載入驅動附的 NVML，只是換成 System32 的 nvml.dll
 * （DCH 驅動放在 System32；只從 System32 載，server 是 SYSTEM，不走一般的 DLL 搜尋順序）。
 * NVML 的事件 API 在 Windows 可能不支援（nvmlDeviceRegisterEvents 回錯）：那時 start() 回 false，編排器改靠
 * 「第二條擷取連線沒有幀」的後備判斷，跟 Linux 收不到事件時一樣。
 */
// standard includes
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

// platform includes
#include <winsock2.h>  // 要在 windows.h 之前（logging.h 可能帶 Asio）
#include <windows.h>

// local includes
#include "src/logging.h"
#include "src/platform/linux/vr_gpu_probe.h"
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/platform/linux/nvenc_cuda.h"

namespace platf::linux_vr {

  namespace {
    // NVML 的型別與函式自己宣告（只用到這幾個，ABI 穩定；同 Linux 版）
    using nvmlReturn_t = int;
    using nvmlDevice_t = struct nvmlDevice_st *;
    using nvmlEventSet_t = struct nvmlEventSet_st *;

    struct nvmlMemory_t {
      unsigned long long total;
      unsigned long long free;
      unsigned long long used;
    };

    /// nvmlEventData_t（v2 多兩個 unsigned int；這裡留大一點的空間，v1／v2 都裝得下）
    struct nvmlEventData_t {
      nvmlDevice_t device;
      unsigned long long eventType;
      unsigned long long eventData;
      unsigned int gpuInstanceId;
      unsigned int computeInstanceId;
      unsigned char pad[64];
    };

    /// nvmlPciInfo_t（只用到 domain／bus／device 與 busId；後面留空間給 v3 的新欄位）
    struct nvmlPciInfo_t {
      char busIdLegacy[16];
      unsigned int domain;
      unsigned int bus;
      unsigned int device;
      unsigned int pciDeviceId;
      unsigned int pciSubSystemId;
      char busId[32];
      unsigned char pad[128];
    };

    constexpr int NVML_SUCCESS = 0;
    constexpr int NVML_CLOCK_GRAPHICS = 0;
    constexpr int NVML_TEMPERATURE_GPU = 0;
    constexpr int NVML_TEMPERATURE_THRESHOLD_SLOWDOWN = 1;
    constexpr int NVML_TEMPERATURE_THRESHOLD_GPU_MAX = 3;
    constexpr int NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR = 5;
    constexpr int NVML_ERROR_TIMEOUT = 10;
    constexpr unsigned long long nvmlEventTypeXidCriticalError = 0x0000000000000008ull;

    HMODULE load_nvml() {
      return LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }

    template<class F>
    void sym(HMODULE lib, const char *name, F &out) {
      out = reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(lib, name)));
    }

    struct nvml_t {
      HMODULE lib = nullptr;
      nvmlReturn_t (*init)() = nullptr;
      nvmlReturn_t (*shutdown)() = nullptr;
      nvmlReturn_t (*count)(unsigned int *) = nullptr;
      nvmlReturn_t (*handle)(unsigned int, nvmlDevice_t *) = nullptr;
      nvmlReturn_t (*name)(nvmlDevice_t, char *, unsigned int) = nullptr;
      nvmlReturn_t (*memory)(nvmlDevice_t, nvmlMemory_t *) = nullptr;
      nvmlReturn_t (*max_clock)(nvmlDevice_t, int, unsigned int *) = nullptr;
      nvmlReturn_t (*cores)(nvmlDevice_t, unsigned int *) = nullptr;  ///< 較新的驅動才有
      nvmlReturn_t (*cur_pcie_gen)(nvmlDevice_t, unsigned int *) = nullptr;
      nvmlReturn_t (*max_pcie_gen)(nvmlDevice_t, unsigned int *) = nullptr;
      nvmlReturn_t (*cur_pcie_width)(nvmlDevice_t, unsigned int *) = nullptr;
      nvmlReturn_t (*max_pcie_width)(nvmlDevice_t, unsigned int *) = nullptr;

      bool load() {
        lib = load_nvml();
        if (!lib) {
          return false;
        }
        sym(lib, "nvmlInit_v2", init);
        sym(lib, "nvmlShutdown", shutdown);
        sym(lib, "nvmlDeviceGetCount_v2", count);
        sym(lib, "nvmlDeviceGetHandleByIndex_v2", handle);
        sym(lib, "nvmlDeviceGetName", name);
        sym(lib, "nvmlDeviceGetMemoryInfo", memory);
        sym(lib, "nvmlDeviceGetMaxClockInfo", max_clock);
        sym(lib, "nvmlDeviceGetNumGpuCores", cores);
        sym(lib, "nvmlDeviceGetCurrPcieLinkGeneration", cur_pcie_gen);
        sym(lib, "nvmlDeviceGetMaxPcieLinkGeneration", max_pcie_gen);
        sym(lib, "nvmlDeviceGetCurrPcieLinkWidth", cur_pcie_width);
        sym(lib, "nvmlDeviceGetMaxPcieLinkWidth", max_pcie_width);
        return init && shutdown && count && handle && name && memory;
      }

      ~nvml_t() {
        if (lib) {
          FreeLibrary(lib);
        }
      }
    };

    dual_gpu_probe_t probe_now() {
      dual_gpu_probe_t r;
      nvml_t n;
      if (!n.load()) {
        r.why = "NVIDIA driver library (nvml.dll in System32) not available";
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
          // §VR-PCIE-LINK：Windows 以 NVML 讀目前與最高 PCIe 鏈路；晶片組位置在 Windows 無法可靠判斷，保持 unknown
          v = 0;
          if (n.cur_pcie_gen && n.cur_pcie_gen(d, &v) == NVML_SUCCESS) {
            g.pcie_cur_gen = v;
          }
          v = 0;
          if (n.cur_pcie_width && n.cur_pcie_width(d, &v) == NVML_SUCCESS) {
            g.pcie_cur_width = v;
          }
          v = 0;
          if (n.max_pcie_gen && n.max_pcie_gen(d, &v) == NVML_SUCCESS) {
            g.pcie_max_gen = v;
          }
          v = 0;
          if (n.max_pcie_width && n.max_pcie_width(d, &v) == NVML_SUCCESS) {
            g.pcie_max_width = v;
          }
          g.pcie_narrowest_gen = g.pcie_max_gen;
          g.pcie_narrowest_width = g.pcie_max_width;
          g.pcie_chipset = ::vr::dualgpu::chipset_e::unknown;
          g.pcie_bw_gbps = ::vr::dualgpu::pcie_bandwidth_gbps(g.pcie_narrowest_gen, g.pcie_narrowest_width);
          r.gpus.push_back(std::move(g));
        }
      }
      n.shutdown();
      if (r.gpus.size() < 2) {
        r.why = "only " + std::to_string(r.gpus.size()) + " NVIDIA GPU";
        return r;
      }
      // 同 Linux：layer 的第二張卡＝遊戲用的那張以外的另一張；三張以上時先只看前兩張
      r.ok = ::vr::dualgpu::pair_ok(r.gpus[0], r.gpus[1], &r.why);
      if (r.gpus.size() > 2) {
        r.why += " (" + std::to_string(r.gpus.size()) + " NVIDIA GPUs; only the first two are considered)";
      }
      return r;
    }
  }  // namespace

  // ── Xid 事件（同 Linux 版）───────────────────────────────────────────

  struct xid_watch_t::impl_t {
    HMODULE lib = nullptr;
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
        FreeLibrary(lib);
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
    p->lib = load_nvml();
    if (!p->lib) {
      delete p;
      say("NVIDIA driver library (nvml.dll in System32) not available");
      return false;
    }
    sym(p->lib, "nvmlInit_v2", p->init);
    sym(p->lib, "nvmlShutdown", p->shutdown);
    sym(p->lib, "nvmlDeviceGetHandleByIndex_v2", p->handle);
    sym(p->lib, "nvmlEventSetCreate", p->set_create);
    sym(p->lib, "nvmlEventSetFree", p->set_free);
    sym(p->lib, "nvmlDeviceRegisterEvents", p->reg);
    sym(p->lib, "nvmlEventSetWait_v2", p->wait);
    if (!p->wait) {
      sym(p->lib, "nvmlEventSetWait", p->wait);
    }
    sym(p->lib, "nvmlDeviceGetPciInfo_v3", p->pci_info);
    if (!p->pci_info) {
      sym(p->lib, "nvmlDeviceGetPciInfo_v2", p->pci_info);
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
      say("nvmlEventSetCreate failed (NVML events may be unsupported on Windows)");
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

  // ── §VR-COMPAT（dual_overheat）：第二張卡溫度監看（同 Linux 版）───────────

  struct temp_watch_t::impl_t {
    struct dev_t {
      nvmlDevice_t handle = nullptr;
      bool has_uuid = false;
      uint8_t uuid[16] {};
      ::vr::compat::gpu_thermal_limits_t limits;
    };

    HMODULE lib = nullptr;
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
        FreeLibrary(lib);
      }
    }
  };

  temp_watch_t::~temp_watch_t() {
    stop();
  }

  bool temp_watch_t::start() {
    stop();
    auto *p = new impl_t;
    p->lib = load_nvml();
    if (!p->lib) {
      delete p;
      return false;
    }
    sym(p->lib, "nvmlInit_v2", p->init);
    sym(p->lib, "nvmlShutdown", p->shutdown);
    sym(p->lib, "nvmlDeviceGetCount_v2", p->count);
    sym(p->lib, "nvmlDeviceGetHandleByIndex_v2", p->handle);
    sym(p->lib, "nvmlDeviceGetUUID", p->uuid);
    sym(p->lib, "nvmlDeviceGetTemperature", p->temp);
    sym(p->lib, "nvmlDeviceGetTemperatureThreshold", p->temp_threshold);
    sym(p->lib, "nvmlDeviceGetCurrentClocksEventReasons", p->clocks_reasons);
    if (!p->clocks_reasons) {
      sym(p->lib, "nvmlDeviceGetCurrentClocksThrottleReasons", p->clocks_reasons);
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
    HMODULE lib = load_nvml();
    if (!lib) {
      return res;
    }
    nvmlReturn_t (*init)() = nullptr;
    nvmlReturn_t (*shutdown)() = nullptr;
    nvmlReturn_t (*count)(unsigned int *) = nullptr;
    nvmlReturn_t (*handle)(unsigned int, nvmlDevice_t *) = nullptr;
    sym(lib, "nvmlInit_v2", init);
    sym(lib, "nvmlShutdown", shutdown);
    sym(lib, "nvmlDeviceGetCount_v2", count);
    sym(lib, "nvmlDeviceGetHandleByIndex_v2", handle);
    if (!init || !shutdown || !count || !handle || init() != NVML_SUCCESS) {
      FreeLibrary(lib);
      return res;
    }
    nvmlReturn_t (*get_uuid)(nvmlDevice_t, char *, unsigned int) = nullptr;
    nvmlReturn_t (*get_pl)(nvmlDevice_t, unsigned int *) = nullptr;
    nvmlReturn_t (*get_def_pl)(nvmlDevice_t, unsigned int *) = nullptr;
    nvmlReturn_t (*get_app_clk)(nvmlDevice_t, int, unsigned int *) = nullptr;
    nvmlReturn_t (*get_def_clk)(nvmlDevice_t, int, unsigned int *) = nullptr;
    nvmlReturn_t (*get_reasons)(nvmlDevice_t, unsigned long long *) = nullptr;
    sym(lib, "nvmlDeviceGetUUID", get_uuid);
    sym(lib, "nvmlDeviceGetPowerManagementLimit", get_pl);
    sym(lib, "nvmlDeviceGetPowerManagementDefaultLimit", get_def_pl);
    sym(lib, "nvmlDeviceGetApplicationsClock", get_app_clk);
    sym(lib, "nvmlDeviceGetDefaultApplicationsClock", get_def_clk);
    sym(lib, "nvmlDeviceGetCurrentClocksEventReasons", get_reasons);
    if (!get_reasons) {
      sym(lib, "nvmlDeviceGetCurrentClocksThrottleReasons", get_reasons);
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
    FreeLibrary(lib);
    return res;
  }

  // §XID-ATTRIB：右眼編碼器那張卡的 PCI 位址（同 Linux 版：右眼擷取環的 UUID → CUDA 裝置 → cuDeviceGetPCIBusId）。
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
