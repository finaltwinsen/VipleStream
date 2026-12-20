// SPDX-License-Identifier: GPL-3.0-only
// §VR-ARRIVAL-JITTER：雙顯卡驅動層分段計時累積器與相位集中度（純計算）。
// 只用標準函式庫、不碰 Vulkan 或平台標頭、不配置動態記憶體；熱路徑只寫固定陣列，
// 排序與統計延到每 10 秒取摘要時才做。識別字避開 Windows 標頭巨集（min／max／near／far 等）。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace viple_dual_timing {

  struct PctUs {
    int64_t p50_us = 0;
    int64_t p95_us = 0;
    int64_t max_us = 0;
    std::size_t count = 0;
  };

  struct FrameSample {
    uint64_t t_claim = 0;   // 佔到擷取槽時刻
    uint64_t t_sub_a = 0;   // 第一張卡（左眼）工作送進佇列時刻
    uint64_t t_done_a = 0;  // 第一張卡（左眼）fence 看到完成時刻
    uint64_t t_park_b = 0;  // 第二張卡（右眼）停進 g.park 時刻（無 park 機制時為 0）
    uint64_t t_sub_b = 0;   // 第二張卡（右眼）工作送進佇列時刻
    uint64_t t_done_b = 0;  // 第二張卡（右眼）fence 完成／第一次看到完成時刻
    uint64_t t_seen_b = 0;  // 第二張卡（右眼）看到完成時刻（與 t_done_b 分不開時為 0）
  };

  struct Summary {
    std::size_t n = 0;
    PctUs a_claim_to_submit {};
    PctUs a_submit_to_done {};
    PctUs b_claim_to_park {};
    PctUs b_park_to_submit {};
    PctUs b_submit_to_done {};
    PctUs b_done_to_seen {};
    PctUs pair_claim_to_both {};
    double b_submit_phase_r = 0.0;
    bool has_b_submit_phase = false;
    std::size_t who_last_a = 0;
    std::size_t who_last_b = 0;
    bool capped = false;
  };

  inline int64_t ns_to_us(uint64_t ns) {
    return static_cast<int64_t>(ns / 1000ull + ((ns % 1000ull) >= 500ull ? 1ull : 0ull));
  }

  class StageAcc {
  public:
    static constexpr std::size_t kMaxSamples = 2048;

    void push_diff(uint64_t start_ns, uint64_t end_ns) {
      if (start_ns == 0 || end_ns == 0) {
        return;
      }
      if (count_ >= kMaxSamples) {
        capped_ = true;
        return;
      }
      const uint64_t dt = end_ns >= start_ns ? (end_ns - start_ns) : 0ull;
      vals_[count_++] = ns_to_us(dt);
    }

    PctUs summarize() {
      PctUs out;
      if (count_ == 0) {
        return out;
      }
      std::sort(vals_.data(), vals_.data() + static_cast<std::ptrdiff_t>(count_));
      // nearest-rank 分位數（與 src/vr/vr_dual_cadence.h 相同）
      const std::size_t i50 = ((count_ * 50u + 99u) / 100u) - 1u;
      const std::size_t i95 = ((count_ * 95u + 99u) / 100u) - 1u;
      out.p50_us = vals_[i50];
      out.p95_us = vals_[i95];
      out.max_us = vals_[count_ - 1u];
      out.count = count_;
      return out;
    }

    void clear() {
      count_ = 0;
      capped_ = false;
    }

    std::size_t size() const {
      return count_;
    }

    bool capped() const {
      return capped_;
    }

  private:
    std::array<int64_t, kMaxSamples> vals_ {};
    std::size_t count_ = 0;
    bool capped_ = false;
  };

  class Accumulator {
  public:
    static constexpr std::size_t kMaxSamples = 2048;

    /// 熱路徑：滿了不再收並標記 capped，不做配置或排序
    void push(const FrameSample &s) {
      if (n_ >= kMaxSamples) {
        capped_ = true;
        return;
      }
      ++n_;
      a_claim_to_submit_.push_diff(s.t_claim, s.t_sub_a);
      a_submit_to_done_.push_diff(s.t_sub_a, s.t_done_a);
      b_claim_to_park_.push_diff(s.t_claim, s.t_park_b);
      b_park_to_submit_.push_diff(s.t_park_b, s.t_sub_b);
      b_submit_to_done_.push_diff(s.t_sub_b, s.t_done_b);
      b_done_to_seen_.push_diff(s.t_done_b, s.t_seen_b);
      if (s.t_done_a > 0 && s.t_done_b > 0) {
        if (s.t_done_a > s.t_done_b) {
          ++who_last_a_;
        } else {
          ++who_last_b_;
        }
        if (s.t_claim > 0) {
          const uint64_t both = s.t_done_a > s.t_done_b ? s.t_done_a : s.t_done_b;
          pair_claim_to_both_.push_diff(s.t_claim, both);
        }
      }
      if (s.t_sub_b > 0 && b_sub_count_ < kMaxSamples) {
        b_sub_ts_[b_sub_count_++] = s.t_sub_b;
      }
    }

    Summary take_summary() {
      Summary out;
      out.n = n_;
      out.capped = capped_;
      out.who_last_a = who_last_a_;
      out.who_last_b = who_last_b_;
      out.a_claim_to_submit = a_claim_to_submit_.summarize();
      out.a_submit_to_done = a_submit_to_done_.summarize();
      out.b_claim_to_park = b_claim_to_park_.summarize();
      out.b_park_to_submit = b_park_to_submit_.summarize();
      out.b_submit_to_done = b_submit_to_done_.summarize();
      out.b_done_to_seen = b_done_to_seen_.summarize();
      out.pair_claim_to_both = pair_claim_to_both_.summarize();
      compute_b_phase(out);
      clear();
      return out;
    }

    void clear() {
      a_claim_to_submit_.clear();
      a_submit_to_done_.clear();
      b_claim_to_park_.clear();
      b_park_to_submit_.clear();
      b_submit_to_done_.clear();
      b_done_to_seen_.clear();
      pair_claim_to_both_.clear();
      b_sub_count_ = 0;
      n_ = 0;
      who_last_a_ = 0;
      who_last_b_ = 0;
      capped_ = false;
    }

    std::size_t size() const {
      return n_;
    }

    bool capped() const {
      return capped_;
    }

  private:
    /// 用視窗實測的平均間隔算相位集中度 R，避免週期微調 ±350 ppm 在 10 秒內漂移
    void compute_b_phase(Summary &out) const {
      if (b_sub_count_ < 2) {
        return;
      }
      const uint64_t t_first = b_sub_ts_[0];
      const uint64_t t_last = b_sub_ts_[b_sub_count_ - 1u];
      if (t_last <= t_first) {
        return;
      }
      std::array<uint64_t, kMaxSamples> dts {};
      std::size_t m = 0;
      for (std::size_t i = 1; i < b_sub_count_; ++i) {
        if (b_sub_ts_[i] > b_sub_ts_[i - 1u]) {
          dts[m++] = b_sub_ts_[i] - b_sub_ts_[i - 1u];
        }
      }
      if (m == 0) {
        return;
      }
      std::sort(dts.data(), dts.data() + static_cast<std::ptrdiff_t>(m));
      const double nominal_ns = (m % 2u == 1u)
        ? static_cast<double>(dts[m / 2u])
        : 0.5 * (static_cast<double>(dts[m / 2u - 1u]) + static_cast<double>(dts[m / 2u]));
      if (nominal_ns <= 0.0) {
        return;
      }
      const double span_ns = static_cast<double>(t_last - t_first);
      // 視窗頭尾相隔幾格：整段長度除以中位數只準到前後一兩格（中位數差萬分之七、一千四百張下來就差一格，相位在視窗內
      // 繞一整圈、算出接近 0；2026-12-21 實機同一種場次在 0.96 與 0.01 之間跳。逐個間隔數格再加總也不行：一個長的間隔後面
      // 跟兩個短的，各自四捨五入會多一格）。所以在估計值前後各兩格裡找相位最集中的那一個。相位真的散掉的時候，五個都很低。
      const long long cycles0 = std::llround(span_ns / nominal_ns);
      static constexpr double kTwoPi = 6.283185307179586;
      double r = 0.0;
      bool any = false;
      for (long long cycles = cycles0 - 2; cycles <= cycles0 + 2; ++cycles) {
        if (cycles < 1) {
          continue;
        }
        any = true;
        const double avg_period_ns = span_ns / static_cast<double>(cycles);
        double sx = 0.0;
        double sy = 0.0;
        for (std::size_t i = 0; i < b_sub_count_; ++i) {
          const uint64_t t = b_sub_ts_[i];
          const double dt = t >= t_first ? static_cast<double>(t - t_first) : -static_cast<double>(t_first - t);
          double rem = std::fmod(dt, avg_period_ns);
          if (rem < 0.0) {
            rem += avg_period_ns;
          }
          const double angle = kTwoPi * (rem / avg_period_ns);
          sx += std::cos(angle);
          sy += std::sin(angle);
        }
        r = std::max(r, std::hypot(sx, sy) / static_cast<double>(b_sub_count_));
      }
      if (!any) {
        return;
      }
      if (r <= 0.0) {
        r = 0.0;
      } else if (r >= 1.0) {
        r = 1.0;
      }
      out.b_submit_phase_r = r;
      out.has_b_submit_phase = true;
    }

    StageAcc a_claim_to_submit_;
    StageAcc a_submit_to_done_;
    StageAcc b_claim_to_park_;
    StageAcc b_park_to_submit_;
    StageAcc b_submit_to_done_;
    StageAcc b_done_to_seen_;
    StageAcc pair_claim_to_both_;
    std::array<uint64_t, kMaxSamples> b_sub_ts_ {};
    std::size_t b_sub_count_ = 0;
    std::size_t n_ = 0;
    std::size_t who_last_a_ = 0;
    std::size_t who_last_b_ = 0;
    bool capped_ = false;
  };

  inline void format_pct(char *buf, std::size_t sz, const PctUs &p) {
    if (!buf || sz == 0) {
      return;
    }
    if (p.count == 0) {
      std::snprintf(buf, sz, "-");
    } else {
      std::snprintf(buf, sz, "%lld/%lld/%lld", static_cast<long long>(p.p50_us), static_cast<long long>(p.p95_us), static_cast<long long>(p.max_us));
    }
  }

}  // namespace viple_dual_timing
