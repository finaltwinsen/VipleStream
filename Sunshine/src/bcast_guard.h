/**
 * @file src/bcast_guard.h
 * @brief §BCAST-GUARD（2026-12-06）：影像廣播執行緒不要被本機出口反壓卡住。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log，時間由呼叫端傳入。
 * 單元測試直接 include（tests/unit/test_bcast_guard.cpp）。
 *
 * 背景（P18，AV1 限速 0.1 Mbps 約 6 秒後凍結 141 秒）：平面多連線場次在限速時 PONG 卡住，hub 不 active，
 * 影像執行緒退回原本的單一 socket（阻塞、SO_SNDBUF 1 MB、沒有期限），1 MB 以 0.1 Mbps 排空要上百秒，
 * 這段期間 hub 早就恢復也用不到，碼率控制也看不到執行緒卡住。這裡放三件事的規則：
 *   1. links_hold_t：平面多連線場次多連線曾經可用時，短暫不可用就丟幀（不退回阻塞的單一路徑），
 *      超過寬限期才退回；恢復時要關鍵幀。寬限期看 client 的 PING 是否還進得來（進得來＝反壓，10 s；進不來＝真的斷，1 s）。
 *   2. stall_log_t：單次送出超過 k_stall 的彙總與限頻（[VIPLE-BCAST-STALL]）。
 *   3. keyframe_gate_t：丟過幀（或送出卡過）之後，下一個真的送出去的非 IDR 幀要一次關鍵幀，限頻。
 *   4. ctrl_loss_grace_t（§CTRL-PING-GRACE）：控制連線逾時時，client 的 PING 還在進來就保留場次一段有上限的時間。
 *   5. vr_cut_recovery_t（§VR-SEND-DEADLINE）：VR 場次的幀在單一路徑上到期限被截斷之後，恢復由誰要、什麼時候要。
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace bcast_guard {

  using steady = std::chrono::steady_clock;

  // ── 常數（全部寫死，沒有設定項）────────────────────────────────────────────
  /// 單次送出（一批，最多 64 個封包）超過這麼久＝本機送不出去。正常的阻塞送出是微秒級；
  /// 100 ms 遠高於任何正常的排程抖動，又比 client 的凍結判定短
  constexpr std::chrono::milliseconds k_stall {100};
  /// [VIPLE-BCAST-STALL] 兩行之間至少隔這麼久（中間的次數與最長值併進下一行）
  constexpr std::chrono::milliseconds k_stall_log_interval {5000};
  /// 多連線曾經可用、現在不可用、但 client 的 PING 還在進來時，丟幀而不退回單一路徑的寬限期。hub 的存活判定是
  /// 2 s 內收過 CONFIRMED，本機出口被掐住時 PONG 會晚到好幾秒；10 秒蓋得住常見的短暫反壓，又不會讓
  /// 「連線的下行真的斷了、只剩單一路徑通」的極端情況一直黑畫面
  constexpr std::chrono::milliseconds k_links_grace {10000};
  /// 同上，但 client 的 PING 也都沒進來（client→server 全斷、client 換了網卡或已經離開）。這不是本機出口反壓
  /// （反壓只擋送出，收 PING 不受影響），單一路徑不會因此卡住，照以前儘快退回；只留一點緩衝吸收 PING 的抖動
  constexpr std::chrono::milliseconds k_links_grace_silent {1000};
  /// 「PING 還在進來」的判定窗（client 每 250 ms 送一個）
  constexpr int k_ping_recent_ms = 1000;
  /// §CTRL-PING-GRACE（2026-12-06）：控制連線（ENet）斷線或 ping 逾時時，多連線不可用、但 client 的 PING 還在進來
  /// （本機出口被掐住：PONG 與 ENet 的 ACK 都卡在出口，client 其實還在）→ 保留場次等 client 重連控制連線，
  /// 從第一次因此延後算起最長這麼久。2.0.441 實測 0.1 Mbps 約 10 秒：host 的 ENet 5.5 秒就逾時、直接結束場次
  constexpr std::chrono::milliseconds k_ctrl_ping_grace {20000};
  /// 靠 PING 延後時每次延多久（短：PING 一停就要在 1～2 秒內收尾）
  constexpr std::chrono::milliseconds k_ctrl_ping_grace_step {1000};
  /// 兩次「恢復關鍵幀」之間至少隔這麼久：送出一直卡卡停停時不要每幀都要 IDR
  constexpr std::chrono::milliseconds k_keyframe_min_gap {1000};
  /// 送出卡過之後，取出時已經超過這麼久的幀直接丟（client 早就放棄它了，送出去只是拖慢恢復）
  constexpr std::chrono::milliseconds k_max_frame_age {300};
  /// 只在卡住結束後這段時間內做上面的年齡檢查：平常不看年齡，避免擷取時戳的換算偏差把正常的幀全丟掉
  constexpr std::chrono::milliseconds k_stale_window {1000};
  /// §VR-SEND-DEADLINE：截斷之後第一張送得出去的幀起，等 client 自己要求恢復等這麼久，等不到主機才要一張 IDR。
  /// client 要等那一張幀到了才看得出前面少了東西，而它前面還排著送出緩衝裡最多 1 MB 的舊資料（10 Mbps 時約 0.8 秒）
  constexpr std::chrono::milliseconds k_vr_recovery_wait {1000};
  /// §CTRL-BYE：client 主動結束串流時隨 ENet disconnect 帶來的識別值（"VPLQ"）；
  /// 須與 moonlight-common-c Limelight-internal.h 的 VIPLE_ENET_BYE_USER 一致
  constexpr uint32_t k_enet_bye_user = 0x56504C51u;
  /// §CTRL-BYE：ENet 控制連線不可用時，client 改走 QUIC 控制備援或多連線送出的正常離開訊息型別；
  /// payload 為 little-endian 的 uint32_t k_enet_bye_user。須與 moonlight-common-c Limelight-internal.h 的 VIPLE_CTRL_BYE_PTYPE 一致
  constexpr uint16_t VIPLE_CTRL_BYE_PTYPE = 0x5513u;

  enum class route_e {
    links,  ///< 走多連線
    legacy,  ///< 走原本的單一路徑
    drop  ///< 這一幀不送
  };

  /// links_hold_t::step 的結果
  struct hold_step_t {
    route_e route = route_e::legacy;
    bool hold_start = false;  ///< 這一幀開始一段「多連線不可用、丟幀」的期間
    bool fallback_start = false;  ///< 這一幀超過寬限期，開始退回單一路徑
    bool hold_end = false;  ///< 多連線這一幀恢復可用，結束上一段期間
    long long inactive_ms = 0;  ///< hold_end 時：這一段不可用多久
    uint32_t dropped = 0;  ///< hold_end 時：這一段丟了幾幀
    bool want_keyframe = false;  ///< hold_end 時：這一段有丟幀或走過單一路徑，恢復後要關鍵幀
  };

  /**
   * @brief 平面多連線場次的路由決定。影像執行緒每幀呼叫一次；不是執行緒安全的。
   * 多連線從來沒有可用過（LINK_HELLO 之前、client 的 PING 還沒確認）→ 照舊走單一路徑，行為和以前相同。
   * 寬限期每幀依當下的 pings_arriving 重新選：丟幀途中 PING 也停了，超過 k_links_grace_silent 的那一幀就退回。
   */
  class links_hold_t {
  public:
    /// @param pings_arriving 多連線不可用時，client 的 PING 是否還在進來（hub_t::any_ping_within(k_ping_recent_ms)）。
    ///        還在進來＝PONG 送不出去或遲到（本機出口反壓的樣子）→ 寬限 k_links_grace；也沒進來 → k_links_grace_silent
    hold_step_t step(bool links_active, bool pings_arriving, steady::time_point now) {
      hold_step_t out;
      if (links_active) {
        out.route = route_e::links;
        if (inactive_) {
          out.hold_end = true;
          out.inactive_ms = now > since_ ? std::chrono::duration_cast<std::chrono::milliseconds>(now - since_).count() : 0;
          out.dropped = dropped_;
          out.want_keyframe = dropped_ > 0 || fell_back_;
        }
        seen_ = true;
        inactive_ = false;
        dropped_ = 0;
        fell_back_ = false;
        fallback_logged_ = false;
        return out;
      }
      if (!seen_) {
        out.route = route_e::legacy;
        return out;
      }
      if (!inactive_) {
        inactive_ = true;
        since_ = now;
        out.hold_start = true;
      }
      // 時間倒退：當成剛開始（留在丟幀，不會因此提早退回）
      const auto elapsed = now > since_ ? now - since_ : steady::duration::zero();
      if (elapsed < (pings_arriving ? k_links_grace : k_links_grace_silent)) {
        out.route = route_e::drop;
        if (dropped_ < UINT32_MAX) {
          ++dropped_;
        }
        return out;
      }
      out.route = route_e::legacy;
      fell_back_ = true;
      if (!fallback_logged_) {
        fallback_logged_ = true;
        out.fallback_start = true;
      }
      return out;
    }

    /// 單一路徑的送出卡住了：多連線仍不可用時，從現在起重新給一段寬限期（再丟幀，不要繼續塞那個 socket）
    void restart_grace(steady::time_point now) {
      if (inactive_) {
        since_ = now;
        fallback_logged_ = false;
      }
    }

    bool seen() const {
      return seen_;
    }

    bool holding() const {
      return inactive_;
    }

  private:
    bool seen_ = false;
    bool inactive_ = false;
    bool fell_back_ = false;
    bool fallback_logged_ = false;
    steady::time_point since_ {};
    uint32_t dropped_ = 0;
  };

  /// stall_log_t::note 的結果（要印時才有意義）
  struct stall_report_t {
    bool log = false;  ///< 這次要印一行
    uint32_t count = 0;  ///< 上一行之後（含這次）卡住幾次
    long long max_ms = 0;  ///< 其中最長的一次
  };

  /// 送出卡住的彙總與限頻。影像執行緒用；不是執行緒安全的
  class stall_log_t {
  public:
    /// @param stall_ms 這次送出花了多久（呼叫端只在 ≥ k_stall 時呼叫）
    stall_report_t note(long long stall_ms, steady::time_point now) {
      if (count_ < UINT32_MAX) {
        ++count_;
      }
      if (stall_ms > max_ms_) {
        max_ms_ = stall_ms;
      }
      return emit_if_due_(now);
    }

    /// 沒卡住的幀送完時呼叫：還有沒印出的累計（上一行之後又卡過）而且限頻窗到了 → 印一行收尾。
    /// 原本累計只在下一次卡住時才印，最後一段卡住（含到期限截斷的幀數）後就沒有任何一行記到
    stall_report_t flush(steady::time_point now) {
      if (count_ == 0) {
        return {};
      }
      return emit_if_due_(now);
    }

    /// 有沒有還沒印出的累計
    bool pending() const {
      return count_ > 0;
    }

  private:
    stall_report_t emit_if_due_(steady::time_point now) {
      stall_report_t out;
      const bool due = !logged_ || now < last_log_ || now - last_log_ >= k_stall_log_interval;
      if (!due) {
        return out;
      }
      out.log = true;
      out.count = count_;
      out.max_ms = max_ms_;
      logged_ = true;
      last_log_ = now;
      count_ = 0;
      max_ms_ = 0;
      return out;
    }

    bool logged_ = false;
    steady::time_point last_log_ {};
    uint32_t count_ = 0;
    long long max_ms_ = 0;
  };

  /// ctrl_loss_grace_t::step 的結果
  enum class ctrl_keep_e {
    stop,  ///< 不保留（照原本的行為結束場次）
    links,  ///< 多連線還活著：原本的 §VR-LINK-GRACE（不設上限）
    pings,  ///< 多連線不可用、client 的 PING 還在進來：保留，總長有上限 k_ctrl_ping_grace
  };

  /**
   * @brief §CTRL-PING-GRACE：控制連線斷線或 ping 逾時時要不要保留場次。控制執行緒用；不是執行緒安全的。
   * 多連線活著＝原本的規則（不設上限，順便把 PING 寬限的起點清掉）。只有 PING 在進來＝從第一次算起最長 k_ctrl_ping_grace。
   * 兩者都不成立＝stop。控制連線收到任何東西（client 重連成功或 ENet 恢復）時呼叫 reset()。
   */
  class ctrl_loss_grace_t {
  public:
    ctrl_keep_e step(bool links_alive, bool pings_arriving, steady::time_point now) {
      if (links_alive) {
        started_ = false;
        return ctrl_keep_e::links;
      }
      if (!pings_arriving) {
        return ctrl_keep_e::stop;
      }
      if (!started_) {
        started_ = true;
        since_ = now;
      }
      // 時間倒退：當成剛開始
      if (now > since_ && now - since_ >= k_ctrl_ping_grace) {
        return ctrl_keep_e::stop;
      }
      return ctrl_keep_e::pings;
    }

    void reset() {
      started_ = false;
    }

    bool started() const {
      return started_;
    }

    /// 這一段靠 PING 撐了多久（started() 為 false 時是 0）
    long long elapsed_ms(steady::time_point now) const {
      return started_ && now > since_ ? std::chrono::duration_cast<std::chrono::milliseconds>(now - since_).count() : 0;
    }

  private:
    bool started_ = false;
    steady::time_point since_ {};
  };

  /// 一次送出算不算卡住
  inline bool is_stall(steady::duration took) {
    return took >= k_stall;
  }

  /// §CTRL-BYE：ENet disconnect 事件的 data 是否為 client 主動結束串流
  inline bool is_client_bye(uint32_t data) {
    return data == k_enet_bye_user;
  }

  /// §CTRL-BYE：從替代控制通道（QUIC 控制備援或多連線）收到的 VIPLE_CTRL_BYE_PTYPE 是否有效。
  /// 僅接受已通過加密與認證的場次／通道，且 payload 前 4 位元組（little-endian）須為 k_enet_bye_user。
  inline bool is_client_bye_msg(bool encrypted_and_auth, const void *payload, std::size_t len) {
    if (!encrypted_and_auth || payload == nullptr || len < sizeof(uint32_t)) {
      return false;
    }
    const auto *b = static_cast<const uint8_t *>(payload);
    const uint32_t reason =
      static_cast<uint32_t>(b[0]) |
      (static_cast<uint32_t>(b[1]) << 8) |
      (static_cast<uint32_t>(b[2]) << 16) |
      (static_cast<uint32_t>(b[3]) << 24);
    return is_client_bye(reason);
  }

  /// 這一幀在 stale 視窗內、而且年齡超過上限 → 丟。stale_until 是「最近一次卡住結束 + k_stale_window」；沒有卡過就傳預設值
  inline bool drop_stale_frame(steady::time_point frame_ts, steady::time_point now, steady::time_point stale_until) {
    if (stale_until == steady::time_point {} || now >= stale_until) {
      return false;
    }
    return now > frame_ts && now - frame_ts > k_max_frame_age;
  }

  /// 這次卡住開始新的一段丟幀（上一段的視窗已經過了、或從沒卡過）→ 呼叫端重新起算「這段第一幀」的 log。
  /// 卡卡停停時（限速中每幀都卡到期限）每次卡住都會在視窗內延長它，算同一段，不要每次都重新印
  inline bool stale_episode_starts(steady::time_point now, steady::time_point stale_until) {
    return stale_until == steady::time_point {} || now >= stale_until;
  }

  /**
   * @brief 丟過幀之後的關鍵幀要求。影像執行緒用；不是執行緒安全的。
   * mark() 記下「client 少了東西」；之後第一個順利送出的幀：本身是 IDR 就不必再要，否則要一次（距上次至少 k_keyframe_min_gap，
   * 不到就留著、下一個順利送出的幀再看）。
   */
  class keyframe_gate_t {
  public:
    void mark() {
      pending_ = true;
    }

    bool pending() const {
      return pending_;
    }

    /// @return true＝呼叫端現在要 raise IDR
    bool on_frame_sent(bool is_idr, steady::time_point now) {
      if (!pending_) {
        return false;
      }
      if (is_idr) {
        pending_ = false;
        return false;
      }
      if (raised_ && now >= last_raise_ && now - last_raise_ < k_keyframe_min_gap) {
        return false;
      }
      pending_ = false;
      raised_ = true;
      last_raise_ = now;
      return true;
    }

  private:
    bool pending_ = false;
    bool raised_ = false;
    steady::time_point last_raise_ {};
  };

  /**
   * @brief §VR-SEND-DEADLINE（R022）：VR 的幀在單一路徑上被截斷之後的關鍵幀規則。影像執行緒用；不是執行緒安全的。
   *
   * 對 client 來說，截斷的幀就是一張掉了尾巴的幀，和網路掉包一樣：下一張幀一到，depacketizer 就回報 LOSS（或要 RFI／IDR），
   * 主機照既有的規則開恢復波、作廢參考或送 IDR（vr_session.h 的 on_loss、video.cpp 的冷卻）。所以主要靠 client，
   * 主機不像 2D 那樣搶先要：
   *   - 搶先開的恢復波幫不上忙。REFRESH_START 走控制連線，影像還排在送出緩衝裡；它先到的話 client 還不知道掉了東西，
   *     會當成過期丟掉，之後再回報時那一波可能已經過去了，反而多等一輪；
   *   - 出口還塞著就要 IDR，IDR 自己也會被截斷。
   * 主機只保底：截斷之後第一張送得出去的幀起 k_vr_recovery_wait 內，client 一次恢復都沒有要過（回報掉了、或 client 沒發現），
   * 就要一張 IDR——client 收到 IDR 就算恢復，不需要 REFRESH_START。畫面最多壞這麼久，不會壞到 client 自己發現為止。
   */
  class vr_cut_recovery_t {
  public:
    /// 一張幀到期限、剩下的沒送
    void note_cut(steady::time_point now) {
      pending_ = true;
      sending_ = false;
      cut_at_ = now;
    }

    /**
     * @brief 一張幀完整送出（中間沒有卡住）之後呼叫。
     * @param is_idr 這張是 IDR
     * @param client_asked_at client 最近一次要求恢復（LOSS、RFI、IDR）的時刻；沒有過就傳預設值
     * @return true＝呼叫端現在要 raise IDR
     */
    bool on_frame_sent(bool is_idr, steady::time_point client_asked_at, steady::time_point now) {
      if (!pending_) {
        return false;
      }
      // client 在截斷之後要過恢復：那次恢復一定編在截斷的幀之後，涵蓋得到
      if (is_idr || (client_asked_at != steady::time_point {} && client_asked_at >= cut_at_)) {
        pending_ = false;
        return false;
      }
      if (!sending_ || now < sending_since_) {  // 時間倒退：重新起算
        sending_ = true;
        sending_since_ = now;
        return false;
      }
      if (now - sending_since_ < k_vr_recovery_wait) {
        return false;
      }
      pending_ = false;
      return true;
    }

    bool pending() const {
      return pending_;
    }

  private:
    bool pending_ = false;
    bool sending_ = false;  ///< 截斷之後已經有幀送得出去
    steady::time_point cut_at_ {};
    steady::time_point sending_since_ {};
  };

}  // namespace bcast_guard
