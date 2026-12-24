/**
 * @file rtc_timing.h
 * @brief 直連打洞的等待期限（docs/specs/browser_streaming.md §6）。純邏輯：時間由呼叫端給，不碰網路。
 */
#pragma once

#include <algorithm>
#include <cstdint>

namespace gw {
  inline constexpr uint64_t rtc_path_ms = 5000;  ///< 瀏覽器回 answer 後先等這麼久（打中通常不到 1 秒）
  inline constexpr uint64_t rtc_candidate_grace_ms = 1500;  ///< 晚到的候選到了以後，最多再給這麼久試一次

  /**
   * @brief 這次直連到什麼時候還沒打通就收掉。
   *
   * 平常是 answer 後 rtc_path_ms；若在 answer 之後又收到新的候選（自己的 srflx 或瀏覽器的），
   * 從最後一個候選算 candidate_grace_ms。只有候選晚到時才延長，最多延到最後候選後 1.5 秒，
   * 外層仍受連線總逾時（rtc_connect_ms，20 秒）限制；沒有新候選的打不通組合照原本 5 秒收掉。
   */
  inline uint64_t rtc_path_deadline(uint64_t answered_at, uint64_t last_candidate_at, uint64_t path_ms = rtc_path_ms, uint64_t grace_ms = rtc_candidate_grace_ms) {
    const uint64_t base = answered_at + path_ms;
    if (last_candidate_at <= answered_at) {
      return base;
    }
    return std::max(base, last_candidate_at + grace_ms);
  }

  inline bool rtc_path_expired(uint64_t now, uint64_t answered_at, uint64_t last_candidate_at, uint64_t path_ms = rtc_path_ms, uint64_t grace_ms = rtc_candidate_grace_ms) {
    return now > rtc_path_deadline(answered_at, last_candidate_at, path_ms, grace_ms);
  }
}  // namespace gw
