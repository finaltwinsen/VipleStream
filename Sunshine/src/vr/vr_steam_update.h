/**
 * @file src/vr/vr_steam_update.h
 * @brief §VR-UPDATE-WAIT：Steam 拒絕啟動時，這款遊戲是不是剛好在更新、更新完了沒。
 *
 * 純邏輯，只用標準函式庫，單元測試見 tests/unit/test_vr_steam_update.cpp（整段用真實的 content_log）。
 *
 * 只看 `logs/content_log.txt` 的一種行，它帶著這款遊戲目前全部的旗標：
 *   [時間] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,Update Started,
 *   [時間] AppID 488310 state changed : Fully Installed,
 * 不看其他行的原因（真實紀錄）：
 *   - 下載期間同一款可以 39 分鐘沒有新的一行，不能用「多久沒寫」判斷卡住。
 *   - `update canceled … (Suspended)` 在更新中途是常態（讓位給著色器或別款），一秒內就接著更新，不是使用者按了暫停。
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace vr::steam_update {
  /// 還有更新、但 Steam 一直沒在跑它（被暫停、排在別款後面）：等這麼久就放棄
  constexpr int64_t k_not_running_ms = 60 * 1000;
  /// 開場時往回讀這麼多，找更新在開場之前就開始的情況
  constexpr std::streamoff k_seed_bytes = 1024 * 1024;

  struct state_t {
    bool pending = false;  ///< 有任何 Update 旗標：還沒更新完
    bool running = false;  ///< Steam 正在更新它
    bool installed = false;
    bool app_running = false;  ///< state changed 的旗標帶著 App Running：Steam 還認為這款在跑
  };

  namespace detail {
    /// 旗標清單是逗號分隔；只認完整名稱，避免 Update 之類的片段誤中
    inline bool has_flag(std::string_view flags, std::string_view want) {
      size_t pos = 0;
      while (pos <= flags.size()) {
        const size_t end = flags.find(',', pos);
        std::string_view tok = flags.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t' || tok.front() == '\r')) {
          tok.remove_prefix(1);
        }
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t' || tok.back() == '\r')) {
          tok.remove_suffix(1);
        }
        if (tok == want) {
          return true;
        }
        if (end == std::string_view::npos) {
          break;
        }
        pos = end + 1;
      }
      return false;
    }
  }  // namespace detail

  /// 不是這款遊戲的 `state changed` 行就回 nullopt
  inline std::optional<state_t> parse_state(std::string_view line, uint32_t appid) {
    const std::string head = "] AppID " + std::to_string(appid) + " state changed : ";
    const auto at = line.find(head);
    if (at == std::string_view::npos) {
      return std::nullopt;
    }
    const auto flags = line.substr(at + head.size());
    state_t s;
    s.pending = flags.find("Update ") != std::string_view::npos;
    s.running = flags.find("Update Running") != std::string_view::npos;
    s.installed = flags.find("Fully Installed") != std::string_view::npos;
    s.app_running = detail::has_flag(flags, "App Running");
    return s;
  }

  class tracker_t {
  public:
    explicit tracker_t(uint32_t appid):
        appid_(appid) {
    }

    /// 旗標一直有效到下一行為止，所以開場前最後的那一行也算數
    void seed(const std::filesystem::path &path) {
      std::ifstream f(path, std::ios::binary);
      if (!f) {
        return;
      }
      f.seekg(0, std::ios::end);
      const std::streamoff size = f.tellg();
      f.seekg(size > k_seed_bytes ? size - k_seed_bytes : 0);
      for (std::string line; std::getline(f, line);) {
        feed(line);
      }
    }

    void feed(std::string_view line) {
      if (const auto s = parse_state(line, appid_)) {
        state_ = *s;
        seen_ = true;
      } else if (line.find("] Client version: ") != std::string_view::npos) {
        // Steam 剛啟動：之前那個 Steam 沒寫到結束（當掉、被強制關閉）的話，App Running 與 Update Running 會一直留在
        // 紀錄裡，不能再算數。還沒更新完（pending）照留，新的 Steam 接著更新時會再寫一行
        state_.app_running = false;
        state_.running = false;
      }
    }

    bool seen() const {
      return seen_;
    }

    bool pending() const {
      return state_.pending;
    }

    bool running() const {
      return state_.running;
    }

    bool installed() const {
      return state_.installed;
    }

    bool app_running() const {
      return state_.app_running;
    }

    bool done() const {
      return state_.installed && !state_.pending;
    }

  private:
    uint32_t appid_;
    state_t state_;
    bool seen_ = false;
  };

  enum class wait_action_e : uint8_t {
    wait,
    resend,  ///< 更新完了：再送一次啟動
    give_up,  ///< reason 說明原因
  };

  struct wait_tick_t {
    wait_action_e action = wait_action_e::wait;
    const char *reason = "";
  };

  class wait_t {
  public:
    wait_t(int64_t now_ms, int64_t max_wait_ms):
        start_ms_(now_ms),
        running_ms_(now_ms),
        max_wait_ms_(max_wait_ms) {
    }

    wait_tick_t tick(const tracker_t &t, int64_t now_ms) {
      if (t.done()) {
        return {wait_action_e::resend, "update finished"};
      }
      if (t.running()) {
        running_ms_ = now_ms;
      }
      if (now_ms - running_ms_ >= k_not_running_ms) {
        return {wait_action_e::give_up, "Steam is not updating it: paused, or waiting behind other downloads"};
      }
      if (now_ms - start_ms_ >= max_wait_ms_) {
        return {wait_action_e::give_up, "it takes too long"};
      }
      return {};
    }

  private:
    int64_t start_ms_;
    int64_t running_ms_;
    int64_t max_wait_ms_;
  };
}  // namespace vr::steam_update
