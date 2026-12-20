/**
 * @file src/vr/vr_dual_cadence.h
 * @brief VipleStream 2.0 §VR-ARRIVAL-JITTER：雙顯卡主機出幀節奏與相位抖動累積器。
 *
 * 純邏輯：只用標準函式庫、不碰平台標頭、不配置動態記憶體。熱路徑 push() 只做整數檢查與寫入陣列，
 * 排序與統計延到每 10 秒呼叫 take_summary() 時才做。識別字避開 Windows 標頭巨集（min／max／near／far 等）。
 *
 * 相位集中度 R 採用與 vr_latch.cpp／vr_latch_coherence.h 相同的定義：把時間對週期取餘數換算成角度
 * 2π × (t mod period) / period，算平均單位向量長度（0＝散開、1＝同相）。週期用視窗內實測的平均值（見 take_summary）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace vr::dual_cadence {

  struct pct_us_t {
    int64_t p50_us = 0;
    int64_t p95_us = 0;
    int64_t max_us = 0;
  };

  struct summary_t {
    std::size_t n = 0;
    pct_us_t interval_submit {};
    pct_us_t interval_ready {};
    pct_us_t interval_done {};
    double phase_r_submit = 0.0;
    double phase_r_ready = 0.0;
    double phase_r_done = 0.0;
    pct_us_t submit_to_ready {};
    pct_us_t ready_to_done {};
    std::size_t gaps = 0;
    int64_t gap_max_us = 0;
    bool capped = false;
  };

  class accumulator_t {
  public:
    static constexpr std::size_t kMaxSamples = 2048;

    /// 熱路徑：無效輸入直接跳過（不標 capped）；達上限後不再收並標記 capped
    void push(int64_t submit_ns, int64_t ready_ns, int64_t done_ns, int64_t period_ns) {
      if (period_ns <= 0 || submit_ns <= 0 || ready_ns <= 0 || done_ns <= 0) {
        return;
      }
      if (count_ >= kMaxSamples) {
        capped_ = true;
        return;
      }
      samples_[count_++] = sample_t {submit_ns, ready_ns, done_ns, period_ns};
    }

    std::size_t size() const {
      return count_;
    }

    bool capped() const {
      return capped_;
    }

    void clear() {
      count_ = 0;
      capped_ = false;
    }

    /// 計算摘要並清空累積器（樣本只在本視窗內比較，不跨視窗製造假漏格）
    summary_t take_summary() {
      summary_t out;
      const std::size_t n = count_;
      const bool was_capped = capped_;
      if (n == 0) {
        clear();
        return out;
      }

      // 相位集中度：週期用這個視窗實測的平均值，不用名目值。相位鎖定會把實際週期調整最多 ±200 ppm，10 秒就漂 2 ms
      // （144 Hz 的三成週期），拿名目週期取餘數會把這個漂移算成抖動。做法：視窗頭尾相隔幾個名目週期（四捨五入），
      // 頭尾的時間差除以它就是平均週期；每一筆再對這個週期取相位。
      out.phase_r_submit = phase_r(n, [this](std::size_t i) { return samples_[i].submit_ns; });
      out.phase_r_ready = phase_r(n, [this](std::size_t i) { return samples_[i].ready_ns; });
      out.phase_r_done = phase_r(n, [this](std::size_t i) { return samples_[i].done_ns; });

      std::array<int64_t, kMaxSamples> scratch {};
      for (std::size_t i = 0; i < n; ++i) {
        scratch[i] = ns_to_us(samples_[i].ready_ns - samples_[i].submit_ns);
      }
      out.submit_to_ready = compute_pct(scratch.data(), n);

      for (std::size_t i = 0; i < n; ++i) {
        scratch[i] = ns_to_us(samples_[i].done_ns - samples_[i].ready_ns);
      }
      out.ready_to_done = compute_pct(scratch.data(), n);

      if (n >= 2) {
        const std::size_t m = n - 1u;
        for (std::size_t i = 1; i < n; ++i) {
          scratch[i - 1u] = ns_to_us(samples_[i].submit_ns - samples_[i - 1u].submit_ns);
        }
        out.interval_submit = compute_pct(scratch.data(), m);

        for (std::size_t i = 1; i < n; ++i) {
          scratch[i - 1u] = ns_to_us(samples_[i].ready_ns - samples_[i - 1u].ready_ns);
        }
        out.interval_ready = compute_pct(scratch.data(), m);

        for (std::size_t i = 1; i < n; ++i) {
          const int64_t dt_ns = samples_[i].done_ns - samples_[i - 1u].done_ns;
          const int64_t dt_us = ns_to_us(dt_ns);
          scratch[i - 1u] = dt_us;
          const int64_t p_ns = samples_[i].period_ns;
          // 判斷 dt_ns > 1.5 * p_ns，用減法避免整數溢位
          if (dt_ns > p_ns && (dt_ns - p_ns) > (p_ns / 2)) {
            ++out.gaps;
            if (dt_us > out.gap_max_us) {
              out.gap_max_us = dt_us;
            }
          }
        }
        out.interval_done = compute_pct(scratch.data(), m);
      }

      out.n = n;
      out.capped = was_capped;
      clear();
      return out;
    }

  private:
    struct sample_t {
      int64_t submit_ns = 0;
      int64_t ready_ns = 0;
      int64_t done_ns = 0;
      int64_t period_ns = 0;
    };

    static int64_t ns_to_us(int64_t ns) {
      if (ns <= 0) {
        return 0;
      }
      const int64_t q = ns / 1000;
      const int64_t r = ns % 1000;
      return r >= 500 ? q + 1 : q;
    }

    template<class F>
    double phase_r(std::size_t n, F &&at) const {
      if (n < 2) {
        return n == 1 ? 1.0 : 0.0;
      }
      static constexpr double kTwoPi = 6.283185307179586;
      const int64_t t0 = at(0);
      const double span = static_cast<double>(at(n - 1u) - t0);
      const double nominal = static_cast<double>(samples_[0].period_ns);
      const double periods = std::floor(span / nominal + 0.5);
      const double period = periods >= 1.0 && span > 0.0 ? span / periods : nominal;
      double sx = 0.0;
      double sy = 0.0;
      for (std::size_t i = 0; i < n; ++i) {
        const double a = kTwoPi * std::fmod(static_cast<double>(at(i) - t0), period) / period;
        sx += std::cos(a);
        sy += std::sin(a);
      }
      return clamp_r(std::hypot(sx, sy) / static_cast<double>(n));
    }

    static double clamp_r(double r) {
      if (r <= 0.0) {
        return 0.0;
      }
      return r >= 1.0 ? 1.0 : r;
    }

    /// nearest-rank 分位數（與 vr_clock.cpp 相同：第 ceil(p·n) 小）
    static pct_us_t compute_pct(int64_t *buf, std::size_t len) {
      pct_us_t out;
      if (len == 0) {
        return out;
      }
      std::sort(buf, buf + static_cast<std::ptrdiff_t>(len));
      const std::size_t i50 = ((len * 50u + 99u) / 100u) - 1u;
      const std::size_t i95 = ((len * 95u + 99u) / 100u) - 1u;
      out.p50_us = buf[i50];
      out.p95_us = buf[i95];
      out.max_us = buf[len - 1u];
      return out;
    }

    std::array<sample_t, kMaxSamples> samples_ {};
    std::size_t count_ = 0;
    bool capped_ = false;
  };

}  // namespace vr::dual_cadence
