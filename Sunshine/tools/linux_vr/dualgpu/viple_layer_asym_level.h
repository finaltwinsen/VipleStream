// SPDX-License-Identifier: GPL-3.0-only
// 異色瞳不對稱：弱卡那隻眼的自動省工級數（VIPLE_MIRROR_ASYM_VRS=auto）。
// 只用標準函式庫、不碰 Vulkan 或平台標頭；時間一律由呼叫端帶入單調時鐘的奈秒。
//
// 級數（0～3，號碼越大省越多）：
//   0 不省（不掛密度附件）
//   1 周邊最粗 2x2、清晰範圍 0.75
//   2 周邊最粗 4x4、清晰範圍 0.60（開場級數）
//   3 周邊最粗 4x4、清晰範圍 0.45
// 清晰範圍的設定值取代第 2 級，其他兩級按 1.25／0.75 比例；低於 0.45 就不做（畫面會看得出來）。
//
// 每幀的忙碌時間（同一幀的開始到各自完成，扣掉還在排隊等前一幀的部分）：
//   busy(k) = done(k) − max(start(k), done(k−1))
// 弱卡 busy 的 p75（最近約 1 秒）超過目標（面板週期的 88%），而且比強卡慢 15% 以上，連續 1 秒 → 升一級；
// 弱卡 busy 的 p75 低於目標的 70%，連續 5 秒 → 降一級試。降級後 10 秒內又升回來，下一次試降要再等
// 10 秒，每次都加倍（上限 5 分鐘），避免來回跳。很長的幀（超過 2.5 個面板週期，至少 80 ms）
// 與換級後的 30 幀不列入。下限 80 ms：144 Hz 的 2.5 個週期只有 17 ms，弱卡慢到 57 張以下時正是最需要省的時候，不可以被當成卡頓丟掉。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace asymlevel {

  inline constexpr int kLevelCount = 4;
  inline constexpr int kInitialLevel = 2;
  inline constexpr int kAttachLevels = kLevelCount - 1;  // 1..3 才有密度附件

  inline constexpr double kTargetRatio = 0.88;          // 目標＝面板週期的 88%
  inline constexpr double kUpgradeSlowerRatio = 1.15;   // 弱卡要比強卡慢 15% 以上才升
  inline constexpr double kDowngradeBelowRatio = 0.70;  // 低於目標的 70% 才試降
  inline constexpr double kDefaultClearRadius = 0.60;
  inline constexpr double kMinClearRadius = 0.45;       // 再小就不做

  inline constexpr int64_t kWindowNs = 1'000'000'000LL;          // p75 的滑動視窗
  inline constexpr int64_t kMinWindowSpanNs = 500'000'000LL;     // 視窗至少要涵蓋這麼久
  inline constexpr int kMinSamples = 20;
  inline constexpr int kMaxSamples = 512;
  inline constexpr int kSettleFrames = 30;                       // 剛換級後不列入的幀數
  inline constexpr double kLongFramePeriods = 2.5;               // 超過這麼多個面板週期＝很長的幀，不列入
  inline constexpr int64_t kLongFrameMinNs = 80'000'000LL;       // 但至少要這麼長才算（持續很慢不是卡頓）
  inline constexpr int64_t kUpgradeHoldNs = 1'000'000'000LL;
  inline constexpr int64_t kDowngradeHoldNs = 5'000'000'000LL;
  inline constexpr int64_t kQuickReturnNs = 10'000'000'000LL;    // 降級後這麼快升回來＝試降失敗
  inline constexpr int64_t kBackoffBaseNs = 10'000'000'000LL;    // 第一次試降失敗後，下一次要再等 10 秒
  inline constexpr int64_t kBackoffMaxNs = 300'000'000'000LL;    // 上限 5 分鐘

  inline int clamp_level(int level) {
    return level < 0 ? 0 : (level >= kLevelCount ? kLevelCount - 1 : level);
  }

  /// 面板週期 → 目標忙碌時間（面板週期的 88%）
  inline int64_t target_ns_from_panel(int64_t panel_ns) {
    if (panel_ns <= 0) return 0;
    return (panel_ns * 88 + 50) / 100;
  }

  /// 這一級弱卡那隻眼清晰的 1x1 半徑（半寬／半高＝1）；0 級沒有附件，回 0
  inline float clear_radius(int level, float configured_center) {
    if (level <= 0) return 0.0f;
    const float base = configured_center > 0.0f ? configured_center : static_cast<float>(kDefaultClearRadius);
    const float factor = level == 1 ? 1.25f : (level == 2 ? 1.0f : 0.75f);
    float v = base * factor;
    if (v < static_cast<float>(kMinClearRadius)) v = static_cast<float>(kMinClearRadius);
    return v;
  }

  /// 這一級周邊最粗的密度級數（同 viple_layer_vrs.inc 的 mode：0＝1x1、2＝2x2、3＝4x4）
  inline int max_density_level(int level) {
    if (level <= 0) return 0;
    return level == 1 ? 2 : 3;
  }

  struct Change {
    bool changed = false;
    int from = kInitialLevel;
    int to = kInitialLevel;
    double weak_ms = 0.0;
    double strong_ms = 0.0;
    double target_ms = 0.0;
    const char *why = "";
  };

  namespace detail {
    inline int64_t imax(int64_t a, int64_t b) {
      return a > b ? a : b;
    }
    inline int64_t num_to_ns(double ms) {
      return static_cast<int64_t>(ms * 1000000.0 + 0.5);
    }
    inline int64_t p75_of(std::array<int64_t, kMaxSamples> &v, int n) {
      std::sort(v.begin(), v.begin() + n);
      const int idx = ((n * 75 + 99) / 100) - 1;
      return v[static_cast<std::size_t>(idx < 0 ? 0 : idx)];
    }
  }  // namespace detail

  class Engine {
  public:
    Engine() {
      reset(kInitialLevel);
    }

    // ── 設定（呼叫端：錄製執行緒，只有目標／面板週期變了才呼叫）────────────────────
    void set_target(int64_t target_ns, int64_t panel_ns = 0) {
      if (target_ns <= 0) {
        target_ns_ = 0;
        panel_ns_ = 0;
        return;
      }
      target_ns_ = target_ns;
      panel_ns_ = panel_ns > 0 ? panel_ns : (target_ns * 100 + 44) / 88;
      clear_samples();
      slow_since_ns_ = fast_since_ns_ = 0;
      settle_left_ = 0;
      for (int i = 0; i < kLevelCount; ++i) {
        next_down_allowed_ns_[i] = 0;
        backoff_ns_[i] = 0;
        last_down_at_ns_[i] = 0;
        down_pending_[i] = false;
      }
    }

    /// 重設成指定級數（開場從第 2 級；測試也用這個從任一级別開始）
    void reset(int level = kInitialLevel) {
      level_ = clamp_level(level);
      settle_left_ = 0;
      clear_samples();
      have_prev_done_[0] = have_prev_done_[1] = false;
      prev_done_[0] = prev_done_[1] = 0;
      last_start_ns_ = 0;
      last_tick_ = 0;
      slow_since_ns_ = fast_since_ns_ = 0;
      last_weak_p75_ns_ = last_strong_p75_ns_ = 0;
      last_busy_strong_ns_ = last_busy_weak_ns_ = 0;
      last_change_ns_ = 0;
      dropped_long_ = dropped_settle_ = dropped_order_ = 0;
      samples_used_ = 0;
      for (int i = 0; i < kLevelCount; ++i) {
        next_down_allowed_ns_[i] = 0;
        backoff_ns_[i] = 0;
        last_down_at_ns_[i] = 0;
        down_pending_[i] = false;
      }
    }

    // ── 查詢 ────────────────────────────────────────────────────────────────
    int level() const { return level_; }
    int64_t target_ns() const { return target_ns_; }
    int64_t panel_ns() const { return panel_ns_; }
    int64_t last_weak_p75_ns() const { return last_weak_p75_ns_; }
    int64_t last_strong_p75_ns() const { return last_strong_p75_ns_; }
    int64_t last_busy_weak_ns() const { return last_busy_weak_ns_; }
    int64_t last_busy_strong_ns() const { return last_busy_strong_ns_; }
    int64_t backoff_ns() const { return backoff_ns_[level_]; }
    int64_t next_downgrade_allowed_ns() const { return next_down_allowed_ns_[level_]; }
    int settle_frames_left() const { return settle_left_; }
    int window_samples() const { return ring_count_; }
    uint64_t samples_used() const { return samples_used_; }
    uint64_t dropped_long() const { return dropped_long_; }
    uint64_t dropped_settle() const { return dropped_settle_; }
    uint64_t dropped_order() const { return dropped_order_; }

    /// 一幀兩張卡都完成擱取（或模擬完成）時呼叫。回傳這次是否換級與換級時看到的數字。
    /// tick 單調遞增（0＝不檢查順序）；start_ns／強卡完成／弱卡完成的時鐘要同一個。
    Change observe(int64_t tick, int64_t start_ns, int64_t strong_done_ns, int64_t weak_done_ns) {
      Change out;
      out.from = out.to = level_;
      out.target_ms = static_cast<double>(target_ns_) / 1e6;
      if (target_ns_ <= 0 || panel_ns_ <= 0) return out;
      if (start_ns <= 0 || strong_done_ns <= 0 || weak_done_ns <= 0) return out;
      if (tick != 0) {
        if (last_tick_ != 0 && tick <= last_tick_) {
          ++dropped_order_;
          return out;
        }
        last_tick_ = tick;
      }
      if (last_start_ns_ != 0 && start_ns < last_start_ns_) {
        ++dropped_order_;
        return out;
      }
      // 完成時刻早於開始：這一筆不計，也不拿來當下一幀的前一幀完成時刻
      if (strong_done_ns < start_ns || weak_done_ns < start_ns) {
        ++dropped_order_;
        return out;
      }

      // busy＝done(k) − max(start(k), done(k−1))：扣掉還在排隊等前一幀的部分
      const int64_t base_strong = detail::imax(start_ns, have_prev_done_[0] ? prev_done_[0] : 0);
      const int64_t base_weak = detail::imax(start_ns, have_prev_done_[1] ? prev_done_[1] : 0);
      const int64_t busy_strong = strong_done_ns > base_strong ? strong_done_ns - base_strong : 0;
      const int64_t busy_weak = weak_done_ns > base_weak ? weak_done_ns - base_weak : 0;
      prev_done_[0] = strong_done_ns;
      prev_done_[1] = weak_done_ns;
      have_prev_done_[0] = have_prev_done_[1] = true;
      last_busy_strong_ns_ = busy_strong;
      last_busy_weak_ns_ = busy_weak;

      const int64_t now = start_ns;
      const int64_t long_limit_ns = detail::imax(static_cast<int64_t>(static_cast<double>(panel_ns_) * kLongFramePeriods + 0.5), kLongFrameMinNs);

      // 很長的幀（讀取畫面、卡頓）不列入，也不讓它延續之前的連續計時
      bool long_frame = busy_strong > long_limit_ns || busy_weak > long_limit_ns;
      if (last_start_ns_ != 0 && start_ns - last_start_ns_ > long_limit_ns) long_frame = true;
      last_start_ns_ = start_ns;
      if (long_frame) {
        ++dropped_long_;
        slow_since_ns_ = fast_since_ns_ = 0;
        return out;
      }
      if (settle_left_ > 0) {
        --settle_left_;
        slow_since_ns_ = fast_since_ns_ = 0;
        ++dropped_settle_;
        return out;
      }

      push_sample(now, busy_strong, busy_weak);
      last_weak_p75_ns_ = 0;
      last_strong_p75_ns_ = 0;
      if (ring_count_ < kMinSamples) return out;
      const int64_t oldest = ring_[(ring_head_) % kMaxSamples].at_ns;
      const int64_t newest = ring_[(ring_head_ + ring_count_ - 1) % kMaxSamples].at_ns;
      if (newest - oldest < kMinWindowSpanNs) return out;

      std::array<int64_t, kMaxSamples> sorted_weak {};
      std::array<int64_t, kMaxSamples> sorted_strong {};
      for (int i = 0; i < ring_count_; ++i) {
        const Sample &s = ring_[(ring_head_ + i) % kMaxSamples];
        sorted_weak[static_cast<std::size_t>(i)] = s.weak_ns;
        sorted_strong[static_cast<std::size_t>(i)] = s.strong_ns;
      }
      const int64_t weak_p75 = detail::p75_of(sorted_weak, ring_count_);
      const int64_t strong_p75 = detail::p75_of(sorted_strong, ring_count_);
      last_weak_p75_ns_ = weak_p75;
      last_strong_p75_ns_ = strong_p75;
      out.weak_ms = static_cast<double>(weak_p75) / 1e6;
      out.strong_ms = static_cast<double>(strong_p75) / 1e6;

      // 升級：弱卡 p75 超過目標，而且比強卡慢 15% 以上；兩張卡一起慢（或強卡才是瓶頸）不算
      const bool slow = weak_p75 > target_ns_ && static_cast<double>(weak_p75) > static_cast<double>(strong_p75) * kUpgradeSlowerRatio;
      if (slow && level_ < kLevelCount - 1) {
        if (slow_since_ns_ == 0) slow_since_ns_ = now;
        if (now - slow_since_ns_ >= kUpgradeHoldNs) {
          apply_upgrade(now, out);
          return out;
        }
      } else {
        slow_since_ns_ = 0;
      }

      // 降級：弱卡 p75 低於目標的 70%，連續 5 秒；被退避時間擋住時繼續累積，時間到且仍低才試
      const bool fast = static_cast<double>(weak_p75) < kDowngradeBelowRatio * static_cast<double>(target_ns_);
      if (fast && level_ > 0) {
        if (fast_since_ns_ == 0) fast_since_ns_ = now;
        if (now - fast_since_ns_ >= kDowngradeHoldNs && now >= next_down_allowed_ns_[level_]) {
          apply_downgrade(now, out);
          return out;
        }
      } else {
        fast_since_ns_ = 0;
      }
      return out;
    }

  private:
    struct Sample {
      int64_t at_ns;
      int64_t strong_ns;
      int64_t weak_ns;
    };

    void clear_samples() {
      ring_head_ = 0;
      ring_count_ = 0;
    }

    void push_sample(int64_t at_ns, int64_t strong_ns, int64_t weak_ns) {
      while (ring_count_ > 0 && ring_[ring_head_].at_ns < at_ns - kWindowNs) {
        ring_head_ = (ring_head_ + 1) % kMaxSamples;
        --ring_count_;
      }
      if (ring_count_ >= kMaxSamples) {
        ring_head_ = (ring_head_ + 1) % kMaxSamples;
        --ring_count_;
      }
      const int idx = (ring_head_ + ring_count_) % kMaxSamples;
      ring_[static_cast<std::size_t>(idx)] = {at_ns, strong_ns, weak_ns};
      ++ring_count_;
      ++samples_used_;
    }

    void after_change(int64_t now, int new_level) {
      level_ = new_level;
      clear_samples();
      settle_left_ = kSettleFrames;
      slow_since_ns_ = fast_since_ns_ = 0;
      last_change_ns_ = now;
    }

    void apply_upgrade(int64_t now, Change &out) {
      const int from = level_;
      const int to = from + 1;
      // 這一級之前試降過，而且在「很快」的時間內我們又升回來＝試降失敗
      if (down_pending_[to]) {
        if (now - last_down_at_ns_[to] <= kQuickReturnNs) {
          if (backoff_ns_[to] <= 0) backoff_ns_[to] = kBackoffBaseNs;
          else {
            const int64_t next = backoff_ns_[to] * 2;
            backoff_ns_[to] = next > kBackoffMaxNs ? kBackoffMaxNs : next;
          }
        } else {
          backoff_ns_[to] = 0;
        }
        next_down_allowed_ns_[to] = now + backoff_ns_[to];
        down_pending_[to] = false;
      }
      out.changed = true;
      out.from = from;
      out.to = to;
      out.why = "weak_slow";
      after_change(now, to);
    }

    void apply_downgrade(int64_t now, Change &out) {
      const int from = level_;
      const int to = from - 1;
      down_pending_[from] = true;
      last_down_at_ns_[from] = now;
      out.changed = true;
      out.from = from;
      out.to = to;
      out.why = "weak_fast";
      after_change(now, to);
    }

    int level_ = kInitialLevel;
    int64_t target_ns_ = 0;
    int64_t panel_ns_ = 0;
    std::array<Sample, kMaxSamples> ring_ {};
    int ring_head_ = 0;
    int ring_count_ = 0;
    bool have_prev_done_[2] {false, false};
    int64_t prev_done_[2] {0, 0};
    int64_t last_start_ns_ = 0;
    int64_t last_tick_ = 0;
    int64_t slow_since_ns_ = 0;
    int64_t fast_since_ns_ = 0;
    int64_t last_weak_p75_ns_ = 0;
    int64_t last_strong_p75_ns_ = 0;
    int64_t last_busy_strong_ns_ = 0;
    int64_t last_busy_weak_ns_ = 0;
    int64_t last_change_ns_ = 0;
    int64_t next_down_allowed_ns_[kLevelCount] {};
    int64_t backoff_ns_[kLevelCount] {};
    int64_t last_down_at_ns_[kLevelCount] {};
    bool down_pending_[kLevelCount] {};
    int settle_left_ = 0;
    uint64_t samples_used_ = 0;
    uint64_t dropped_long_ = 0;
    uint64_t dropped_settle_ = 0;
    uint64_t dropped_order_ = 0;
  };

}  // namespace asymlevel
