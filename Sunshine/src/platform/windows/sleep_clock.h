/**
 * @file src/platform/windows/sleep_clock.h
 * @brief §PROBE-SLEEP：量系統睡了多久、什麼時候醒來。只讀系統的計時器，不註冊任何通知。
 */
#pragma once

#include <cstdint>

#include <windows.h>
// powrprof.h 要在 windows.h 之後
#include <powrprof.h>

namespace platf::sleep_clock {

  /// 開機以來「醒著」的毫秒數（睡眠與休眠期間不走）
  inline std::int64_t awake_ms() {
    ULONGLONG t = 0;
    QueryUnbiasedInterruptTime(&t);  // 單位 100 ns
    return (std::int64_t) (t / 10000);
  }

  /// 開機以來睡掉的毫秒數。兩次相減＝這段期間睡了多久（誤差約 16 ms）
  inline std::int64_t slept_total_ms() {
    return (std::int64_t) GetTickCount64() - awake_ms();
  }

  /// 距離上次醒來多久（毫秒）；-1＝開機後沒有睡過或問不到。LastWakeTime 和 GetTickCount64 同一個起點、都包含睡眠（host 實測）
  inline std::int64_t since_wake_ms() {
    ULONGLONG wake = 0;
    if (CallNtPowerInformation(LastWakeTime, nullptr, 0, &wake, sizeof(wake)) != 0 || wake == 0) {
      return -1;
    }
    const auto ms = (std::int64_t) GetTickCount64() - (std::int64_t) (wake / 10000);
    return ms < 0 ? 0 : ms;
  }

}  // namespace platf::sleep_clock
