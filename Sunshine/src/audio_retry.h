/**
 * @file src/audio_retry.h
 * @brief LD-016：音訊擷取初始化失敗時的重試節奏與 log 節流。純函式，給單元測試直接用。
 *
 * 開機後不久就開場時，預設播放端點可能還沒出現（實例 BR9Q4Z：0x80070490 ERROR_NOT_FOUND，整場 21 分鐘無聲）。
 * 以前失敗一次就整場不再試；現在場次存續期間以 1、2、5、10、10…秒的間隔重試。
 */
#pragma once

#include <chrono>
#include <string>
#include <string_view>

namespace audio_retry {

  /// 第 attempt 次失敗（從 0 起算）之後要等多久再試：1、2、5 秒，之後固定 10 秒
  inline std::chrono::milliseconds delay_after(int attempt) {
    using namespace std::chrono_literals;
    switch (attempt) {
      case 0:
        return 1000ms;
      case 1:
        return 2000ms;
      case 2:
        return 5000ms;
      default:
        return 10000ms;
    }
  }

  /// 一場串流的初始化重試狀態
  struct state_t {
    int failures = 0;  ///< 已經失敗幾次
    std::string last_reason;  ///< 上一次失敗的原因（log 只在原因改變時印）

    /// 記一次失敗。回 true＝原因跟上一次不同（第一次失敗也算），這次要印 log
    bool note_failure(std::string_view reason) {
      ++failures;
      const bool changed = reason != last_reason;
      last_reason = std::string {reason};
      return changed;
    }

    /// 剛記的那次失敗之後要等多久
    std::chrono::milliseconds next_delay() const {
      return delay_after(failures > 0 ? failures - 1 : 0);
    }

    /// 成功時是不是「重試之後才成功」（要通知 client 恢復）
    bool recovered() const {
      return failures > 0;
    }
  };

}  // namespace audio_retry
