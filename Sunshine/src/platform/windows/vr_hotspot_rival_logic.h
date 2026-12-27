/**
 * @file src/platform/windows/vr_hotspot_rival_logic.h
 * @brief §VR-HOTSPOT-OTHER-SSID：別的程式在這張網卡上連「不同名稱」網路時的純邏輯。
 *
 * 不依賴 Windows 標頭：misc.cpp 的 on_acm 把 WLAN_CONNECTION_NOTIFICATION_DATA
 * 的 SSID 與原因碼填進來、照這裡的判斷更新狀態與決定下一步。單元測試在
 * tests/unit/test_vr_hotspot_rival.cpp。
 *
 * 背景：host 的 Steam 有時處在讀不到網卡序號的狀態，每約 43 秒用暫時設定檔連一個
 * 和頭盔熱點不同名稱的 SSID，約 2 秒後自己失敗，卻先切掉我們已經連好的連線。
 * 它連的是同一個 SSID 時（Steam 正常狀態）照舊退讓，不走這裡的快速接回。
 * SSID 只在這裡比對長度與位元組，不保留、不回傳內容，log 也不可以印它。
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hotspot_rival {

  /// 別的程式正在連的那一次，最多等它結束多久（毫秒）。逾時就不再等它，直接連我們的。
  inline constexpr std::int64_t kMaxWaitMs = 4000;
  /// 斷線被觀察到的時刻可能比別人的開始晚一個輪詢（看門狗平常 5 秒一輪），容忍這個落差（毫秒）。
  inline constexpr std::int64_t kDownSlackMs = 5000;
  /// 診斷 log 之間至少間隔多久（毫秒）。
  inline constexpr std::int64_t kLogGapMs = 60000;

  enum class match_e {
    same,      ///< 和這一輪 arm 的熱點 SSID 相同：照舊當退讓對象
    different, ///< 不同名稱：另外記，不更新退讓的安靜時間
    unknown,   ///< SSID 空白或長度 0（或這一輪還沒 arm）：不知道，照舊當退讓對象
  };

  /// 比對別人那一次連線的 SSID 位元組與本輪熱點 SSID。只看長度與內容是否全等。
  inline match_e classify(const char *want, std::size_t want_len, const unsigned char *ssid, std::size_t ssid_len) noexcept {
    if (!want || want_len == 0 || !ssid || ssid_len == 0) {
      return match_e::unknown;
    }
    if (want_len != ssid_len) {
      return match_e::different;
    }
    return std::memcmp(want, ssid, want_len) == 0 ? match_e::same : match_e::different;
  }

  /// 一次「別人連不同名稱」的通知種類（由 misc.cpp 對應 WLAN 的通知碼與原因碼）。
  enum class event_e {
    start,         ///< 別人開始連
    attempt_fail,  ///< connection_attempt_fail
    complete_fail, ///< connection_complete 且原因碼不是成功
    complete_ok,   ///< connection_complete 且成功（別人真的連上了別的網路）
  };

  enum class plan_e {
    none,          ///< 這裡不做決定（沒有不同名的別人，或已經用過這一次去接回）
    wait_other,    ///< 別人還在連、還在等它結束的時間內：先不要發我們的連線，免得互相取消
    reconnect_now, ///< 別人那一次失敗了（或等逾時了）：立刻連我們的不等退讓安靜時間與重連間隔
    succeeded,     ///< 別人用不同名稱成功連上：情境留給照舊退讓，絕對不走快速接回
  };

  /**
   * @brief 最近一次「別人連不同名稱」的紀錄。
   * @details 時間是呼叫端給的 steady_clock 毫秒（misc.cpp 的 now_ms，必須 > 0）。
   *          start 先到、結束通知後到；結束通知先到的話就把這一次的開始當成結束時刻。
   *          同一次連線可能連續來兩次失敗通知，開始時刻保留第一次的。
   *          consume() 之後這一次不再回 reconnect_now，要等下一次 start 才重新有效，
   *          這樣「接回失敗」就回到平常的重連間隔，不會對著同一次失敗一直立刻重連。
   */
  struct tracker_t {
    std::int64_t start_ms = 0; ///< 最後一次開始的時刻；0＝沒有看過不同名的別人
    std::int64_t end_ms = 0;   ///< 結束的時刻；0＝還沒有結束通知
    std::uint32_t fail_reason = 0; ///< 最後一次失敗的原因碼（只有數字，不含 SSID）
    bool failed = false;       ///< 最近一次是失敗結束
    bool succeeded = false;    ///< 最近一次是成功結束
    bool consumed = false;     ///< 這一次已經用來接回過了
    int attempts = 0;          ///< 看過的次數（給測試與狀態用，不進 log）

    bool seen() const noexcept {
      return start_ms != 0;
    }

    void reset() noexcept {
      *this = tracker_t {};
    }

    void on_event(event_e ev, std::int64_t now_ms, std::uint32_t reason = 0) noexcept {
      switch (ev) {
        case event_e::start:
          start_ms = now_ms;
          end_ms = 0;
          fail_reason = 0;
          failed = false;
          succeeded = false;
          consumed = false;
          ++attempts;
          break;
        case event_e::attempt_fail:
        case event_e::complete_fail:
          if (start_ms == 0) {
            start_ms = now_ms;
            ++attempts;
            consumed = false;
          }
          end_ms = now_ms;
          fail_reason = reason;
          failed = true;
          succeeded = false;
          break;
        case event_e::complete_ok:
          if (start_ms == 0) {
            start_ms = now_ms;
            ++attempts;
            consumed = false;
          }
          end_ms = now_ms;
          fail_reason = 0;
          failed = false;
          succeeded = true;
          break;
      }
    }

    /// 這一次已經拿去接回過了：同一次失敗不再觸發立刻接回。
    void consume() noexcept {
      if (seen()) {
        consumed = true;
      }
    }

    /// 開始時刻是不是在 now 前後 kDownSlackMs 內（斷線觀察可能比開始晚一個輪詢）。
    bool recent_start(std::int64_t now_ms) const noexcept {
      if (!seen()) {
        return false;
      }
      const std::int64_t d = start_ms - now_ms;
      return d <= kDownSlackMs && d >= -kDownSlackMs;
    }

    /**
     * @brief 依這一次的狀態決定下一步。
     * @param down_since_ms 這一場連上過、現在斷線的時刻；0＝不在斷線階段（快速加入階段）。
     *        不在斷線階段時，失敗結束就回 reconnect_now（照沒有別人繼續連，等待中的那段除外）。
     * @details 失敗結束要和斷線對得上才回 reconnect_now：結束在斷線之前太久（超過容忍的
     *          輪詢落差）的舊紀錄不算這一場被切斷的關係，回 none 由平常間隔處理。
     *          還在連的時候：now 超過開始 kMaxWaitMs 就當逾時，同樣要和斷線對得上。
     */
    plan_e plan(std::int64_t now_ms, std::int64_t down_since_ms) const noexcept {
      if (!seen()) {
        return plan_e::none;
      }
      if (succeeded) {
        return plan_e::succeeded;
      }
      if (consumed) {
        return plan_e::none;
      }
      if (end_ms == 0) {
        if (now_ms - start_ms < kMaxWaitMs) {
          return plan_e::wait_other;
        }
        // 等逾時：沒有結束通知也到這裡，不必再等它
        if (down_since_ms == 0) {
          return plan_e::reconnect_now;
        }
        return start_ms >= down_since_ms - kDownSlackMs ? plan_e::reconnect_now : plan_e::none;
      }
      if (!failed) {
        return plan_e::none;
      }
      if (down_since_ms == 0) {
        return plan_e::reconnect_now;
      }
      return end_ms >= down_since_ms - kDownSlackMs ? plan_e::reconnect_now : plan_e::none;
    }
  };

  /// 診斷 log 的節流：第一次與之後每 kLogGapMs 最多一行。
  inline bool log_due(std::int64_t last_log_ms, std::int64_t now_ms) noexcept {
    return last_log_ms == 0 || now_ms - last_log_ms >= kLogGapMs;
  }

}  // namespace hotspot_rival
