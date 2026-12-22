/**
 * @file src/app_release_policy.h
 * @brief §IDLE-KEEP-STEAM（2026-12-06）：client 異常斷線後閒置看門狗怎麼放掉場次，以及 /cancel 對無主的 Steam 遊戲怎麼做。
 *
 * 純邏輯：只用標準函式庫，可以脫離整個 server 單獨編譯測試（tests/unit/test_app_release_policy.cpp）。
 *
 * 背景：client 斷線約 1 分半後（RTSP 場次沒了＋閒置 60 秒），閒置看門狗原本一律 terminate()（§M.2）。
 * 一般 app 的行程在我們的 Job Object 裡，terminate() 會把它關掉；Steam 的 app 只是 steam:// 網址處理器，
 * 遊戲是 Steam 的子程式，terminate() 關不到——結果 host 忘了這一場（serverinfo 回 currentgame=0），遊戲卻還開著。
 * client 的「結束」看到 currentgame=0 就不送 /cancel（回「nothing is running」），使用者要重新串流一次才關得掉。
 *
 * 做法：
 *   - 閒置看門狗遇到「Steam 來源、不是 PCVR、遊戲行程還在安裝資料夾底下跑」時只放掉擁有者、保留 app 狀態
 *     （上游的行為：斷線後 app 留著，直到 /cancel）。Steam 看門狗照常監看，遊戲自己結束時一樣收掉場次，
 *     所以不會回到 §M.2 之前「永遠 BUSY」的狀況；遊戲已經不在時照舊 terminate()。
 *   - /cancel 遇到無主的 Steam 遊戲時照「結束 App」處理（請遊戲關閉、10 秒後強制），不走給管理者接手用的 detach()。
 *     沒有擁有者時要求結束的是任何已配對裝置——等同上游「誰都可以結束斷線後留下的 app」。
 */
#pragma once

namespace proc {
  /// 閒置看門狗放掉場次的方式
  enum class idle_release_e {
    terminate,  ///< 整個收掉（app 狀態、擁有者、prep 還原指令）
    keep_app,  ///< 只放掉擁有者；app 狀態留著，之後 /cancel 才找得到遊戲
  };

  /**
   * @param steam_source 這一場是從 Steam 匯入的 app（遊戲不在我們的 Job Object 裡）
   * @param vr_pcvr      PCVR 場次（running() 看編排器，維持原本的處理）
   * @param game_alive   遊戲安裝資料夾底下還有行程
   */
  constexpr idle_release_e idle_release_action(bool steam_source, bool vr_pcvr, bool game_alive) {
    return steam_source && !vr_pcvr && game_alive ? idle_release_e::keep_app : idle_release_e::terminate;
  }

  /// /cancel 對正在跑的 app 的處理
  enum class cancel_e {
    leave,  ///< 沒有東西在跑
    soft_detach,  ///< 管理者接手別人的 Steam 遊戲：放掉場次、遊戲留給原本的人
    quit_game,  ///< 結束 app（Steam 遊戲也請它關閉）
  };

  /**
   * 擁有權檢查（別人的場次、呼叫者又不是管理者 → 403）在這之前已經做完，走到這裡的非擁有者只有管理者與「沒有擁有者」兩種。
   * @param app_running  拿到狀態鎖之後確認過還在跑
   * @param same_caller  呼叫者就是擁有者
   * @param no_owner     沒有擁有者（閒置看門狗放掉了）
   * @param steam_source 這一場是從 Steam 匯入的 app
   */
  constexpr cancel_e cancel_action(bool app_running, bool same_caller, bool no_owner, bool steam_source) {
    if (!app_running) {
      return cancel_e::leave;
    }
    if (steam_source && !same_caller && !no_owner) {
      return cancel_e::soft_detach;
    }
    return cancel_e::quit_game;
  }

  /**
   * §RESUME-CLAIM（2026-12-06）：/resume 接回無主的場次（閒置看門狗放掉擁有者、app 還留著）時，呼叫者成為擁有者——
   * 和 /launch 接回孤兒時 execute() 設擁有者一樣。不設的話接回後整場無主：其他已配對裝置可以 /resume 或 /cancel 它，
   * 閒置看門狗也不會再啟動。沒有配對身分的呼叫（relay 代打、只憑共用 PSK）不設，維持無主（/launch 也是設成空的）。
   * 擁有者自己、或管理者接回別人的場次：擁有者不變。
   * @param no_owner     擁有權檢查時沒有擁有者
   * @param caller_known 呼叫者有配對身分（憑證 uuid 不是空的）
   */
  constexpr bool resume_claims_owner(bool no_owner, bool caller_known) {
    return no_owner && caller_known;
  }

  /// /resume 的擁有權檢查結果
  enum class resume_e {
    deny,  ///< 別人的場次 → 403
    allow,  ///< 直接接回，擁有者不變（無主的另由 resume_claims_owner() 決定）
    take_over,  ///< 使用者在 client 上確認要接手：斷開原本的連線、換擁有者，app 不關
  };

  /**
   * §RESUME-TAKEOVER（2026-12-23）：要接手的正好是同一個程式時，client 送的是 /resume 而不是 /launch，takeover=1 一樣會帶。
   * 原本 /resume 不看它、一律 403，使用者按了「接手」也接不到。
   * @param caller_known 呼叫者有配對身分。沒有的（relay 代打、只憑共用 PSK）不能接手：換上去的擁有者會是空的
   */
  constexpr resume_e resume_action(bool no_owner, bool same_caller, bool caller_admin, bool takeover_requested, bool caller_known) {
    if (no_owner || same_caller) {
      return resume_e::allow;
    }
    if (takeover_requested && caller_known) {
      return resume_e::take_over;
    }
    return caller_admin ? resume_e::allow : resume_e::deny;
  }
}  // namespace proc
