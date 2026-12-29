/**
 * @file src/platform/linux/kms_vblank_stats.h
 * @brief KMS 擷取的取樣時刻離最近一次螢幕更新多遠（[VIPLE-KMS-CAP]）。純邏輯，只用標準函式庫。
 *
 * KMS 擷取照自己的計時器取樣，跟螢幕的更新沒有對齊，畫面平均要多等一段才被取走。對齊值不值得做，看實際主機上這段有多長：
 * 60 Hz 螢幕平均約 8 ms，120 Hz 約 4 ms。這裡只統計，不改變取樣的時機。
 */
#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <vector>

namespace platf::kms_vblank {
  constexpr std::chrono::seconds k_window {30};  ///< 多久寫一行
  constexpr int k_max_misses = 30;  ///< 連續這麼多次問不到才放棄（換模式、螢幕關閉的那一下會暫時失敗）

  struct vblank_t {
    std::uint64_t seq = 0;  ///< 第幾次更新
    std::int64_t ns = 0;  ///< 那一次的時刻（單調時鐘，跟 steady_clock 同一個）
  };

  struct report_t {
    double secs = 0;
    std::uint32_t samples = 0;
    std::uint32_t repeated = 0;  ///< 跟上一次取樣是同一個 framebuffer：兩次取樣之間畫面沒有換
    double refresh_hz = 0;  ///< 0＝算不出來
    double age_avg_ms = 0;
    double age_p50_ms = 0;
    double age_p95_ms = 0;
    int error = 0;  ///< 不是 0：驅動給不出更新時刻（errno），上面的時間都不算數，之後也不會再有報告
  };

  /// 只由擷取執行緒使用
  class stats_t {
  public:
    using clock = std::chrono::steady_clock;

    /// 還要不要向驅動問更新時刻。驅動明說不支援、或連續好幾次都問不到，就不再問
    bool wanted() const {
      return error_ == 0;
    }

    /// 目前視窗估的更新率 ×100。視窗在 take() 後重新開始的頭幾張還估不出來時，
    /// 回上一個視窗的值（不要每 30 秒短暫歸零，呼叫端會誤判成拿不到更新率）；
    /// 還沒有任何估計、或驅動已經放棄回報更新時刻時回 0。
    std::uint32_t refresh_x100() const {
      if (error_ != 0) {
        return 0;
      }
      if (samples_ > 0 && last_.seq > first_.seq && last_.ns > first_.ns) {
        last_refresh_x100_ = static_cast<std::uint32_t>(std::llround(static_cast<double>(last_.seq - first_.seq) * 1e11 / static_cast<double>(last_.ns - first_.ns)));
      }
      return last_refresh_x100_;
    }

    void note_error(int err) {
      const bool unsupported = err == EOPNOTSUPP || err == ENOTTY || err == ENOSYS;
      if (!unsupported && ++misses_ < k_max_misses) {
        return;
      }
      error_ = err != 0 ? err : -1;
      ages_.clear();
    }

    /// 取到一張。at＝取樣的時刻；vblank＝取樣之後才問的，更新剛好落在兩者之間時會比 at 晚，當成 0
    void note(clock::time_point at, std::uint32_t fb_id, vblank_t vblank) {
      misses_ = 0;
      if (samples_ == 0) {
        started_ = at;
        first_ = vblank;
      } else if (fb_id == last_fb_) {
        ++repeated_;
      }
      last_fb_ = fb_id;
      last_ = vblank;
      ++samples_;
      const auto at_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();
      ages_.push_back(static_cast<float>(static_cast<double>(std::max<std::int64_t>(0, at_ns - vblank.ns)) / 1e6));
    }

    /// 滿一個視窗就給一份報告並重新開始；問不到更新時刻時只給一次
    std::optional<report_t> take(clock::time_point now) {
      if (error_ != 0) {
        if (error_reported_) {
          return std::nullopt;
        }
        if (!error_since_) {
          error_since_ = now;
        }
        if (now - *error_since_ < k_window) {
          return std::nullopt;
        }
        error_reported_ = true;
        report_t r;
        r.secs = std::chrono::duration<double>(now - *error_since_).count();
        r.error = error_;
        return r;
      }
      if (samples_ == 0 || now - started_ < k_window) {
        return std::nullopt;
      }
      report_t r;
      r.secs = std::chrono::duration<double>(now - started_).count();
      r.samples = samples_;
      r.repeated = repeated_;
      if (last_.seq > first_.seq && last_.ns > first_.ns) {
        r.refresh_hz = static_cast<double>(last_.seq - first_.seq) * 1e9 / static_cast<double>(last_.ns - first_.ns);
      }
      r.age_avg_ms = std::accumulate(ages_.begin(), ages_.end(), 0.0) / static_cast<double>(ages_.size());
      r.age_p50_ms = percentile(50);
      r.age_p95_ms = percentile(95);
      samples_ = repeated_ = 0;
      ages_.clear();
      return r;
    }

  private:
    double percentile(std::size_t p) {
      const auto it = ages_.begin() + static_cast<std::ptrdiff_t>(std::min(ages_.size() - 1, ages_.size() * p / 100));
      std::nth_element(ages_.begin(), it, ages_.end());
      return *it;
    }

    clock::time_point started_ {};
    vblank_t first_ {};
    vblank_t last_ {};
    std::uint32_t last_fb_ = 0;
    std::uint32_t samples_ = 0;
    std::uint32_t repeated_ = 0;
    std::vector<float> ages_;
    mutable std::uint32_t last_refresh_x100_ = 0;  ///< 上一個估得出的更新率 ×100（跨視窗保留）
    int misses_ = 0;
    int error_ = 0;
    bool error_reported_ = false;
    std::optional<clock::time_point> error_since_;
  };
}  // namespace platf::kms_vblank
