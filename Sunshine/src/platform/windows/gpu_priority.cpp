/**
 * @file src/platform/windows/gpu_priority.cpp
 * @brief VipleStream 2.0 §VR-GPU-PRIO、§VR-GPU-PRIO-AUTO：行程的 GPU 排程優先權（規則見 gpu_priority.h）。
 */
// standard includes
#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

// platform includes
#include <dxgi1_6.h>

// local includes
#include "display.h"
#include "gpu_priority.h"
#include "gpu_state.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/vr/vr_adapter_rank.h"
#include "src/vr/vr_session.h"
#include "utf_utils.h"

namespace platf::gpu_prio {
  using namespace std::literals;
  using ::vr::gpu_prio::inbox;
  using ::vr::gpu_prio::level_name;
  using ::vr::gpu_prio::why_e;

  namespace {
    using kmt = dxgi::display_base_t;

    constexpr uint32_t k_nvidia = 0x10DE;

    struct state_t {
      std::mutex mtx;
      std::optional<level_e> base;  ///< 桌面擷取最近一次要的值
      level_e fallback = level_e::realtime;  ///< 桌面還沒登記過時，VR 擷取結束還原成它（同一條規則算的）
      uint64_t last_id = 0;
      uint64_t owner = 0;  ///< 現在由哪個 capture_scope 決定；0＝沒有
      int active = 0;
      // 以下只給 owner 用
      ::vr::gpu_prio::monitor_t monitor;
      std::weak_ptr<::vr::session_state_t> session;  ///< monitor 目前這一場
      std::weak_ptr<::vr::session_state_t> state_session;  ///< 這一場已經查過主機狀態（§VR-GPU-STATE，每場最多一次）
      uint64_t state_owner = 0;  ///< 沒有 VR session 時改以擷取 scope 擋重複查詢
      std::vector<::vr::gpu_prio::sample_t> batch;
    };

    state_t &state() {
      static state_t s;
      return s;
    }

    kmt::PD3DKMTSetProcessSchedulingPriorityClass setter() {
      static const auto fn = [] {
        HMODULE gdi32 = GetModuleHandleA("GDI32");
        return gdi32 ? (kmt::PD3DKMTSetProcessSchedulingPriorityClass) GetProcAddress(gdi32, "D3DKMTSetProcessSchedulingPriorityClass") : nullptr;
      }();
      return fn;
    }

    /// 呼叫端持 state().mtx：先後兩次設定不會交錯
    bool apply(level_e level) {
      const auto set = setter();
      return set && SUCCEEDED(set(GetCurrentProcess(), level == level_e::high ? kmt::D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH : kmt::D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME));
    }

    /// 跟核心問這張卡的一項資訊（KMTQAITYPE_*）；問不到回 false
    bool query_adapter(const adapter_id_t &adapter, UINT type, void *data, UINT size) {
      HMODULE gdi32 = GetModuleHandleA("GDI32");
      if (!gdi32) {
        return false;
      }
      auto open_adapter = (kmt::PD3DKMTOpenAdapterFromLuid) GetProcAddress(gdi32, "D3DKMTOpenAdapterFromLuid");
      auto query_info = (kmt::PD3DKMTQueryAdapterInfo) GetProcAddress(gdi32, "D3DKMTQueryAdapterInfo");
      auto close_adapter = (kmt::PD3DKMTCloseAdapter) GetProcAddress(gdi32, "D3DKMTCloseAdapter");
      if (!open_adapter || !query_info || !close_adapter) {
        return false;
      }
      kmt::D3DKMT_OPENADAPTERFROMLUID oa = {LUID {adapter.luid_low, adapter.luid_high}};
      if (FAILED(open_adapter(&oa))) {
        return false;
      }
      kmt::D3DKMT_QUERYADAPTERINFO qi = {};
      qi.hAdapter = oa.hAdapter;
      qi.Type = type;
      qi.pPrivateDriverData = data;
      qi.PrivateDriverDataSize = size;
      const bool ok = SUCCEEDED(query_info(&qi));
      kmt::D3DKMT_CLOSEADAPTER ca = {oa.hAdapter};
      close_adapter(&ca);
      return ok;
    }

    struct host_adapter_t {
      adapter_id_t id;
      std::string name;
    };

