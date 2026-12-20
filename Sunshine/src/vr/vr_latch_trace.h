/**
 * @file src/vr/vr_latch_trace.h
 * @brief VipleStream 2.0 §VR-LATCH-CENTER：vr_latch_ab 專用的每 10 s 相位／ppm 診斷軌跡。
 *
 * 只在設了 `vr_latch_ab` 的場次由 stream.cpp 在控制器外部收集，不更動控制器的任何演算法。
 * 每筆 LATCH 記一個字元（64 格 Base64 字元集）：
 *   - `ph`：slack 取模 0～T 分 64 格；沒有採計（suspect／hold／重複 frameId／離群）印 `.`。
 *   - `ppm`：同一筆當下送出的 ppm（含基準、burst），−320～+320 分 64 格（每格 10 ppm），超出夾住。
 *
 * 純標頭、只用標準函式庫；呼叫端負責序列化存取（例如以 mutex 保護）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace vr::latch {

  class trace_t {
  public:
    static constexpr std::size_t kMaxSamples = 256;
    static constexpr int32_t kPpmMin = -320;
    static constexpr int32_t kPpmMax = 320;
    static constexpr double kOutlierPeriods = 1.5;
    static constexpr uint32_t kPeriodMinNs = 5'000'000;
    static constexpr uint32_t kPeriodMaxNs = 50'000'000;
    static constexpr const char kAlphabet[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    struct snapshot_t {
      std::size_t n = 0;
      std::string ph;
      std::string ppm;
    };

    /// 設定協商的 host 虛擬 vsync 週期（只接受 5～50 ms，其餘清成 0）
    void set_host_period(uint32_t host_period_ns) {
      host_period_ns_ = (host_period_ns >= kPeriodMinNs && host_period_ns <= kPeriodMaxNs) ? host_period_ns : 0;
    }

    /// 相位（slack 取模 0～T）壓縮成 64 格單一字元；週期無效或超出 ±1.5T 回 '.'
    static char encode_phase(int32_t slack_us, double period_us) {
      constexpr double kMinUs = static_cast<double>(kPeriodMinNs) / 1000.0;
      constexpr double kMaxUs = static_cast<double>(kPeriodMaxNs) / 1000.0;
      if (!(period_us >= kMinUs && period_us <= kMaxUs)) {
        return '.';
      }
      const double slack = static_cast<double>(slack_us);
      if (std::abs(slack) > kOutlierPeriods * period_us) {
        return '.';
      }
      double phase = std::fmod(slack, period_us);
      if (phase < 0.0) {
        phase += period_us;
      }
      if (phase >= period_us) {
        phase = 0.0;  // 極小的負值加上 period_us 可能捨入成 period_us 本身
      }
      const int idx = std::clamp(static_cast<int>(std::floor(phase * 64.0 / period_us)), 0, 63);
      return kAlphabet[idx];
    }

    /// ppm 壓縮成 64 格單一字元（−320～+320，每格 10 ppm，超出夾在兩端）
    static char encode_ppm(int32_t ppm) {
      const int clamped = std::clamp<int>(ppm, kPpmMin, kPpmMax - 1);
      return kAlphabet[(clamped - kPpmMin) / 10];
    }

    /**
     * @brief 記錄一則進過控制器的 LATCH；超過 kMaxSamples 筆就截斷，但仍更新 frameId 去重與週期。
     * @param slack_us LATCH.slackUs
     * @param display_period_ns LATCH.displayPeriodNs（只接受 5～50 ms）
     * @param frame_id LATCH.frameId（重複視為沒有採計）
     * @param ignored 這一筆是否被 hold 或判為 suspect
     * @param sent_ppm 同一筆當下送出的 ppm（含基準與 burst）
     */
    void record(int32_t slack_us, uint32_t display_period_ns, uint32_t frame_id, bool ignored, int32_t sent_ppm) {
      if (display_period_ns >= kPeriodMinNs && display_period_ns <= kPeriodMaxNs) {
        display_period_ns_ = display_period_ns;
      }
      const bool dup = have_frame_ && frame_id == last_frame_id_;
      have_frame_ = true;
      last_frame_id_ = frame_id;
      if (ph_.size() >= kMaxSamples) {
        return;
      }
      uint32_t mod_ns = display_period_ns_;
      if (host_period_ns_ != 0 && (mod_ns == 0 || host_period_ns_ < mod_ns)) {
        mod_ns = host_period_ns_;
      }
      const double period_us = static_cast<double>(mod_ns) / 1000.0;
      ph_.push_back((ignored || dup) ? '.' : encode_phase(slack_us, period_us));
      ppm_.push_back(encode_ppm(sent_ppm));
    }

    /// 取出目前累積的軌跡並清空字串（保留週期與 frameId 去重狀態）
    snapshot_t take() {
      snapshot_t out {ph_.size(), std::move(ph_), std::move(ppm_)};
      ph_.clear();
      ppm_.clear();
      return out;
    }

  private:
    uint32_t host_period_ns_ = 0;
    uint32_t display_period_ns_ = 0;
    bool have_frame_ = false;
    uint32_t last_frame_id_ = 0;
    std::string ph_;
    std::string ppm_;
  };

}  // namespace vr::latch
