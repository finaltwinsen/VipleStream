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

    /// 「吃滿」過這麼多天再試一次：遊戲設定、驅動或顯示卡可能換了
    constexpr long long k_full_days = 30;

    struct entry_t {
      state_e state = state_e::unknown;
      long long day = 0;  ///< 記下的日子（1970 起算）
    };

    struct store_t {
      std::mutex mutex;
      bool loaded = false;
      std::map<std::string, entry_t> items;
      std::shared_ptr<target_t> current;  ///< 最近一次設定顯示器的遊戲；空＝那次不是兩倍補幀的遊戲
      std::string play_key;  ///< 這次遊玩（/launch 起）是哪個遊戲
      bool play_raise = false;  ///< 這次遊玩一開始的決定
    } store;

    long long today() {
      return std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()).time_since_epoch().count();
    }

    /// 呼叫端持有 store.mutex
    state_e state_locked(const std::string &key) {
      const auto it = store.items.find(key);
      if (it == store.items.end() || (it->second.state == state_e::full && today() - it->second.day >= k_full_days)) {
        return state_e::unknown;
      }
      return it->second.state;
    }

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
        if (!v.is_object() || !v.contains("state") || !v["state"].is_string() || !v.contains("day") || !v["day"].is_number_integer() ||
            store.items.size() >= k_max_entries) {
          continue;
        }
        const auto s = v["state"].get<std::string>();
        if (s == "raise" || s == "full") {
          store.items[k] = {s == "raise" ? state_e::raise : state_e::full, v["day"].get<long long>()};
        }
      }
    }

    void save_locked() {
      nlohmann::json j = nlohmann::json::object();
      for (const auto &[k, e] : store.items) {
        if (e.state != state_e::unknown) {
          j[k] = {{"state", std::string {name(e.state)}}, {"day", e.day}};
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

    void set_locked(const std::string &key, state_e state) {
      if (store.items.size() >= k_max_entries) {
        store.items.clear();
      }
      store.items[key] = {state, today()};
      save_locked();
    }

    void finish(const target_t &target, const std::vector<double> &loads) {
      std::lock_guard lock {store.mutex};
      load_locked();
      const bool raised = target.raised;
      const auto before = state_locked(target.key);
      const auto after = fruc_display_rate::learn(before, raised, loads);
      std::string list;
      for (const double v : loads) {
        list += std::format("{}{:.0f}", list.empty() ? "" : ",", v);
      }
      BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] session over: display at "sv << (raised ? 2 : 1) << "x, gpu load every 10 s ["sv << list << "], learned "sv
                      << name(before) << " -> "sv << name(after);
      if (after != before) {
        set_locked(target.key, after);
      }
    }
  }  // namespace

  void clear() {
    std::lock_guard lock {store.mutex};
    store.current.reset();
  }

  std::shared_ptr<target_t> begin(int app_id, int width, int height, int fps, bool resumed) {
    auto target = std::make_shared<target_t>();
    target->key = std::format("{}:{}x{}@{}", app_id, width, height, fps);
    std::lock_guard lock {store.mutex};
    load_locked();
    const auto state = state_locked(target->key);
    const bool same_play = resumed && store.play_key == target->key;
    target->raise = same_play ? store.play_raise : state == state_e::raise;
    store.play_key = target->key;
    store.play_raise = target->raise;
    store.current = target;
    BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] frame interpolation session: this game is "sv << name(state) << (same_play ? " (reconnected, same choice as before)"sv : ""sv)
                    << (target->raise ? ", asking for twice the stream rate"sv : ", keeping the stream rate"sv);
    return target;
  }

  void unavailable(const std::shared_ptr<target_t> &target) {
    std::lock_guard lock {store.mutex};
    load_locked();
    target->raised = false;
    if (store.play_key == target->key) {
      store.play_raise = false;
    }
    set_locked(target->key, state_e::full);
  }

  watch_t::watch_t(bool enabled) {
    if (!enabled) {
      return;
    }
    std::shared_ptr<target_t> target;
    {
      std::lock_guard lock {store.mutex};
      target = store.current;
    }
    if (!target) {
      return;
    }
    worker_ = std::jthread {[target = std::move(target)](std::stop_token stop) {
      platf::set_thread_name("fruc::gpu_load");
      gpu_load_t gpu;
      std::vector<double> loads;
      std::mutex m;
      std::condition_variable_any cv;
      std::unique_lock lock {m};
      while (!stop.stop_requested()) {
        cv.wait_for(lock, stop, 10s, [] {
          return false;
        });
        if (stop.stop_requested()) {
          break;  // 不滿 10 秒的尾巴不算
        }
        if (const auto pct = gpu.sample(); pct && loads.size() < 2000) {
          loads.push_back(*pct);
        }
      }
      finish(*target, loads);
    }};
  }
}  // namespace fruc_display_learn