    /// 這台主機的硬體顯示卡（照 DXGI 的順序）
    std::vector<host_adapter_t> list_adapters() {
      std::vector<host_adapter_t> out;
      dxgi::factory1_t factory;
      if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory))) {
        return out;
      }
      dxgi::adapter_t::pointer p {};
      for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &p)) && p; ++i) {
        dxgi::adapter_t adapter {p};
        DXGI_ADAPTER_DESC1 desc {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId != 0x1414) {
          out.push_back({{desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart, desc.VendorId}, utf_utils::to_utf8(desc.Description)});
        }
      }
      return out;
    }

    int64_t to_ns(std::chrono::steady_clock::time_point t) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    }

    void log_step(const ::vr::gpu_prio::step_t &step, bool applied) {
      const std::string stalls = std::format("game={:.0f}% stalls={}/{}s", step.game * 100, step.events, step.span_s) +
                                 (step.events > 0 ? std::format(" lane={} max={:.2f}ms usual={:.2f}ms", ::vr::gpu_prio::lane_name(step.lane), step.worst, step.usual) : std::string());
      const std::string before = std::format("{:.2f}/{:.2f}ms", step.before.p50, step.before.p95);
      const std::string now = std::format("{:.2f}/{:.2f}ms", step.now.p50, step.now.p95);
      if (step.why == why_e::confirmed) {
        BOOST_LOG(info) << "[VIPLE-VR-CAP] gpu-priority auto: high kept why=confirmed "sv << stalls << " send p50/p95="sv << now << " before="sv << before
                        << "; later sessions start high"sv;
        return;
      }
      BOOST_LOG(info) << "[VIPLE-VR-CAP] gpu-priority auto: "sv << level_name(step.from) << " -> "sv << level_name(step.to) << " why="sv << ::vr::gpu_prio::why_name(step.why)
                      << ' ' << stalls
                      << (step.why == why_e::stalls ? " send p50/p95="s + before : " send p50/p95="s + now + " before=" + before + "; staying realtime")
                      << (applied ? ""sv : " set-failed"sv);
    }
  }  // namespace

  hags_e query_hags(const adapter_id_t &adapter) {
    kmt::D3DKMT_WDDM_2_7_CAPS caps = {};
    if (!query_adapter(adapter, 70 /* KMTQAITYPE_WDDM_2_7_CAPS */, &caps, sizeof(caps))) {
      return hags_e::unknown;
    }
    return caps.HwSchEnabled ? hags_e::enabled : hags_e::disabled;
  }

  const char *hags_name(hags_e hags) {
    switch (hags) {
      case hags_e::disabled:
        return "disabled";
      case hags_e::enabled:
        return "enabled";
      case hags_e::unknown:
        return "unknown";
    }
    return "?";
  }

  void log_hags_once() {
    static std::atomic_bool done {false};
    if (done.load(std::memory_order_relaxed)) {
      return;
    }
    const auto adapters = list_adapters();
    if (adapters.empty() || done.exchange(true)) {
      return;
    }
    int index = 0;
    for (const auto &a : adapters) {
      // IddCx 虛擬顯示卡在 DXGI 會用渲染那張卡的名字多出現一次，不是另一張實體卡
      if (UINT type = 0; query_adapter(a.id, 15 /* KMTQAITYPE_ADAPTERTYPE */, &type, sizeof(type)) && (type & ::vr::adapter_rank::k_kmt_indirect_display)) {
        continue;
      }
      BOOST_LOG(info) << "[VIPLE-GPU] adapter="sv << index++ << " name=\""sv << a.name << "\" hags="sv << hags_name(query_hags(a.id));
    }
  }

  void enable_privilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
      return;
    }
    TOKEN_PRIVILEGES tp;
    if (LUID val; LookupPrivilegeValue(nullptr, SE_INC_BASE_PRIORITY_NAME, &val)) {
      tp.PrivilegeCount = 1;
      tp.Privileges[0].Luid = val;
      tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
      if (!AdjustTokenPrivileges(token, false, &tp, sizeof(tp), nullptr, nullptr)) {
        BOOST_LOG(warning) << "Could not set privilege to increase GPU priority";
      }
    }
    CloseHandle(token);
  }

  base_e set_base(level_e level) {
    if (!setter()) {
      return base_e::unavailable;
    }
    auto &s = state();
    std::lock_guard lock(s.mtx);
    s.base = level;
    if (s.active > 0) {
      return base_e::deferred;
    }
    return apply(level) ? base_e::applied : base_e::failed;
  }

  capture_scope::capture_scope(path_e path, const std::string &shape, std::optional<adapter_id_t> adapter) {
    log_hags_once();  // 這個行程可能還沒有初始化過桌面擷取
    std::vector<adapter_id_t> adapters;
    if (adapter) {
      adapters.push_back(*adapter);
    } else {
      for (const auto &a : list_adapters()) {
        adapters.push_back(a.id);
      }
    }
    // NVIDIA 驅動在「HAGS 開著＋REALTIME」有沒修好的當機，nvenc_realtime_hags 就是給這件事的開關（同 display_base.cpp）
    bool nvidia = false;
    level_e allowed = level_e::realtime;
    std::string key = ::vr::gpu_prio::path_name(path);
    for (const auto &a : adapters) {
      key += std::format(":{:08x}{:08x}", static_cast<uint32_t>(a.luid_high), a.luid_low);
      if (a.vendor == k_nvidia) {
        nvidia = true;
        if (!config::video.nv_realtime_hags && query_hags(a) == hags_e::enabled) {
          allowed = level_e::high;
        }
      }
    }
    const bool want_realtime = config::vr.gpu_priority == config::vr_t::gpu_priority_e::realtime;
    // 停頓只在 NVIDIA 的卡上量到過；其他廠牌維持原樣
    const bool automatic = want_realtime && allowed == level_e::realtime && nvidia && path != path_e::clip;
    const auto session = ::vr::active();
    const auto now = to_ns(std::chrono::steady_clock::now());
    enable_privilege();  // 這個行程可能還沒有初始化過桌面擷取（探測結果有快取）

    auto &s = state();
    std::lock_guard lock(s.mtx);
    id_ = ++s.last_id;
    s.owner = id_;
    ++s.active;
    s.fallback = allowed;
    bool resumed = false;
    if (automatic) {
      resumed = session && s.monitor.started() && s.monitor.path() == path && s.session.lock() == session;
      if (resumed) {
        s.monitor.resume(now);
      } else {
        s.monitor.start(now, path, key, shape);
      }
    } else {
      s.monitor.stop();
    }
    s.session = session;
    inbox().enable(automatic && s.monitor.watching());
    const level_e during = !want_realtime ? level_e::high : (automatic ? s.monitor.level() : allowed);
    const bool ok = apply(during);
    const auto how = !automatic ? "off"sv : (resumed ? "resumed"sv : (!s.monitor.watching() ? "off-last-session"sv : (during == level_e::high ? "high-last-session"sv : "watch"sv)));
    BOOST_LOG(info) << "[VIPLE-VR-CAP] gpu-priority="sv << level_name(during) << " (was "sv << level_name(s.base.value_or(allowed)) << ')'
                    << (want_realtime ? " vr_gpu_priority=realtime"sv : ""sv) << " auto="sv << how << " path="sv << ::vr::gpu_prio::path_name(path)
                    << (ok ? ""sv : " set-failed"sv);
  }

  capture_scope::~capture_scope() {
    auto &s = state();
    std::lock_guard lock(s.mtx);
    if (s.owner == id_) {
      s.owner = 0;
      inbox().enable(false);
    }
    if (--s.active == 0) {
      apply(s.base.value_or(s.fallback));
    }
  }

  void capture_scope::evaluate(std::chrono::steady_clock::time_point now) {
    auto &s = state();
    std::unique_lock lock(s.mtx);
    if (s.owner != id_ || !s.monitor.watching()) {
      return;
    }
    inbox().drain(s.batch);
    for (const auto &sample : s.batch) {
      s.monitor.add(sample);
    }
    const auto step = s.monitor.tick(to_ns(now));
    if (!step) {
      return;
    }
    bool applied = true;
    if (step.from != step.to) {
      applied = apply(step.to);
      if (!applied) {
        s.monitor.give_up(step.from);
      }
    }
    log_step(step, applied);
    if (!s.monitor.watching()) {
      inbox().enable(false);
    }
    if (step.why == why_e::stalls) {
      // §VR-GPU-STATE：判定反覆停頓、要降級的那一刻，在背景查一次主機狀態；每場最多一次，不卡擷取或編碼執行緒
      bool probe = false;
      if (const auto session = s.session.lock()) {
        if (s.state_session.lock() != session) {
          s.state_session = session;
          probe = true;
        }
      } else if (s.state_owner != id_) {
        s.state_owner = id_;
        probe = true;
      }
      if (probe) {
        const bool downgraded = applied;
        lock.unlock();
        gpu_state::query_async([downgraded](gpu_state::host_state_t state) {
          BOOST_LOG(info) << gpu_state::format_line(state);
          if (downgraded && gpu_state::suggest_reboot(state)) {
            BOOST_LOG(warning) << "[VIPLE-VR-GPU-STATE] hint: recurring stalls lowered the GPU priority to high after graphics driver errors since boot; "
                                  "restarting the host usually fixes this state"sv;
          }
        });
      }
    }
  }

}  // namespace platf::gpu_prio
