/**
 * @file src/vr/vr_orch_gate.h
 * @brief §VR-RELAUNCH（2026-12-06）：SteamVR 編排器（vr_orchestrator.cpp）幾個「現在可不可以」的判斷。
 *
 * 純邏輯：只用標準函式庫、不碰平台與時鐘，可以脫離整個 server 單獨編譯測試（tests/unit/test_vr_orch_gate.cpp）。
 * 狀態以 uint8_t 傳入，數值與 `vr::orchestrator::state_e` 相同（vr_orchestrator.cpp 用 static_assert 對齊）。
 *
 * 2026-12-06 用開發機模擬頭盔＋host 實測（2.0.440）：
 *   (a) 場次結束後立刻重開會拿到 `503 VR_BUSY: SteamVR orchestration busy`。start() 只收 IDLE／RESTORE_PENDING／ERROR，
 *       上一場還在收（QUIT_STEAMVR 等 SteamVR 啟動滿 20 秒，實測停在那裡 16 秒）、或上一次啟動在排隊時就被取消
 *       （狀態留在 PRECHECK、要等編排執行緒醒來才清，實測 12 秒）的這段期間，每一次 /launch 都被拒。
 *   (b) 場次結束後重啟服務：新的 server 狀態是 IDLE，閒置關 SteamVR 只在 RESTORE_PENDING 跑，我們開的 SteamVR 與
 *       套在 steamvr.vrsettings 上的 guard 就一直留著（實測重啟後 2 分 40 秒仍在，要手動關 SteamVR 才還原）。
 */
#pragma once

#include <cstdint>
#include <string_view>

namespace vr::orch_gate {
  /// 與 vr::orchestrator::state_e 相同的數值
  inline constexpr uint8_t k_idle = 0;
  inline constexpr uint8_t k_precheck = 1;
  inline constexpr uint8_t k_active_last = 13;  ///< 1～13＝編排進行中（DRIVER_LOST 是 13）
  inline constexpr uint8_t k_stopping = 14;
  inline constexpr uint8_t k_restore_pending = 15;
  inline constexpr uint8_t k_error = 16;

  /// §QUIT-SETTLE：SteamVR 啟動後多久才可以結束它（與 vr_platform_win.cpp 的 wait_steamvr_settled 相同）
  inline constexpr uint32_t k_settle_ms = 20000;

  /// start() 時編排器的樣子（全部在 g_mtx 下讀）
  struct start_input_t {
    uint8_t state = k_idle;
    bool pending = false;  ///< 已經有排好、還沒被編排執行緒取走的 job
    bool stop_req = false;  ///< 有人要求停止，編排執行緒還沒處理完
    bool in_session = false;  ///< 編排執行緒正在跑一場（取走 job 起，到這一場收成 RESTORE_PENDING／ERROR 為止）
    /// run_session 已經返回、編排執行緒在做收尾（disarm、STOPPING → RESTORE_PENDING）。它在清 stop 要求之前就設，
    /// 「stop 要求剛清掉、狀態還沒改」那一瞬間才不會被當成真的在跑
    bool ending = false;
  };

  enum class start_e : uint8_t {
    accept,  ///< 照常接受
    take_over,  ///< 上一次 start() 在排隊時被取消、狀態還留在 PRECHECK：直接換成這一次的 job
    wait,  ///< 上一場正在收場：等它收完再判斷一次
    busy,  ///< 真的有場次在跑（或已經有 job 在排）：回 busy
  };

  constexpr start_e decide_start(const start_input_t &in) {
    if (in.pending) {
      return start_e::busy;
    }
    if (in.in_session) {
      // 編排執行緒還在這一場裡：被要求停止了、或已經在收尾＝在收場，等它；都沒有＝真的在跑
      return in.stop_req || in.ending ? start_e::wait : start_e::busy;
    }
    if (in.state == k_idle || in.state == k_restore_pending || in.state == k_error) {
      return start_e::accept;
    }
    if (in.state == k_precheck) {
      // 不在場次裡、沒有 job，狀態卻是 PRECHECK：start() 設好之後、編排執行緒取走之前就被 stop() 取消了
      // （§REVIEW-1103 B041-2）。原本要等編排執行緒醒來才退回 IDLE，這段期間的 /launch 全部 503。
      return start_e::take_over;
    }
    // 不在場次裡卻是 1～14 的其他狀態：只會在編排執行緒剛取走 job、還沒標記之前的一瞬間（實際上兩者在同一次鎖內），
    // 保守當成收場中
    return start_e::wait;
  }

