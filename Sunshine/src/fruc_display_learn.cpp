/**
 * @file src/fruc_display_learn.cpp
 * @brief §FRUC-HOSTHZ：見標頭。
 */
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
#include "gpu_load.h"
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

  static std::shared_ptr<target_t> begin_key(std::string key, bool raise_unknown, bool resumed) {
    auto target = std::make_shared<target_t>();
    target->key = std::move(key);
    std::lock_guard lock {store.mutex};
    load_locked();
    const auto state = state_locked(target->key);
    const bool same_play = resumed && store.play_key == target->key;
    target->raise = same_play ? store.play_raise : state == state_e::raise || (raise_unknown && state == state_e::unknown);
    store.play_key = target->key;
    store.play_raise = target->raise;
    store.current = target;
    BOOST_LOG(info) << "[VIPLE-FRUC-HOSTHZ] "sv << (raise_unknown ? "desktop session: the desktop is "sv : "this game is "sv) << name(state) << (same_play ? " (reconnected, same choice as before)"sv : ""sv)
                    << (target->raise ? ", asking for twice the stream rate"sv : ", keeping the stream rate"sv);
    return target;
  }

  std::shared_ptr<target_t> begin(int app_id, int width, int height, int fps, bool resumed) {
    return begin_key(std::format("{}:{}x{}@{}", app_id, width, height, fps), false, resumed);
  }

  std::shared_ptr<target_t> begin_desktop(int width, int height, int fps, bool resumed) {
    return begin_key(std::format("desktop:{}x{}@{}", width, height, fps), true, resumed);
  }

  std::shared_ptr<target_t> current() {
    std::lock_guard lock {store.mutex};
    return store.current;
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
      const auto gpu = gpu_load::make();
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
        if (const auto pct = gpu->sample(); pct && loads.size() < 2000) {
          loads.push_back(*pct);
        }
      }
      finish(*target, loads);
    }};
  }
}  // namespace fruc_display_learn
