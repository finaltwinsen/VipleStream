/**
 * @file src/ctrl_app_exit.h
 * @brief §REVIEW-1223 R5-1：App 結束時控制迴圈對每一場怎麼做（只依賴標準庫；單元測試 tests/unit/test_ctrl_app_exit.cpp）。
 *
 * 控制執行緒跟著廣播 context 開，場次要晚一點才放進清單；舊場次收尾時，新場次也可能沿用同一個 context。所以「App 已經結束」
 * 只能用來停掉清單裡現有的場次，迴圈本身要留著：之後才放進來的場次仍要有人收它的 ENet、看它的逾時、送出 controlEnd。
 * 迴圈只在服務關閉或廣播 context 拆除時離開。
 */
#pragma once

#include <chrono>
#include <cstdint>

namespace ctrl_app_exit {
  enum class action_e {
    keep,  ///< 不動
    notify_and_stop,  ///< 送「正常結束」的通知，再要求停止
    stop,  ///< 通知已經送過：只再要求停止一次（上一次要求時場次可能還在啟動，沒有生效）
  };

  /**
   * @brief 這一輪對一場串流做什麼。
   * @param app_running App 還在跑
   * @param seen_pass 這一場最後一次被迴圈掃到的輪次；@param pass 這一輪的輪次。查 App 狀態可能花很久（收程式、跑還原指令），
   *        這段時間才放進清單的場次是跟著下一個 App 來的，不可以用查到的舊結果去停它
   * @param has_peer 控制連線已連上。還沒連上的先等（連上或逾時），client 才收得到通知
   * @param notified 這一場已經送過通知
   */
  constexpr action_e step(bool app_running, std::uint64_t seen_pass, std::uint64_t pass, bool has_peer, bool notified) {
    if (app_running || seen_pass != pass || !has_peer) {
      return action_e::keep;
    }
    return notified ? action_e::stop : action_e::notify_and_stop;
  }

  /// 控制迴圈要不要離開：與 App、清單是不是空的都無關
  constexpr bool leave_loop(bool service_shutdown, bool broadcast_shutdown) {
    return service_shutdown || broadcast_shutdown;
  }

  /// 通知送出後最多等這麼久才拆控制連線
  inline constexpr std::chrono::milliseconds k_notice_linger {500};

  /**
   * @brief 通知還沒被對方確認時，先不要拆控制連線：拆了就不會重送，client 只看到斷線，會當成錯誤或去重連。
   * @param notified 送過通知；@param peer_connected 控制連線還是連上的；@param unacked 還有沒確認的可靠封包；@param since_notice 送出至今
   */
  constexpr bool hold_disconnect(bool notified, bool peer_connected, bool unacked, std::chrono::steady_clock::duration since_notice) {
    return notified && peer_connected && unacked && since_notice < k_notice_linger;
  }
}  // namespace ctrl_app_exit