  /**
   * @brief server 啟動時（或任何時候）狀態是 IDLE，SteamVR 卻還開著、guard 也還套著：那是上一個 server 開的、還沒還原。
   *        改成 RESTORE_PENDING，交給閒置關 SteamVR（沒有遊戲 30 秒、上限 90 秒；遊戲還開著上限 2 分鐘）收掉並還原 guard。
   * @param guard_pending steamvr.vrsettings 有我們還沒還原的 guard（marker 檔在）
   * @param vrserver_running vrserver 在跑（在跑時 guard 還原不了）
   * @param pending 已經有新的 job 在排（那一場會自己處理 SteamVR）
   */
  constexpr bool adopt_orphan_steamvr(uint8_t state, bool guard_pending, bool vrserver_running, bool pending) {
    return state == k_idle && guard_pending && vrserver_running && !pending;
  }

  /// §QUIT-SETTLE：SteamVR 已經可以結束（沒在跑、或啟動滿 k_settle_ms）
  constexpr bool steamvr_settled(uint32_t uptime_ms) {
    return uptime_ms == 0 || uptime_ms >= k_settle_ms;
  }

  /// 曆法日期 → 自 1970-01-01 起的天數（Howard Hinnant 的 days_from_civil；不管時區，只拿來比同一個時鐘的兩個時刻）
  constexpr int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
  }

  /// 牆上時間（當地時間的年月日時分秒）→ 秒數。與 steam_log_line_time() 同一個尺度
  constexpr int64_t civil_seconds(int64_t y, unsigned mo, unsigned d, unsigned h, unsigned mi, unsigned s) {
    return days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
  }

  /**
   * @brief Steam log 一行開頭的 `[YYYY-MM-DD HH:MM:SS]`（當地時間）→ civil_seconds() 的秒數；格式不對回 -1。
   *        例：`[2026-12-06 12:47:07] CRemoteClientDongle::OnRemoteClientUSBTriggerHotplug() valid`
   */
  constexpr int64_t steam_log_line_time(std::string_view line) {
    // 位置：[ 0、年 1-4、- 5、月 6-7、- 8、日 9-10、空白 11、時 12-13、: 14、分 15-16、: 17、秒 18-19、] 20
    if (line.size() < 21 || line[0] != '[' || line[5] != '-' || line[8] != '-' || line[11] != ' ' || line[14] != ':' || line[17] != ':' || line[20] != ']') {
      return -1;
    }
    const auto num = [&line](size_t at, size_t n) -> int64_t {
      int64_t v = 0;
      for (size_t i = at; i < at + n; ++i) {
        if (line[i] < '0' || line[i] > '9') {
          return -1;
        }
        v = v * 10 + (line[i] - '0');
      }
      return v;
    };
    const int64_t y = num(1, 4), mo = num(6, 2), d = num(9, 2), h = num(12, 2), mi = num(15, 2), s = num(18, 2);
    if (y < 0 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60) {
      return -1;
    }
    return civil_seconds(y, static_cast<unsigned>(mo), static_cast<unsigned>(d), static_cast<unsigned>(h), static_cast<unsigned>(mi), static_cast<unsigned>(s));
  }

  /// SteamVR 啟動後這麼多秒內寫的 hotplug 不算頭盔要求
  inline constexpr int64_t k_steamlink_startup_grace_s = 15;

  /**
   * @brief §VR-YIELD-STEAMLINK：remote_connections.txt 尾端的 hotplug 那一行（跟等待開始時記下的不同）算不算「頭盔要了
   *        Steam 串流」。
   *
   * 2026-12-06 實測：SteamVR 啟動（以及結束）時 Steam 自己也會寫一行 `OnRemoteClientUSBTriggerHotplug`，大約在啟動後
   * 2 秒。場次很短（幾秒就結束）時這一行晚於基準線，場次結束 2 秒就被當成頭盔要了 Steam 串流、立刻關 SteamVR（遊戲
   * 還開著也一起關），斷線後接不回原本的遊戲。SteamVR 啟動後 k_steamlink_startup_grace_s 秒內寫的那一行不算。
   * @param changed 這一行跟基準線不同（沒有新的一行就一定不算）
   * @param line_t 這一行的時間（steam_log_line_time()；-1＝讀不到）
   * @param steamvr_start_t SteamVR 啟動的時刻（同一個尺度；-1＝不知道）
   * @return 讀不到任何一個時間時照舊算（原本的行為）
   */
  constexpr bool steamlink_request(bool changed, int64_t line_t, int64_t steamvr_start_t) {
    if (!changed) {
      return false;
    }
    if (line_t < 0 || steamvr_start_t < 0) {
      return true;
    }
    return line_t - steamvr_start_t > k_steamlink_startup_grace_s;
  }
}  // namespace vr::orch_gate
