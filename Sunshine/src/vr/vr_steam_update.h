/**
 * @file src/vr/vr_steam_update.h
 * @brief §VR-UPDATE-WAIT（2026-12-24）：Steam 開 VR 遊戲時剛好在更新，啟動回報失敗（AppError_19）不要直接結束。
 *
 * Steam 的 `logs/content_log.txt`（Windows 與 Linux 同一個相對路徑）會寫這款遊戲的更新狀態與下載進度：
 *   AppID 488310 App update changed : Running Update,
 *   AppID 488310 update started : download 2273632/37435328, store 0/0, ...
 *   AppID 488310 finished update, 1 mounted depots (BuildID ...) : ...
 *   AppID 488310 state changed : Fully Installed,
 *   AppID 488310 scheduler finished : removed from schedule (result No Error, state 0xc)
 *
 * 這個檔案只放平台無關、可以單獨編譯的純邏輯（只用標準函式庫）：
 *   - parse_line()：解析一行 content_log，只認得更新相關的狀態、進度與結果。
 *   - tracker_t：只吃指定 AppID 的行，記住現在是不是還在更新、暫停、失敗或已完成（Fully Installed 且沒有 Update 旗標）。
 *     輪替後的新檔照樣往同一個 tracker 餵，不重置狀態；別款遊戲的行一律不算。
 *   - wait_t：等待更新的狀態機。完成後只要求重送一次啟動；更新失敗、被暫停、進度太久沒動、
 *     使用者停止場次或總等待超過時限都會回報原因並結束。總等待上限由呼叫端傳入既有的 k_steam_busy_max（20 分鐘）。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace vr::steam_update {
  /// Steam 忙著準備遊戲的既有上限（orchestrator 的 k_steam_busy_max，20 分鐘）；等待更新不超過它
  constexpr int64_t k_wait_max_ms = 20LL * 60 * 1000;
  /// content_log 的下載進度這麼久沒有變化就當成卡住（總等待上限仍然是上面的 20 分鐘）
  constexpr int64_t k_stall_ms = 5LL * 60 * 1000;

  enum class line_kind_e : uint8_t {
    none,  ///< 不是這一包認得的更新行
    update_started,  ///< `update started : download <done>/<total>, ...`
    update_progress,  ///< 後續的進度行（有 `download <done>/<total>`）
    running_update,  ///< `App update changed : Running Update,` 等進行中狀態
    update_paused,  ///< 更新被暫停／停止
    update_failed,  ///< 更新失敗
    update_finished,  ///< `finished update, ...`
    state_changed,  ///< `state changed : <狀態>,`（例 Fully Installed、Update Required）
    scheduler_finished,  ///< `scheduler finished : removed from schedule (result ...)`
  };

  struct content_line_t {
    uint32_t appid = 0;
    line_kind_e kind = line_kind_e::none;
    bool has_progress = false;
    uint64_t downloaded = 0;
    uint64_t total = 0;
    std::string state;  ///< state changed 的狀態文字，或 update changed／scheduler finished 的原因文字
  };

  namespace detail {
    inline char ascii_lower(char c) {
      return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }

    inline bool icontains(std::string_view hay, std::string_view needle) {
      if (needle.empty()) {
        return true;
      }
      if (hay.size() < needle.size()) {
        return false;
      }
      for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        size_t j = 0;
        for (; j < needle.size(); ++j) {
          if (ascii_lower(hay[i + j]) != ascii_lower(needle[j])) {
            break;
          }
        }
        if (j == needle.size()) {
          return true;
        }
      }
      return false;
    }

    inline bool istarts_with(std::string_view s, std::string_view prefix) {
      if (s.size() < prefix.size()) {
        return false;
      }
      for (size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_lower(s[i]) != ascii_lower(prefix[i])) {
          return false;
        }
      }
      return true;
    }

    inline size_t ifind(std::string_view hay, std::string_view needle) {
      if (needle.empty()) {
        return 0;
      }
      if (hay.size() < needle.size()) {
        return std::string_view::npos;
      }
      for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        size_t j = 0;
        for (; j < needle.size(); ++j) {
          if (ascii_lower(hay[i + j]) != ascii_lower(needle[j])) {
            break;
          }
        }
        if (j == needle.size()) {
          return i;
        }
      }
      return std::string_view::npos;
    }

    inline std::string trim_commas_spaces(std::string_view s) {
      while (!s.empty() && (s.front() == ' ' || s.front() == ',' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (s.back() == ' ' || s.back() == ',' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
      }
      return std::string(s);
    }

    inline bool read_u64(std::string_view s, size_t &pos, uint64_t &out) {
      const size_t start = pos;
      uint64_t v = 0;
      constexpr uint64_t k_max = std::numeric_limits<uint64_t>::max();
      while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        const uint64_t d = static_cast<uint64_t>(s[pos] - '0');
        if (v > (k_max - d) / 10) {
          return false;
        }
        v = v * 10 + d;
        ++pos;
      }
      if (pos == start) {
        return false;
      }
      out = v;
      return true;
    }

    /// 找 `download <done>/<total>`（允許等號與空白）
    inline bool parse_download(std::string_view s, uint64_t &done, uint64_t &total) {
      const size_t at = ifind(s, "download");
      if (at == std::string_view::npos) {
        return false;
      }
      size_t p = at + 8;
      while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '=' || s[p] == ':')) {
        ++p;
      }
      uint64_t d = 0;
      if (!read_u64(s, p, d)) {
        return false;
      }
      while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) {
        ++p;
      }
      if (p >= s.size() || s[p] != '/') {
        return false;
      }
      ++p;
      while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) {
        ++p;
      }
      uint64_t t = 0;
      if (!read_u64(s, p, t)) {
        return false;
      }
      done = d;
      total = t;
      return true;
    }

    inline line_kind_e paused_or_failed(std::string_view s) {
      if (icontains(s, "paused") || icontains(s, "suspend") || icontains(s, "stopped")) {
        return line_kind_e::update_paused;
      }
      if (icontains(s, "failed") || icontains(s, "error")) {
        return line_kind_e::update_failed;
      }
      return line_kind_e::none;
    }
  }  // namespace detail

  /**
   * @brief 解析一行 Steam content_log。不是 `AppID <數字> <動作>` 的行回 nullopt；與更新無關的 AppID 行回 kind=none。
   */
  inline std::optional<content_line_t> parse_line(std::string_view line) {
    constexpr std::string_view k_head = "AppID ";
    size_t search = 0;
    while (true) {
      const size_t at = line.find(k_head, search);
      if (at == std::string_view::npos) {
        return std::nullopt;
      }
      size_t pos = at + k_head.size();
      uint64_t id = 0;
      if (detail::read_u64(line, pos, id) && id <= 0xFFFFFFFFull && pos < line.size() && line[pos] == ' ') {
        content_line_t r;
        r.appid = static_cast<uint32_t>(id);
        while (pos < line.size() && line[pos] == ' ') {
          ++pos;
        }
        const std::string_view rest = line.substr(pos);

        if (detail::istarts_with(rest, "App update changed")) {
          const size_t colon = rest.find(':');
          const std::string_view status = detail::trim_commas_spaces(colon == std::string_view::npos ? std::string_view {} : rest.substr(colon + 1));
          r.state = std::string(status);
          const line_kind_e pf = detail::paused_or_failed(status);
          if (pf != line_kind_e::none) {
            r.kind = pf;
          } else if (detail::icontains(status, "update") || detail::icontains(status, "download") || detail::icontains(status, "verif") ||
                     detail::icontains(status, "prealloc")) {
            r.kind = line_kind_e::running_update;
          }
          r.has_progress = detail::parse_download(rest, r.downloaded, r.total);
        } else if (detail::istarts_with(rest, "update started")) {
          r.kind = line_kind_e::update_started;
          r.has_progress = detail::parse_download(rest, r.downloaded, r.total);
        } else if (detail::istarts_with(rest, "finished update") || detail::istarts_with(rest, "update finished")) {
          r.kind = line_kind_e::update_finished;
          r.has_progress = detail::parse_download(rest, r.downloaded, r.total);
        } else if (detail::istarts_with(rest, "state changed")) {
          const size_t colon = rest.find(':');
          const std::string_view status = detail::trim_commas_spaces(colon == std::string_view::npos ? std::string_view {} : rest.substr(colon + 1));
          r.kind = line_kind_e::state_changed;
          r.state = std::string(status);
          r.has_progress = detail::parse_download(rest, r.downloaded, r.total);
        } else if (detail::istarts_with(rest, "scheduler finished")) {
          const size_t colon = rest.find(':');
          r.kind = line_kind_e::scheduler_finished;
          r.state = detail::trim_commas_spaces(colon == std::string_view::npos ? rest : rest.substr(colon + 1));
          r.has_progress = detail::parse_download(rest, r.downloaded, r.total);
        } else if (detail::istarts_with(rest, "update")) {
          const line_kind_e pf = detail::paused_or_failed(rest);
          if (pf != line_kind_e::none) {
            r.kind = pf;
          } else if (detail::icontains(rest, "finished")) {
            r.kind = line_kind_e::update_finished;
          } else if (detail::icontains(rest, "started")) {
            r.kind = line_kind_e::update_started;
          } else if (detail::icontains(rest, "progress") || detail::icontains(rest, "changed") || detail::ifind(rest, "download") != std::string_view::npos) {
            r.kind = line_kind_e::update_progress;
          } else {
            r.kind = line_kind_e::none;
          }
          r.has_progress = detail::parse_download(rest, r.downloaded, r.total);
        }
        return r;
      }
      search = at + 1;
    }
  }

  enum class state_e : uint8_t {
    none,  ///< 還沒看到這款遊戲的更新
    updating,  ///< 正在更新（含下載、佇列中、已開始但還沒 Fully Installed）
    paused,  ///< 更新被暫停或停止
    failed,  ///< 更新失敗
    done,  ///< 看過 Fully Installed 而且沒有 Update 旗標
  };

  /**
   * @brief 追蹤一款遊戲在 content_log 的更新狀態。只吃這款 AppID 的行；同一行重複出現不重設計時，
   *        只有狀態或下載進度真的變了才更新 last_activity_ms()（給 wait_t 判斷進度是否卡住）。
   */
  class tracker_t {
  public:
    explicit tracker_t(uint32_t appid = 0): appid_(appid) {}

    uint32_t appid() const {
      return appid_;
    }

    /// 回傳這一行是不是這款遊戲的更新行（已辨認並處理）
    bool feed(std::string_view line, int64_t now_ms) {
      const auto p = parse_line(line);
      if (!p || p->appid != appid_ || p->kind == line_kind_e::none) {
        return false;
      }
      bool activity = false;
      const auto note_progress = [&]() {
        if (!p->has_progress) {
          return;
        }
        if (!have_progress_ || p->downloaded != downloaded_ || p->total != total_) {
          have_progress_ = true;
          downloaded_ = p->downloaded;
          total_ = p->total;
          activity = true;
        }
      };
      switch (p->kind) {
        case line_kind_e::update_started:
        case line_kind_e::running_update:
          if (state_ != state_e::updating || !update_flag_ || fully_installed_) {
            state_ = state_e::updating;
            update_flag_ = true;
            fully_installed_ = false;
            activity = true;
          }
          note_progress();
          break;
        case line_kind_e::update_progress:
          // 已經 Fully Installed 之後才到的進度行是收尾時 flush 出來的舊資料，不可把完成狀態退回去
          if (state_ != state_e::done) {
            if (state_ != state_e::updating || !update_flag_ || fully_installed_) {
              state_ = state_e::updating;
              update_flag_ = true;
              fully_installed_ = false;
              activity = true;
            }
            note_progress();
          }
          break;
        case line_kind_e::update_paused:
          if (state_ != state_e::paused) {
            state_ = state_e::paused;
            activity = true;
          }
          update_flag_ = true;
          fully_installed_ = false;
          note_progress();
          break;
        case line_kind_e::update_failed:
          if (state_ != state_e::failed) {
            state_ = state_e::failed;
            activity = true;
          }
          update_flag_ = true;
          fully_installed_ = false;
          note_progress();
          break;
        case line_kind_e::update_finished:
          if (!update_finished_) {
            update_finished_ = true;
            activity = true;
          }
          // 只看到 finished update 還不可以重送：要等 Fully Installed 且 Update 旗標清掉
          if (state_ != state_e::done) {
            if (state_ != state_e::updating) {
              state_ = state_e::updating;
              activity = true;
            }
            update_flag_ = true;
            fully_installed_ = false;
          }
          note_progress();
          break;
        case line_kind_e::state_changed: {
          const bool paused = detail::icontains(p->state, "pause") || detail::icontains(p->state, "suspend") || detail::icontains(p->state, "stopped");
          const bool failed = detail::icontains(p->state, "failed") || detail::icontains(p->state, "error");
          const bool upd = detail::icontains(p->state, "update");
          const bool fully = detail::icontains(p->state, "fully installed");
          state_e ns = state_;
          bool nuf = update_flag_;
          bool nfi = fully_installed_;
          if (paused) {
            ns = state_e::paused;
            nuf = true;
            nfi = false;
          } else if (failed) {
            ns = state_e::failed;
            nuf = true;
            nfi = false;
          } else if (upd) {
            // 已經完成就不要再被舊的 Update 狀態行拉回去
            if (state_ != state_e::done) {
              ns = state_e::updating;
              nuf = true;
              nfi = false;
            }
          } else if (fully) {
            ns = state_e::done;
            nuf = false;
            nfi = true;
          }
          if (ns != state_ || nuf != update_flag_ || nfi != fully_installed_) {
            state_ = ns;
            update_flag_ = nuf;
            fully_installed_ = nfi;
            activity = true;
          }
          note_progress();
          break;
        }
        case line_kind_e::scheduler_finished: {
          const bool no_error = detail::icontains(p->state, "no error");
          const bool error = !no_error && (detail::icontains(p->state, "error") || detail::icontains(p->state, "fail"));
          if (error && state_ != state_e::failed) {
            state_ = state_e::failed;
            update_flag_ = true;
            fully_installed_ = false;
            activity = true;
          }
          note_progress();
          break;
        }
        default:
          return false;
      }
      if (activity) {
        last_activity_ms_ = now_ms;
      }
      return true;
    }

    state_e state() const {
      return state_;
    }

    bool updating() const {
      return state_ == state_e::updating;
    }

    bool paused() const {
      return state_ == state_e::paused;
    }

    bool failed() const {
      return state_ == state_e::failed;
    }

    bool done() const {
      return state_ == state_e::done;
    }

    bool has_progress() const {
      return have_progress_;
    }

    uint64_t downloaded() const {
      return downloaded_;
    }

    uint64_t total() const {
      return total_;
    }

    int64_t last_activity_ms() const {
      return last_activity_ms_;
    }

  private:
    uint32_t appid_ = 0;
    state_e state_ = state_e::none;
    bool update_flag_ = false;
    bool fully_installed_ = false;
    bool update_finished_ = false;
    bool have_progress_ = false;
    uint64_t downloaded_ = 0;
    uint64_t total_ = 0;
    int64_t last_activity_ms_ = 0;
  };

  enum class wait_action_e : uint8_t {
    wait,
    resend,  ///< 更新完成：送出一次啟動
    give_up,  ///< 乾淨結束（reason 說明原因）
  };

  struct wait_tick_t {
    wait_action_e action = wait_action_e::wait;
    const char *reason = "";
  };

  /**
   * @brief 等這款遊戲更新完成的狀態機。開始等待後：
   *   - 更新失敗／被暫停：立即 give_up 並說明原因
   *   - 使用者停止場次（cancelled）：give_up("cancelled")
   *   - 總等待滿 max_wait_ms：give_up("timeout")
   *   - tracker 完成（Fully Installed 且沒有 Update 旗標）：回 resend 一次，之後不再要求重送
   *   - 下載進度不變滿 stall_ms：give_up("update stalled")
   *   其餘回 wait。時間全部由呼叫端給（毫秒）。
   */
  class wait_t {
  public:
    explicit wait_t(int64_t max_wait_ms = k_wait_max_ms, int64_t stall_ms = k_stall_ms):
        max_wait_ms_(max_wait_ms),
        stall_ms_(stall_ms) {
    }

    void begin(int64_t now_ms, const tracker_t &t) {
      active_ = true;
      resent_ = false;
      start_ms_ = now_ms;
      last_activity_ms_ = std::max(now_ms, t.last_activity_ms());
    }

    bool active() const {
      return active_;
    }

    bool resend_requested() const {
      return resent_;
    }

    wait_tick_t tick(const tracker_t &t, int64_t now_ms, bool cancelled = false) {
      if (!active_) {
        return {};
      }
      if (cancelled) {
        active_ = false;
        return {wait_action_e::give_up, "cancelled"};
      }
      if (t.failed()) {
        active_ = false;
        return {wait_action_e::give_up, "update failed"};
      }
      if (t.paused()) {
        active_ = false;
        return {wait_action_e::give_up, "update paused"};
      }
      if (now_ms - start_ms_ >= max_wait_ms_) {
        active_ = false;
        return {wait_action_e::give_up, "timeout"};
      }
      if (t.done()) {
        active_ = false;
        if (!resent_) {
          resent_ = true;
          return {wait_action_e::resend, "update finished"};
        }
        return {};
      }
      last_activity_ms_ = std::max(last_activity_ms_, t.last_activity_ms());
      if (stall_ms_ >= 0 && now_ms - last_activity_ms_ >= stall_ms_) {
        active_ = false;
        return {wait_action_e::give_up, "update stalled"};
      }
      return {};
    }

  private:
    int64_t max_wait_ms_ = k_wait_max_ms;
    int64_t stall_ms_ = k_stall_ms;
    bool active_ = false;
    bool resent_ = false;
    int64_t start_ms_ = 0;
    int64_t last_activity_ms_ = 0;
  };
}  // namespace vr::steam_update
