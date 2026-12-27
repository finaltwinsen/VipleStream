/**
 * @file src/platform/windows/fruc_display_learn.cpp
 * @brief §FRUC-HOSTHZ：見標頭。
 */
// clang-format off
#include <winsock2.h>
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
// clang-format on

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "fruc_display_learn.h"
#include "src/file_handler.h"
#include "src/fruc_display_rate.h"
#include "src/logging.h"
#include "src/platform/common.h"

using namespace std::literals;

namespace fruc_display_learn {
  namespace {
    using fruc_display_rate::state_e;

    /// 檔案最多記這麼多個；滿了就從頭學，不做淘汰順序
    constexpr std::size_t k_max_entries = 300;

    struct store_t {
      std::mutex mutex;
      bool loaded = false;
      std::map<std::string, state_e> items;
      std::string key;  ///< 目前這一場；空＝沒有補幀場次設定過顯示器
      bool raised = false;
    } store;

    std::string file_path() {
      return (platf::appdata() / "fruc_display_rate.json").string();
    }

    std::string_view name(state_e s) {
      switch (s) {
        case state_e::raise:
          return "raise"sv;
        case state_e::full:
          return "full"sv;
        default:
          return "unknown"sv;
      }
    }

    /// 呼叫端持有 store.mutex。檔案不在或壞掉就當作沒學過
    void load_locked() {
      if (store.loaded) {
        return;
      }
      store.loaded = true;
      std::error_code ec;
      const auto path = file_path();
      if (!std::filesystem::exists(path, ec)) {
        return;
      }
      const auto j = nlohmann::json::parse(file_handler::read_file(path.c_str()), nullptr, false);
      if (!j.is_object()) {
        return;
      }
      for (const auto &[k, v] : j.items()) {
        if (v.is_string() && store.items.size() < k_max_entries) {
          const auto s = v.get<std::string>();
          if (s == "raise") {
            store.items[k] = state_e::raise;
          } else if (s == "full") {
            store.items[k] = state_e::full;
          }
        }
      }
    }

    void save_locked() {
      nlohmann::json j = nlohmann::json::object();
      for (const auto &[k, s] : store.items) {
        if (s != state_e::unknown) {
          j[k] = std::string {name(s)};
        }
      }
      if (file_handler::write_file(file_path().c_str(), j.dump(1))) {
        BOOST_LOG(warning) << "[VIPLE-FRUC-HOSTHZ] could not save what was learned about this game"sv;
      }
    }

    /// 兩次 sample() 之間最忙的那個 3D 引擎的平均使用率（任何廠牌都有的 Windows 計數器）
    class gpu_load_t {
    public:
      gpu_load_t() {
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
          query_ = nullptr;
          return;
        }
        if (PdhAddEnglishCounterW(query_, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &counter_) != ERROR_SUCCESS) {
          PdhCloseQuery(query_);
          query_ = nullptr;
          return;
        }
        PdhCollectQueryData(query_);  // 使用率要兩次取樣相減，第一次只是起點
      }

      ~gpu_load_t() {
        if (query_) {
          PdhCloseQuery(query_);
        }
      }

      gpu_load_t(const gpu_load_t &) = delete;
      gpu_load_t &operator=(const gpu_load_t &) = delete;

      std::optional<double> sample() {
        if (!query_ || PdhCollectQueryData(query_) != ERROR_SUCCESS) {
          return std::nullopt;
        }
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA) || !bytes) {
          return std::nullopt;
        }
        std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> buffer(bytes / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) + 1);
        bytes = static_cast<DWORD>(buffer.size() * sizeof(PDH_FMT_COUNTERVALUE_ITEM_W));
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, buffer.data()) != ERROR_SUCCESS) {
          return std::nullopt;
        }
        // 名稱是 pid_<行程>_luid_<顯示卡>_phys_<n>_eng_<n>_engtype_3D：同一張卡同一個引擎的各行程加起來
        std::map<std::wstring_view, double> engines;
        for (DWORD i = 0; i < count; ++i) {
          const auto &it = buffer[i];
          if (it.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && it.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) {
            continue;
          }
          const std::wstring_view instance {it.szName};
          const auto at = instance.find(L"luid_"sv);
          if (at != std::wstring_view::npos) {
            engines[instance.substr(at)] += it.FmtValue.doubleValue;
          }
        }
        if (engines.empty()) {
          return std::nullopt;
        }
        double top = 0;
        for (const auto &[engine, pct] : engines) {
          top = std::max(top, pct);
        }
        return std::min(top, 100.0);
      }

    private:
      PDH_HQUERY query_ = nullptr;
      PDH_HCOUNTER counter_ = nullptr;
    };

    void finish(const std::string &key, bool raised, const std::vector<double> &loads) {
      std::lock_guard lock {store.mutex};
      load_locked();
      const auto it = store.items.find(key);
      const auto before = it == store.items.end() ? state_e::unknown : it->second;
      const auto after = fruc_display_rate::learn(before, raised, loads);
      std::string list;
      for (const double v : loads) {
        list += std::format("{}{:.0f}", list.empty() ? "" : ",", v);
      }
      BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] session over: display at "sv << (raised ? 2 : 1) << "x, gpu load every 10 s ["sv << list << "], learned "sv
                      << name(before) << " -> "sv << name(after);
      if (after == before) {
        return;
      }
      if (store.items.size() >= k_max_entries) {
        store.items.clear();
      }
      store.items[key] = after;
      save_locked();
    }
  }  // namespace

  bool begin(int app_id, int width, int height, int fps) {
    std::lock_guard lock {store.mutex};
    load_locked();
    store.key = std::format("{}:{}x{}@{}", app_id, width, height, fps);
    store.raised = false;
    const auto it = store.items.find(store.key);
    const auto state = it == store.items.end() ? state_e::unknown : it->second;
    BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] frame interpolation session: this game is "sv << name(state) << (state == state_e::raise ? ", asking for twice the stream rate"sv : ", keeping the stream rate"sv);
    return state == state_e::raise;
  }

  void raised() {
    std::lock_guard lock {store.mutex};
    store.raised = true;
  }

  watch_t::watch_t(bool enabled) {
    if (!enabled) {
      return;
    }
    std::string key;
    bool raised_now = false;
    {
      std::lock_guard lock {store.mutex};
      key = store.key;
      raised_now = store.raised;
    }
    if (key.empty()) {
      return;
    }
    worker_ = std::jthread {[key = std::move(key), raised_now](std::stop_token stop) {
      platf::set_thread_name("fruc::gpu_load");
      gpu_load_t gpu;
      std::vector<double> loads;
      std::mutex m;
      std::condition_variable_any cv;
      std::unique_lock lock {m};
      while (!cv.wait_for(lock, stop, 10s, [] {
        return false;
      }) &&
             !stop.stop_requested()) {
        if (const auto pct = gpu.sample(); pct && loads.size() < 2000) {
          loads.push_back(*pct);
        }
      }
      finish(key, raised_now, loads);
    }};
  }
}  // namespace fruc_display_learn
