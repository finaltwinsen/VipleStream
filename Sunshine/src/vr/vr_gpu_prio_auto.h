/**
 * @file src/vr/vr_gpu_prio_auto.h
 * @brief VipleStream 2.0 §VR-GPU-PRIO-AUTO（2026-12-23）：VR 擷取期間，行程的 GPU 排程優先權該用 REALTIME 還是 HIGH。
 *        （§REVIEW-1224 P4-1；規格 docs/specs/vr_gpu_priority_auto.md）
 *
 * 為什麼要選：兩個等級各有一種情況是錯的，而且等級是整個行程的，不能一張卡一個。
 *   - REALTIME：GTX 1660 Ti（硬體加速 GPU 排程開著）的色彩轉換平常 0.26 ms，約每 14 秒停一次 5～17 ms（144 fps 的雙顯卡
 *     場次三場 29 個視窗）；同一場的 RTX 5060 Ti 沒有。HIGH 五場 0 次超過 4 ms。
 *   - HIGH：和遊戲同一個排程層級，遊戲把顯示卡吃滿時每一張都多等一個遊戲幀（影像送出 9.5 → 16.9 ms）。
 * 所以預設仍是 REALTIME，看到「平常很快、偶爾停很久」才降成 HIGH；降了之後送出反而變慢就換回來，這一場不再試。
 *
 * 只用現有的逐幀時間，不加 GPU 查詢：
 *   - convert_left／convert_right：自家 runtime 路徑的轉色（送出到 GPU 做完），一張卡一條
 *   - encode：SteamVR 路徑沒有單獨的轉色時間；轉色是非同步的 D3D11 工作，停住會算進接著的 NVENC 呼叫
 *   - sent：影像可用（遊戲那邊的 GPU 已經做完）→ 第一個封包。不含遊戲自己的繪圖時間，換場景不會誤判
 *   - game：遊戲的 GPU 時間佔一個更新週期多少。REALTIME 會插隊，遊戲吃滿時轉色與送出看起來跟輕負載一樣，
 *     只有這個數字分得出來；量到過 HIGH 的編碼在 68% 以下不受影響、85% 時中位數多 2.5 ms
 *
 * monitor_t 是純邏輯（不碰平台、不讀時鐘、時間都由呼叫端給），擷取執行緒獨占；其他執行緒只碰 inbox_t。
 * 套用等級與 log 在 src/platform/windows/gpu_priority.cpp。只有 Windows 會打開 inbox，其他平台 note() 只是讀一個旗標。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vr::gpu_prio {

  enum class level_e : uint8_t {
    high,
    realtime,
  };

  constexpr const char *level_name(level_e level) {
    return level == level_e::high ? "high" : "realtime";
  }

  enum class path_e : uint8_t {
    clip,  ///< 網路測試的預錄片段：沒有遊戲搶 GPU，不自動選
    steamvr,
    runtime_single,
    runtime_dual,
  };

  constexpr const char *path_name(path_e path) {
    switch (path) {
      case path_e::steamvr:
        return "steamvr";
      case path_e::runtime_single:
        return "runtime";
      case path_e::runtime_dual:
        return "runtime-dual";
      default:
        return "clip";
    }
  }

  enum class lane_e : uint8_t {
    convert_left,  ///< 單一編碼器時是整張
    convert_right,
    encode,
    sent,
    game,  ///< 不是毫秒，是比例（1＝剛好一個更新週期）
  };

  constexpr std::size_t k_lanes = 5;

  constexpr const char *lane_name(lane_e lane) {
    constexpr const char *names[k_lanes] = {"convert-L", "convert-R", "encode", "sent", "game"};
    return names[static_cast<std::size_t>(lane)];
  }

  struct sample_t {
    lane_e lane = lane_e::sent;
    float ms = 0;
    int64_t t_ns = 0;  ///< steady_clock
  };

  /// 編碼執行緒與送出執行緒放、擷取執行緒每 100 ms 取走一次
  class inbox_t {
  public:
    static constexpr std::size_t k_cap = 1024;  ///< 100 ms 裡四條線各 144 Hz 只有 60 筆；擷取執行緒卡住時多的丟掉

    void enable(bool on) {
      std::lock_guard lock(mtx_);
      pending_.clear();
      if (on) {
        pending_.reserve(k_cap);
      }
      on_.store(on, std::memory_order_relaxed);
    }

    void note(lane_e lane, double ms) {
      if (!on_.load(std::memory_order_relaxed)) {
        return;
      }
      const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      std::lock_guard lock(mtx_);
      if (pending_.size() < k_cap && on_.load(std::memory_order_relaxed)) {
        pending_.push_back({lane, static_cast<float>(ms), now});
      }
    }

    /// out 原本的內容會丟掉，配好的空間換給下一輪用
    void drain(std::vector<sample_t> &out) {
      out.clear();
      out.reserve(k_cap);
      std::lock_guard lock(mtx_);
      std::swap(out, pending_);
    }

  private:
    std::atomic<bool> on_ {false};
    std::mutex mtx_;
    std::vector<sample_t> pending_;
  };

  inline inbox_t &inbox() {
    static inbox_t box;
    return box;
  }

  // ── 門檻 ──────────────────────────────────────────────────────────────────────────────────────────
  constexpr int64_t k_ns_per_s = 1'000'000'000;
  constexpr int64_t k_window_ns = 10 * k_ns_per_s;
  constexpr int64_t k_open_skip_ns = 20 * k_ns_per_s;  ///< 開場（含斷了 k_gap_ns 以上再回來）的慢幀不算
  constexpr int64_t k_gap_ns = 5 * k_ns_per_s;
  constexpr int64_t k_settle_ns = 2 * k_ns_per_s;  ///< 換等級之後，在途的幾張不算
  constexpr double k_stall_ms = 4.0;  ///< 量到的停頓最短 4.5 ms；HIGH 時最長 2.7 ms
  constexpr double k_hitch_ms = 40.0;  ///< 更久的是遊戲或整台機器也停住（量到過 79 ms），不是這個問題
  constexpr double k_usual_ms = 1.0;  ///< 轉色平常要短到這個程度才談得上「偶發」
  constexpr double k_body_ms = 2.0;  ///< p95 比中位數多不到這麼多＝主體穩定；遊戲吃滿、整體都慢時不成立
  constexpr int64_t k_event_gap_ns = k_ns_per_s / 2;  ///< 靠這麼近的幾張慢幀是同一次停頓
  constexpr std::size_t k_history = 12;  ///< 看最近 120 秒（72 fps 時約 40 秒才停一次）
  constexpr uint32_t k_min_events = 3;
  constexpr std::size_t k_min_lane = 100;  ///< 一個視窗至少幾筆才算數
  constexpr std::size_t k_min_sent = 60;
  constexpr std::size_t k_base_keep = 6;
  constexpr std::size_t k_base_min = 2;  ///< 沒有這麼多個「降之前」的視窗可比就先不降
  constexpr double k_busy_share = 0.8;  ///< 遊戲的 GPU 時間超過更新週期這麼多就不降：HIGH 要跟遊戲排隊
  constexpr double k_worse_p50_ms = 2.0;
  constexpr double k_worse_p95_ms = 4.0;
  constexpr int k_worse_windows = 2;
  constexpr std::size_t k_confirm_windows = 12;

  struct pct_t {
    std::size_t n = 0;
    double p50 = 0;
    double p95 = 0;
  };

  struct point_t {
    float ms = 0;
    int64_t t_ns = 0;
  };

  /// scratch 重複使用，免得每個視窗重新配置
  inline pct_t percentiles(const std::vector<point_t> &points, std::vector<float> &scratch) {
    pct_t out;
    out.n = points.size();
    if (points.empty()) {
      return out;
    }
    scratch.clear();
    for (const point_t &p : points) {
      scratch.push_back(p.ms);
    }
    const auto at = [&](std::size_t percent) {
      const auto it = scratch.begin() + static_cast<std::ptrdiff_t>((scratch.size() - 1) * percent / 100);
      std::nth_element(scratch.begin(), it, scratch.end());
      return static_cast<double>(*it);
    };
    out.p50 = at(50);
    out.p95 = at(95);
    return out;
  }

  struct lane_window_t {
    pct_t pct;
    uint32_t events = 0;  ///< 停頓幾次（連著的算一次）；主體不穩時恆為 0
    double worst = 0;
    bool steady = false;  ///< 主體又短又集中：這時的長停頓才是「偶發」
  };

  inline lane_window_t summarize(lane_e lane, const std::vector<point_t> &points, std::vector<float> &scratch) {
    lane_window_t out;
    out.pct = percentiles(points, scratch);
    // NVENC 那一段本來就要 2～4 ms，停頓要從它自己的中位數算起
    const double limit = lane == lane_e::encode ? out.pct.p50 + k_stall_ms : k_stall_ms;
    std::size_t slow = 0;
    int64_t last = 0;
    for (const point_t &p : points) {
      if (p.ms <= limit) {
        continue;
      }
      ++slow;
      if (p.ms > k_hitch_ms) {
        continue;
      }
      if (last == 0 || p.t_ns - last > k_event_gap_ns) {
        ++out.events;
      }
      last = p.t_ns;
      out.worst = std::max(out.worst, static_cast<double>(p.ms));
    }
    out.steady = out.pct.n >= k_min_lane && out.pct.p95 <= out.pct.p50 + k_body_ms && slow * 100 <= out.pct.n &&
                 (lane == lane_e::encode || out.pct.p50 < k_usual_ms);
    if (!out.steady) {
      out.events = 0;
      out.worst = 0;
    }
    return out;
  }

  enum class why_e : uint8_t {
    none,
    stalls,  ///< 平常很快、偶爾停很久 → HIGH
    slower,  ///< 降了之後送出明顯變慢 → REALTIME
    no_gain,  ///< 降了之後照樣停 → REALTIME
    confirmed,  ///< 降了之後停頓不見了、送出沒有變慢：等級不變，下一場直接從 HIGH 開始
  };

  constexpr const char *why_name(why_e why) {
    switch (why) {
      case why_e::stalls:
        return "stalls";
      case why_e::slower:
        return "slower";
      case why_e::no_gain:
        return "no-gain";
      case why_e::confirmed:
        return "confirmed";
      default:
        return "none";
    }
  }

  struct step_t {
    why_e why = why_e::none;
    level_e from = level_e::realtime;
    level_e to = level_e::realtime;
    lane_e lane = lane_e::sent;  ///< 停頓次數最多的那一條（slower 時沒有意義）
    uint32_t events = 0;
    int span_s = 0;  ///< 上面的次數是多久之內的
    double worst = 0;
    double usual = 0;  ///< 那一條的中位數
    double game = 0;  ///< 遊戲的 GPU 時間佔更新週期多少（這個視窗的中位數；0＝沒有數字）
    pct_t before;  ///< 影像送出：降之前
    pct_t now;  ///< 影像送出：這個視窗

    explicit operator bool() const {
      return why != why_e::none;
    }
  };

  enum class verdict_e : uint8_t {
    unknown,
    better,
    worse,
  };

  class monitor_t {
  public:
    /**
     * @brief 新的一場。
     * @param key   擷取路徑＋顯示卡組合；和上一場不同就忘掉上一場的結論
     * @param shape 影像大小、幀率、格式；不同時上一場量到的送出時間不能拿來比，從 REALTIME 重新觀察
     */
    void start(int64_t now_ns, path_e path, const std::string &key, const std::string &shape) {
      path_ = path;
      shape_ = shape;
      if (key != mem_.key) {
        mem_ = memory_t {};
        mem_.key = key;
      }
      clear_history();
      base_count_ = 0;
      confirmed_ = false;
      level_ = level_e::realtime;
      phase_ = phase_e::watch;
      if (mem_.verdict == verdict_e::worse) {
        phase_ = phase_e::settled;
      } else if (mem_.verdict == verdict_e::better && mem_.shape == shape) {
        // 一定要有 REALTIME 量到的基準才能從 HIGH 開始：拿 HIGH 自己的數字當基準，一開場就變慢的場次永遠不會換回來
        level_ = level_e::high;
        phase_ = phase_e::trial;
        confirmed_ = true;
        base_ = mem_.base;
      }
      reopen(now_ns);
    }

    /// 同一場重新進擷取迴圈（換卡、換大小）：等級、次數、結論都接著算，只有開場的慢幀重新跳過
    void resume(int64_t now_ns) {
      reopen(now_ns);
    }

    void stop() {
      phase_ = phase_e::off;
    }

    /// 等級套用不了：這一場停在實際的等級，不再試（不記成結論）
    void give_up(level_e actual) {
      level_ = actual;
      phase_ = phase_e::settled;
    }

    bool started() const {
      return phase_ != phase_e::off;
    }

    /// 還需要樣本
    bool watching() const {
      return phase_ == phase_e::watch || phase_ == phase_e::trial;
    }

    level_e level() const {
      return level_;
    }

    path_e path() const {
      return path_;
    }

    verdict_e verdict() const {
      return mem_.verdict;
    }

    void add(const sample_t &s) {
      if (!watching()) {
        return;
      }
      if (s.lane != lane_e::sent && s.lane != lane_e::game) {
        if (!uses(s.lane)) {
          return;
        }
        if (last_lane_ns_ == 0 || s.t_ns - last_lane_ns_ > k_gap_ns) {
          reopen(s.t_ns);  // 遊戲的第一張，或停了好一陣子才回來
        }
        last_lane_ns_ = s.t_ns;
      }
      auto &points = points_[static_cast<std::size_t>(s.lane)];
      if (s.t_ns >= window_ns_ && points.size() < k_points_max) {
        points.push_back({s.ms, s.t_ns});
      }
    }

    /// 樣本都交進來之後呼叫；視窗滿了才會真的判斷
    step_t tick(int64_t now_ns) {
      if (!watching() || last_lane_ns_ == 0 || now_ns - window_ns_ < k_window_ns) {
        return {};
      }
      std::array<lane_window_t, k_lanes> lanes {};
      bool enough = true;
      bool steady = true;
      for (std::size_t i = 0; i < k_lanes; ++i) {
        if (uses(static_cast<lane_e>(i))) {
          lanes[i] = summarize(static_cast<lane_e>(i), points_[i], scratch_);
          enough = enough && lanes[i].pct.n >= k_min_lane;
          steady = steady && lanes[i].steady;
        }
      }
      const pct_t sent = percentiles(points_[static_cast<std::size_t>(lane_e::sent)], scratch_);
      const double game = percentiles(points_[static_cast<std::size_t>(lane_e::game)], scratch_).p50;
      open_window(now_ns);
      step_t step = phase_ == phase_e::watch ? on_watch(now_ns, lanes, sent, enough, steady && game <= k_busy_share) : on_trial(lanes, sent, enough, game > k_busy_share);
      step.game = game;
      return step;
    }

  private:
    enum class phase_e : uint8_t {
      off,
      watch,  ///< REALTIME，找停頓
      trial,  ///< HIGH，看有沒有好轉、有沒有變慢
      settled,  ///< REALTIME，這一場不再換
    };

    struct memory_t {
      std::string key;
      std::string shape;  ///< base 是哪一種影像量到的
      verdict_e verdict = verdict_e::unknown;
      pct_t base;
    };

    struct past_t {
      std::array<uint32_t, k_lanes> events {};
      std::array<double, k_lanes> worst {};
    };

    static constexpr std::size_t k_points_max = 4096;  ///< 10 秒 × 409 Hz

    bool uses(lane_e lane) const {
      switch (lane) {
        case lane_e::convert_left:
          return path_ == path_e::runtime_single || path_ == path_e::runtime_dual;
        case lane_e::convert_right:
          return path_ == path_e::runtime_dual;
        case lane_e::encode:
          return path_ == path_e::steamvr;
        default:
          return false;
      }
    }

    void open_window(int64_t at_ns) {
      window_ns_ = at_ns;
      for (auto &points : points_) {
        points.clear();
      }
    }

    void reopen(int64_t now_ns) {
      open_window(now_ns + k_open_skip_ns);
      last_lane_ns_ = 0;
      worse_run_ = 0;
    }

    void clear_history() {
      past_count_ = 0;
      worse_run_ = 0;
      trial_windows_ = 0;
    }

    void push_history(const std::array<lane_window_t, k_lanes> &lanes) {
      past_t &p = past_[past_count_++ % k_history];
      for (std::size_t i = 0; i < k_lanes; ++i) {
        p.events[i] = lanes[i].events;
        p.worst[i] = lanes[i].worst;
      }
    }

    /// 最近 k_history 個視窗裡停頓最多的那一條，寫進 out；回傳它有幾個視窗出現過
    std::size_t worst_lane(const std::array<lane_window_t, k_lanes> &lanes, step_t &out) const {
      const std::size_t have = std::min(past_count_, k_history);
      std::size_t best_windows = 0;
      for (std::size_t lane = 0; lane < k_lanes; ++lane) {
        uint32_t events = 0;
        std::size_t windows = 0;
        std::size_t oldest = 0;
        double worst = 0;
        for (std::size_t back = 0; back < have; ++back) {
          const past_t &p = past_[(past_count_ - 1 - back) % k_history];
          if (p.events[lane] > 0) {
            events += p.events[lane];
            worst = std::max(worst, p.worst[lane]);
            ++windows;
            oldest = back;
          }
        }
        if (events > out.events) {
          out.lane = static_cast<lane_e>(lane);
          out.events = events;
          out.span_s = static_cast<int>((oldest + 1) * (k_window_ns / k_ns_per_s));
          out.worst = worst;
          best_windows = windows;
        }
      }
      if (out.events == 0) {
        out.span_s = static_cast<int>(have * (k_window_ns / k_ns_per_s));
      } else {
        out.usual = lanes[static_cast<std::size_t>(out.lane)].pct.p50;
      }
      return best_windows;
    }

    /// 要散在兩個以上的視窗才算「一再發生」；單獨一陣是載入場景之類的事
    static bool recurring(const step_t &found, std::size_t windows) {
      return found.events >= k_min_events && windows >= 2;
    }

    void push_base(const pct_t &sent) {
      base_windows_[base_count_++ % k_base_keep] = sent;
    }

    pct_t base_median() const {
      const std::size_t n = std::min(base_count_, k_base_keep);
      const auto median = [&](double pct_t::*field) {
        std::array<double, k_base_keep> v {};
        for (std::size_t i = 0; i < n; ++i) {
          v[i] = base_windows_[i].*field;
        }
        const auto mid = v.begin() + static_cast<std::ptrdiff_t>(n / 2);
        std::nth_element(v.begin(), mid, v.begin() + static_cast<std::ptrdiff_t>(n));
        return *mid;
      };
      pct_t out;
      out.n = n;
      out.p50 = median(&pct_t::p50);
      out.p95 = median(&pct_t::p95);
      return out;
    }

    /// steady：轉色的主體又短又集中，而且遊戲沒有吃滿
    step_t on_watch(int64_t now_ns, const std::array<lane_window_t, k_lanes> &lanes, const pct_t &sent, bool enough, bool steady) {
      if (!enough) {
        return {};
      }
      push_history(lanes);
      if (steady && sent.n >= k_min_sent) {
        push_base(sent);
      }
      step_t found;
      const std::size_t windows = worst_lane(lanes, found);
      // steady：現在正吃滿的話不降，HIGH 在這種時候每一張都會慢
      if (!steady || !recurring(found, windows) || base_count_ < k_base_min) {
        return {};
      }
      base_ = base_median();
      found.why = why_e::stalls;
      found.from = level_e::realtime;
      found.to = level_ = level_e::high;
      found.before = found.now = base_;
      phase_ = phase_e::trial;
      clear_history();
      open_window(now_ns + k_settle_ns);
      return found;
    }

    step_t on_trial(const std::array<lane_window_t, k_lanes> &lanes, const pct_t &sent, bool enough, bool busy) {
      const bool sent_ok = sent.n >= k_min_sent;
      if (enough) {
        push_history(lanes);
      }
      step_t found;
      const std::size_t windows = worst_lane(lanes, found);
      found.before = base_;
      found.now = sent;
      if (enough || sent_ok) {
        // 影像照來、送出時間卻湊不滿（沒有姿態的影像不算）：看不出有沒有變慢，不留在 HIGH
        const bool worse = !sent_ok || sent.p50 > base_.p50 + k_worse_p50_ms || sent.p95 > base_.p95 + k_worse_p95_ms;
        worse_run_ = worse ? worse_run_ + 1 : 0;
        if (worse_run_ >= k_worse_windows) {
          // 遊戲吃滿時 HIGH 本來就會慢，不代表輕負載時不好：下一場重新觀察
          return back(found, why_e::slower, busy ? verdict_e::unknown : verdict_e::worse);
        }
      }
      if (!enough) {
        return {};
      }
      if (recurring(found, windows)) {
        return back(found, why_e::no_gain, verdict_e::worse);
      }
      if (confirmed_ || ++trial_windows_ < k_confirm_windows || found.events > 1 || worse_run_ > 0) {
        return {};
      }
      confirmed_ = true;
      mem_.verdict = verdict_e::better;
      mem_.shape = shape_;
      mem_.base = base_;
      found.why = why_e::confirmed;
      found.from = found.to = level_e::high;
      return found;
    }

    step_t back(step_t found, why_e why, verdict_e verdict) {
      found.why = why;
      found.from = level_e::high;
      found.to = level_ = level_e::realtime;
      phase_ = phase_e::settled;
      mem_.verdict = verdict;
      return found;
    }

    path_e path_ = path_e::clip;
    phase_e phase_ = phase_e::off;
    level_e level_ = level_e::realtime;
    std::string shape_;
    memory_t mem_;  ///< 跨場次，只在記憶體

    std::array<std::vector<point_t>, k_lanes> points_;
    std::vector<float> scratch_;
    int64_t window_ns_ = 0;  ///< 目前視窗的起點；比現在晚＝還在跳過的期間
    int64_t last_lane_ns_ = 0;

    std::array<past_t, k_history> past_ {};
    std::size_t past_count_ = 0;

    std::array<pct_t, k_base_keep> base_windows_ {};
    std::size_t base_count_ = 0;
    pct_t base_;

    int worse_run_ = 0;
    std::size_t trial_windows_ = 0;
    bool confirmed_ = false;
  };

}  // namespace vr::gpu_prio
