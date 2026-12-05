/**
 * @file src/session_rules.h
 * @brief 場次啟動／停止與 RTSP 參數的小規則（純函式，沒有相依，單元測試 tests/unit/test_session_rules.cpp）。
 */
#pragma once

namespace session_rules {
  /**
   * @brief client 回報的更新率（x-nv-video[0].clientRefreshRateX100）能不能當成精確的擷取節拍。
   *
   * 這個欄位是給 59.94 配 60 這種差一點點的更新率用的。和 maxFPS 差超過 1% 就不是這種用途
   * （已發佈的舊 Android client 會送面板更新率：60 fps 配 45 Hz、開補幀時 60 fps 配 120 Hz），
   * 照它擷取會少擷取或多擷取，所以不採用、改照 maxFPS。0＝client 沒送。
   */
  constexpr bool refresh_rate_x100_usable(int max_fps, int refresh_x100) {
    if (max_fps <= 0 || refresh_x100 <= 0) {
      return false;
    }
    const long long want = (long long) max_fps * 100;
    const long long diff = refresh_x100 > want ? refresh_x100 - want : want - refresh_x100;
    return diff * 100 <= want;  // 差距不超過 1%
  }

  /// 不採用時回 0（＝沒送），採用時原值
  constexpr int accepted_refresh_rate_x100(int max_fps, int refresh_x100) {
    return refresh_rate_x100_usable(max_fps, refresh_x100) ? refresh_x100 : 0;
  }

  /// 清理場次清單時對一個 slot 要做的事
  enum class clear_action_e {
    keep,  ///< 不動
    mark_only,  ///< 還沒啟動完：只留下停止要求（呼叫端已經標記），不可 stop／join
    stop_and_join,  ///< stop → join → 移出清單
  };

  /**
   * @brief 清理規則。
   * @param all true＝全部結束（/cancel、接管、關閉）；false＝例行清理，只收已經在停止中的。
   * @param not_started 場次已放進清單，但 session::start 還沒把它標成 RUNNING（狀態仍是 STOPPED）。
   *                    這時影像／音訊執行緒可能還沒建立，join 會丟 std::system_error 或等到 10 秒看門狗。
   * @param stopping 狀態是 STOPPING。
   */
  constexpr clear_action_e clear_action(bool all, bool not_started, bool stopping) {
    if (not_started) {
      return all ? clear_action_e::mark_only : clear_action_e::keep;
    }
    return (all || stopping) ? clear_action_e::stop_and_join : clear_action_e::keep;
  }
}  // namespace session_rules
