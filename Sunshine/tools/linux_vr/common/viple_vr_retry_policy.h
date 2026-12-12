// SPDX-License-Identifier: GPL-3.0-only
// §VR-CAP-RETRY：一卡一眼開擷取失敗時的重試退避，以及兩眼同時斷開後恢復時的原因判讀（純函式，可供單元測試獨立引入）。
//
// 「開擷取」有兩個地方原本失敗一次就放棄：
//   1. 擷取 socket 建不起來（CaptureServer::start）—— 例：server 比登入工作階段早起來，/run/user/<uid> 還沒建好；
//   2. 兩隻眼的 NVENC 開不起來（open_dual_device）—— 上一個場次剛拆、驅動還握著編碼 session（非同步拆除最久約 2 秒）。
// 兩者都改成有限次數的退避重試；等待本身在 display_linux_vr.cpp 用收場事件叫醒，這裡只算延遲與次數。
#pragma once

#include <cstdint>

namespace viple_vr {

  // 兩隻眼的 NVENC：第一次失敗後最多再試 3 次（250／500／1000 ms，合計約 1.75 秒）。
  // 這段等待在編碼執行緒上，串流收場要等它結束才收得完（收場訊號在 video.cpp，這裡拿不到），所以總等待壓在 2 秒內。
  inline constexpr uint32_t kDualCaptureOpenMaxAttempts = 4u;
  inline constexpr uint64_t kDualCaptureOpenInitialDelayMs = 250ull;
  inline constexpr uint64_t kDualCaptureOpenMaxDelayMs = 1000ull;

  // 擷取 socket：第一次失敗後最多再試 5 次（250 ms 起、加倍到 2 秒，合計約 5.75 秒）。
  // 這段等待在擷取執行緒上，每 50 ms 看一次串流是否收場，收場就立刻放棄。
  inline constexpr uint32_t kDualCaptureSocketMaxAttempts = 6u;
  inline constexpr uint64_t kDualCaptureSocketInitialDelayMs = 250ull;
  inline constexpr uint64_t kDualCaptureSocketMaxDelayMs = 2000ull;

  // 重試等待切成這麼短的片段，每片醒來檢查一次收場
  inline constexpr uint64_t kRetryWaitSliceMs = 50ull;

  /**
   * @brief 第 failed_attempts 次失敗後要等多久（0＝還沒失敗、不用等）。
   *
   * 指數退避：initial、2×initial、4×initial……最多 max_ms。
   */
  inline constexpr uint64_t viple_retry_delay_ms(uint32_t failed_attempts, uint64_t initial_ms, uint64_t max_ms) {
    if (failed_attempts == 0 || initial_ms == 0) {
      return 0;
    }
    uint64_t delay = initial_ms;
    for (uint32_t i = 1; i < failed_attempts; i++) {
      if (delay >= max_ms) {
        return max_ms;
      }
      delay *= 2;
    }
    return delay > max_ms ? max_ms : delay;
  }

  /**
   * @brief 已經失敗 failed_attempts 次，還要再試嗎（false＝放棄）。
   *
   * max_attempts 含第一次；例如 4 表示第一次加上 3 次重試。
   */
  inline constexpr bool viple_retry_should_continue(uint32_t failed_attempts, uint32_t max_attempts) {
    return failed_attempts < max_attempts;
  }

  /// 從第 1 次失敗到放棄，所有等待加起來多久（給 log 與測試核對上限）
  inline constexpr uint64_t viple_retry_total_wait_ms(uint32_t max_attempts, uint64_t initial_ms, uint64_t max_ms) {
    uint64_t total = 0;
    for (uint32_t failed = 1; failed < max_attempts; failed++) {
      total += viple_retry_delay_ms(failed, initial_ms, max_ms);
    }
    return total;
  }

  inline constexpr uint64_t dual_capture_open_retry_delay_ms(uint32_t failed_attempts) {
    return viple_retry_delay_ms(failed_attempts, kDualCaptureOpenInitialDelayMs, kDualCaptureOpenMaxDelayMs);
  }

  inline constexpr bool dual_capture_open_retry_should_continue(uint32_t failed_attempts) {
    return viple_retry_should_continue(failed_attempts, kDualCaptureOpenMaxAttempts);
  }

  inline constexpr uint64_t dual_capture_socket_retry_delay_ms(uint32_t failed_attempts) {
    return viple_retry_delay_ms(failed_attempts, kDualCaptureSocketInitialDelayMs, kDualCaptureSocketMaxDelayMs);
  }

  inline constexpr bool dual_capture_socket_retry_should_continue(uint32_t failed_attempts) {
    return viple_retry_should_continue(failed_attempts, kDualCaptureSocketMaxAttempts);
  }

  // ── §VR-DUAL-REBUILD-LOG：兩眼同時斷開又回來時，server 端判讀原因 ─────────────────
  // layer 計畫內重建擷取環（尺寸或格式變了）時會先關掉兩條連線、立刻用新尺寸重連；
  // 真的斷線（遊戲當掉、layer 停分眼）則是同一個程式隔 0.5 秒以上才回來，或換了一個程式。
  // server 看不到 layer 的原因，只能比對斷開前後的 InitMsg。
  enum class BothEyesGap : uint8_t {
    RingRebuild = 0,  ///< 同一個程式、尺寸或格式變了：layer 計畫內重建擷取環
    Reconnect = 1,  ///< 同一個程式、同樣的尺寸與格式：擷取連線斷了又連回來
    NewProcess = 2,  ///< 換了一個程式（遊戲重開、換遊戲）
  };

  struct EyeShape {
    uint32_t pid = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t vk_format = 0;
  };

  inline constexpr BothEyesGap classify_both_eyes_gap(const EyeShape &before, const EyeShape &after) {
    if (before.pid != after.pid) {
      return BothEyesGap::NewProcess;
    }
    if (before.width != after.width || before.height != after.height || before.vk_format != after.vk_format) {
      return BothEyesGap::RingRebuild;
    }
    return BothEyesGap::Reconnect;
  }

  inline constexpr const char *both_eyes_gap_name(BothEyesGap gap) {
    switch (gap) {
      case BothEyesGap::RingRebuild:
        return "planned ring rebuild";
      case BothEyesGap::NewProcess:
        return "new process";
      default:
        return "reconnect";
    }
  }

}  // namespace viple_vr
