/**
 * @file src/audio_tx_guard.h
 * @brief §AUDIO-TX-GUARD（2026-12-06）：多連線的音訊 socket 一直送不出去時的記錄與自救規則。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log，時間由呼叫端傳入。
 * 單元測試直接 include（tests/unit/test_audio_tx_guard.cpp）。
 *
 * 背景（平面多連線、本機出口限速 0.1 Mbps 約 10 秒 ×2）：限速解除後，同一條連線的影像 socket 立刻恢復，
 * 音訊 socket 的非阻塞 send_to 卻連續失敗約 30 秒（10 秒窗 audio=0/3020），限速當時排進去的舊封包 35 秒後才放出。
 * 原本任何錯誤都只把 audio_drop 加一，不記錯誤碼、不自救。這裡放一條連線的規則：
 *   1. 記錄：第一次失敗印錯誤碼；持續失敗時每 k_fail_log_interval 印一行（次數、持續多久、目前的錯誤碼）；
 *      恢復時印一行。
 *   2. 自救：連續失敗 ≥ k_rebuild_after、而且這段期間同一條連線的影像有送出去（＝鏈路本身是通的，只有音訊 socket 卡住）
 *      → 要求重建音訊 socket（同位址同埠，client 不必重新 HELLO）。重建沒用就退避（k_rebuild_gap_min 起加倍，
 *      封頂 k_rebuild_gap_max），送成功一次就歸零。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace audio_tx_guard {

  using steady = std::chrono::steady_clock;

  // ── 常數（全部寫死，沒有設定項）────────────────────────────────────────────
  /// 連續失敗這麼久才考慮重建。音訊每 5 ms 一個封包，1 秒＝約 200 次失敗，不會是偶發的 would_block
  constexpr std::chrono::milliseconds k_rebuild_after {1000};
  /// 兩次重建之間至少隔這麼久（第一次重建之後；每重建一次加倍）
  constexpr std::chrono::milliseconds k_rebuild_gap_min {5000};
  /// 退避的上限
  constexpr std::chrono::milliseconds k_rebuild_gap_max {30000};
  /// 持續失敗時兩行 log 之間至少隔這麼久
  constexpr std::chrono::milliseconds k_fail_log_interval {5000};

  /// link_fail_t 的結果
  struct fail_step_t {
    bool log_first = false;  ///< 這次是一段失敗的第一次：印錯誤碼
    bool log_still = false;  ///< 仍在失敗、距上一行夠久：印一行彙總
    bool log_recover = false;  ///< 這次送成功、結束一段失敗：印一行恢復
    bool want_rebuild = false;  ///< 呼叫端現在要重建音訊 socket（重建前已更新退避）
    uint32_t fails = 0;  ///< log_still／log_recover：這一段累計失敗幾次
    uint32_t would_block = 0;  ///< 其中幾次是 would_block（送出緩衝滿）
    long long fail_ms = 0;  ///< 這一段失敗持續多久（ms）
    uint32_t rebuilds = 0;  ///< 這一段要求過幾次重建（含這次）
  };

  /**
   * @brief 一條連線的音訊送出失敗追蹤。只在音訊執行緒存取；不是執行緒安全的。
   * on_fail／on_ok 每送一個封包呼叫一次（成功或失敗擇一）。
   */
  class link_fail_t {
  public:
    /// @param would_block 這次的錯誤是送出緩衝滿（would_block／try_again）
    /// @param video_tx 這條連線的影像累計送出封包數（判斷鏈路本身通不通）
    fail_step_t on_fail(bool would_block, uint64_t video_tx, steady::time_point now) {
      fail_step_t out;
      if (!failing_) {
        failing_ = true;
        since_ = now;
        last_log_ = now;
        video_mark_ = video_tx;
        rebuild_mark_ = now;
        fails_ = 0;
        wb_ = 0;
        rebuilds_ = 0;
        out.log_first = true;
      }
      if (fails_ < UINT32_MAX) {
        ++fails_;
      }
      if (would_block && wb_ < UINT32_MAX) {
        ++wb_;
      }
      // 時間倒退：當成剛開始（不會因此提早重建或印 log）
      if (now < since_) {
        since_ = now;
      }
      if (now < last_log_) {
        last_log_ = now;
      }
      if (now < rebuild_mark_) {
        rebuild_mark_ = now;
      }
      const auto elapsed = now - since_;
      if (!out.log_first && now - last_log_ >= k_fail_log_interval) {
        out.log_still = true;
        last_log_ = now;
      }
      // 重建：連續失敗夠久、距上一次重建（或這段失敗的開頭）過了退避時間、而且這段期間影像有送出去
      const auto wait = rebuilds_ == 0 ? k_rebuild_after : gap_;
      if (elapsed >= k_rebuild_after && now - rebuild_mark_ >= wait && video_tx > video_mark_) {
        out.want_rebuild = true;
        if (rebuilds_ < UINT32_MAX) {
          ++rebuilds_;
        }
        gap_ = rebuilds_ == 1 ? k_rebuild_gap_min : std::min(gap_ * 2, k_rebuild_gap_max);
        rebuild_mark_ = now;
        video_mark_ = video_tx;
      }
      fill(out, now);
      return out;
    }

    fail_step_t on_ok(steady::time_point now) {
      fail_step_t out;
      if (!failing_) {
        return out;
      }
      out.log_recover = true;
      fill(out, now);
      failing_ = false;
      gap_ = k_rebuild_gap_min;
      return out;
    }

    bool failing() const {
      return failing_;
    }

    /// 下一次重建前要等多久（測試用）
    std::chrono::milliseconds rebuild_gap() const {
      return gap_;
    }

  private:
    void fill(fail_step_t &out, steady::time_point now) const {
      out.fails = fails_;
      out.would_block = wb_;
      out.rebuilds = rebuilds_;
      out.fail_ms = now > since_ ? std::chrono::duration_cast<std::chrono::milliseconds>(now - since_).count() : 0;
    }

    bool failing_ = false;
    steady::time_point since_ {};
    steady::time_point last_log_ {};
    steady::time_point rebuild_mark_ {};
    uint64_t video_mark_ = 0;
    uint32_t fails_ = 0;
    uint32_t wb_ = 0;
    uint32_t rebuilds_ = 0;
    std::chrono::milliseconds gap_ {k_rebuild_gap_min};
  };

}  // namespace audio_tx_guard
