/**
 * @file src/session_rules.h
 * @brief 場次啟動／停止與 RTSP 參數的小規則（純函式，沒有相依，單元測試 tests/unit/test_session_rules.cpp）。
 */
#pragma once

#include <string_view>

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

  /**
   * @brief §FPS-CHANGE（2026-12-14）：串流中途收到 0x5504（client 要求改幀率）之後，這一場的 clientRefreshRateX100 還留不留。
   *
   * 0x5504 只帶整數幀率。原本的 X100 四捨五入後就是新幀率（59.94 配 60、29.97 配 30）就保留；不是的話照新舊幀率的比例換算
   * （補幀的 59.94 停補後要 120 就是 119.88，照整數 120 會比螢幕快、佇列慢慢填滿）。換算出來是整數幀率、或舊的 X100
   * 本來就跟舊幀率對不上時回 0，改照整數擷取。
   * 不用 1% 的採用規則：120 配 121 也在 1% 內，留下 12000 會讓擷取照 120、編碼器照 121。
   * 原本不清：Android 一律送 X100（30 fps 就送 3000），改成 60 之後擷取仍照 30/1 的精確節拍，編碼端每兩張就有一張是重複的。
   */
  constexpr int refresh_x100_after_fps_change(int new_fps, int old_fps, int old_x100) {
    if (new_fps <= 0 || old_x100 <= 0) {
      return 0;
    }
    if ((old_x100 + 50) / 100 == new_fps) {
      return old_x100;
    }
    if (!refresh_rate_x100_usable(old_fps, old_x100)) {
      return 0;
    }
    const int scaled = (int) (((long long) old_x100 * new_fps + old_fps / 2) / old_fps);
    return scaled == new_fps * 100 ? 0 : scaled;
  }

  /**
   * @brief §FPS-CHANGE：Windows 桌面擷取看到編碼執行緒寫入的新幀率（live_fps）時，要不要換節拍。
   *
   * 目前生效的節拍：strict（X100 換算的分子／分母）有值就是它，否則是整數 current_fps。
   * 跟 live_fps/1 相同就不動（不作廢節拍群組）；live_fps <= 0（沒有改過）也不動。
   */
  constexpr bool capture_rate_needs_update(unsigned strict_num, unsigned strict_den, int current_fps, int live_fps) {
    if (live_fps <= 0) {
      return false;
    }
    if (strict_num > 0) {
      return !(strict_den == 1 && strict_num == (unsigned) live_fps);
    }
    return live_fps != current_fps;
  }

  /**
   * @brief §REVIEW-1214 FPS-FALLBACK：用改過的幀率建編碼器失敗時，要不要退回上一個建成功的幀率。
   *
   * 原本建不起來就跟編碼器壞掉一樣處理：作廢 2D 探測快取、外層算一次快速失敗，下一輪又用同一個新幀率建，
   * 30 次後整場結束。幀率是 client 中途要求的，建不起來是「這個幀率不行」，退回原本能用的幀率繼續串流才對。
   * @param fps,x100 這次建編碼器用的（fps_state；fps＝0 表示這一場沒改過，用的是原始設定）
   * @param good_fps,good_x100 上一次建成功（或就地改成功）的；good_fps＝0 表示原始設定
   * @return true＝這次失敗是改幀率造成的，退回 good 再建；false＝用的就是已知能建的幀率，照原本的失敗處理
   */
  constexpr bool fps_change_should_fall_back(int fps, int x100, int good_fps, int good_x100) {
    return fps > 0 && (fps != good_fps || x100 != good_x100);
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

  /**
   * @brief §REVIEW-1224 S2-1：場次放進清單之後、啟動之前再確認一次裝置：現在還可不可以用。
   *
   * 停用與取消配對是先改配對清單、再掃場次清單；這裡是先放進場次清單、再看配對清單，所以至少有一邊看得到對方。
   * @param uuid 場次的裝置 uuid；空字串＝身分不明，照原本的規則放行。
   * @param gateway_uuid 瀏覽器閘道的固定身分，不在配對清單裡，不適用。
   * @param allowed 配對清單的答案（nvhttp::client_allowed）。
   */
  constexpr bool device_revoked(std::string_view uuid, std::string_view gateway_uuid, bool allowed) {
    return !uuid.empty() && uuid != gateway_uuid && !allowed;
  }
}  // namespace session_rules
