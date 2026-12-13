/**
 * @file src/vr/vr_game_exit.h
 * @brief §VR-GAME-CRASH：由遊戲行程的結束碼判斷它是自己當掉的，還是正常結束／被關掉。純函式，單元測試直接呼叫。
 *
 * 2026-12-05 配戴實測：遊戲進關卡時在自己的引擎裡存取違規（結束碼 0xC0000005），server 照「遊戲結束」正常收串流，
 * 頭盔只看到串流自己退出、沒有任何說明。Windows 上沒被接住的例外，行程的結束碼就是那個例外的 NTSTATUS。
 */
#pragma once

#include <cstdint>

namespace vr::game_exit {

  /**
   * @brief 結束碼是不是「行程自己當掉」。
   *
   * 算當掉：NTSTATUS 的錯誤碼（0xC000xxxx：存取違規、堆疊溢位、fail-fast、堆積損壞…）、沒被接住的 C++／.NET 例外、
   * 中斷點（assert）。
   * 不算：0、遊戲自己回的小數字、被 TerminateProcess 結束（工作管理員給 1、Stop-Process 給 0xFFFFFFFF）、
   * 0xC000013A（主控台被關掉＝有人要它結束）。
   */
  constexpr bool crashed(uint32_t code) {
    if (code == 0xC000013Au) {  // STATUS_CONTROL_C_EXIT
      return false;
    }
    if (code == 0xE06D7363u || code == 0xE0434352u) {  // 沒被接住的 C++ 例外、.NET 例外
      return true;
    }
    if (code == 0x80000003u) {  // STATUS_BREAKPOINT
      return true;
    }
    return (code & 0xFFFF0000u) == 0xC0000000u;
  }

  /**
   * @brief §VR-GAME-STUCK：遊戲已經不是 SteamVR 的場景程式、行程卻還活著，要不要把它當成「卡在關閉」收掉。
   *
   * 2026-12-06 配戴：Arizona Sunshine 從選單離開，10:01:37 呼叫 VR_Shutdown 後行程一直沒結束（連 taskkill 的關閉要求
   * 也不理，最後被強制結束）。host 只認「行程結束」與「Steam 說它沒在跑」，兩者都不成立，頭盔停在 SteamVR 空場景，
   * 使用者等了半分鐘才用組合鍵結束。同一款平常從「Game is quitting」到行程結束約 5 秒，桌球 3.5 秒，都走原本的
   * 「行程結束」路徑；場景程式短暫變成 0 又回來的遊戲看過最長 1.8 秒。
   *
   * 同一個行程裡關掉 VR 繼續跑的遊戲（桌面／VR 切換）不能 10 秒就收：用最近一段的 CPU 用量分開——幾乎沒在動才當成卡死。
   * 一直在動的，要空場景滿一分鐘才收（使用者在頭盔裡什麼都看不到，等同自己按結束）。
   *
   * @param secs_since_left 場景程式變成 0（行程還活著）到現在的秒數
   * @param recent_cpu_ms 最近一個完整量測窗（k_stuck_cpu_window_s 秒）裡行程用掉的 CPU 毫秒數；還沒量滿或讀不到傳負數
   */
  inline constexpr double k_stuck_idle_s = 10.0;
  inline constexpr double k_stuck_busy_s = 60.0;
  inline constexpr double k_stuck_cpu_window_s = 5.0;
  inline constexpr double k_stuck_idle_cpu_ms = 250.0;  // 5 秒內不到一顆核心的 5%

  /**
   * @brief §VR-GAME-STUCK-NOTIFY（2026-12-13）：上面判定卡住、host 收場並關遊戲時，隨 IDLE 送給 client 的 STATE code。
   *
   * 原本頭盔只看到串流結束、沒有說明。和 §VR-GAME-CRASH（23）同一條管道：只隨 IDLE 送、不是 ERROR；
   * 不認得的 client 只把 IDLE 的 code 記進 log（Qt client 的 session.cpp、Android 的 qxr_vrmsg.cpp 都只對 ERROR 有反應），行為和以前一樣。
   * 正式編號應該加進三份 VipleVr.h（`VIPLE_VR_STATE_CODE_GAME_STUCK 28`）；加了之後 vr_orchestrator.cpp 的 static_assert 會核對兩邊一致。
   */
  inline constexpr uint16_t k_state_code_stuck = 28;

  constexpr bool stuck_after_leaving_vr(double secs_since_left, double recent_cpu_ms) {
    if (secs_since_left >= k_stuck_busy_s) {
      return true;
    }
    return secs_since_left >= k_stuck_idle_s && recent_cpu_ms >= 0.0 && recent_cpu_ms < k_stuck_idle_cpu_ms;
  }

  /// log 用的英文說明；不是當掉的結束碼回空字串
  constexpr const char *describe(uint32_t code) {
    if (!crashed(code)) {
      return "";
    }
    switch (code) {
      case 0xC0000005u:
        return "access violation";
      case 0xC00000FDu:
        return "stack overflow";
      case 0xC0000409u:
        return "fail-fast (stack buffer overrun or abort)";
      case 0xC0000374u:
        return "heap corruption";
      case 0xC000001Du:
        return "illegal instruction";
      case 0xC0000017u:
      case 0xC000012Du:
        return "out of memory";
      case 0xC0000135u:
      case 0xC0000142u:
        return "a DLL is missing or failed to initialize";
      case 0xE06D7363u:
        return "unhandled C++ exception";
      case 0xE0434352u:
        return "unhandled .NET exception";
      case 0x80000003u:
        return "breakpoint (assertion)";
      default:
        return "unhandled exception";
    }
  }

}  // namespace vr::game_exit
