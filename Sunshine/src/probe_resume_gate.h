/**
 * @file src/probe_resume_gate.h
 * @brief §PROBE-SLEEP（2026-12-20）：編碼器探測撞上系統睡眠時的判斷規則（純函式）。
 *
 * 實例（2026-12-20 01:34，host 2.1.52）：有人呼叫 SetSuspendState 讓主機進 S3，0.9 秒後 /launch 到了。桌面探測的複驗
 * 開不了顯示器、主機睡了約 24 秒、醒來後顯示器又過了將近 2 秒才回來。這段期間探測到的「沒有」都不是真的沒有：
 * - 探測結果的快取不該因此作廢；
 * - 完整探測會從第一個編碼器試起，顯示器剛好在中途回來的話，前面的硬體編碼器已經被淘汰，會選到後面的（甚至軟體編碼）。
 * 做法：只有量得到「探測期間睡過」或「剛醒來」時，才等顯示器回來再探測一次。沒有這個訊號時完全照舊，不多等。
 *
 * 等待的額度一律用「醒著的時間」算：steady_clock（QPC）在 Windows 把睡眠也算進去，用它訂期限的話醒來那一刻就過期了。
 * 這個標頭不含平台標頭，單元測試在 tests/unit/test_probe_resume_gate.cpp。
 */
#pragma once

#include <cstdint>

namespace video::probe_resume {

  /// 期間睡了這麼久才算數（量法是兩個系統計時器相減，各有約 16 ms 的誤差）
  inline constexpr std::int64_t k_min_slept_ms = 1000;
  /// 醒來之後多久之內算「剛醒來」（實測顯示器約 2 秒回來，較慢的顯示卡與螢幕留餘裕）
  inline constexpr std::int64_t k_recent_wake_ms = 15000;
  /// 一次 probe_encoders() 裡等顯示器的總額度（醒著的時間；等幾次都共用）。/launch 期間 HTTPS 只有一條執行緒，不能等太久
  inline constexpr std::int64_t k_max_wait_ms = 8000;
  /// 多久看一次顯示器回來了沒
  inline constexpr std::int64_t k_poll_ms = 250;

  /// 這段期間系統真的睡過
  inline bool slept(std::int64_t slept_ms) {
    return slept_ms >= k_min_slept_ms;
  }

  /**
   * @brief 探測的失敗可能只是睡眠造成的
   * @param slept_ms 這次探測期間系統睡了多久
   * @param since_wake_ms 距離上次醒來多久；負數＝不知道，或開機後沒有睡過
   */
  inline bool interrupted(std::int64_t slept_ms, std::int64_t since_wake_ms) {
    return slept(slept_ms) || (since_wake_ms >= 0 && since_wake_ms < k_recent_wake_ms);
  }

  enum class wait_e {
    ready,  ///< 要擷取的顯示器回來了
    again,  ///< 還沒，再等
    give_up,  ///< 等夠久了：照舊往下探測，由探測自己回報失敗
  };

  /**
   * @param awake_waited_ms 這一次已經等了多久（只算醒著的時間）
   * @param budget_ms 這次探測剩下的等待額度
   */
  inline wait_e next(bool display_ready, std::int64_t awake_waited_ms, std::int64_t budget_ms) {
    if (display_ready) {
      return wait_e::ready;
    }
    return awake_waited_ms >= budget_ms ? wait_e::give_up : wait_e::again;
  }

  /**
   * @brief 完整探測要不要重來一次。只重來一次，免得一直睡睡醒醒的機器卡在探測裡。
   * @param ran_full 真的跑了完整探測（或在那之前就因為沒有顯示器而失敗）；沿用快取時是 false
   * @param slept_ms 完整探測期間系統睡了多久
   */
  inline bool redo_full(bool ran_full, std::int64_t slept_ms, bool already_redone) {
    return ran_full && !already_redone && slept(slept_ms);
  }

}  // namespace video::probe_resume
