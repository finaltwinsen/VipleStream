/**
 * @file src/abr_congestion.h
 * @brief §P2 壅塞感知 ABR（2D／桌面 session，第 1 期）：壅塞等級、分級降幅、緊急降碼冷卻、塞車點記憶，
 *        以及給編碼迴圈 IDR 閘門的間隔提示。
 *
 * 純邏輯：沒有 I/O、沒有 log、時間由呼叫端傳入，可以單元測試（tests/unit/test_abr_congestion.cpp）。
 * VR session 完全不用這個檔（VR 有自己的控制器、intra refresh 與 300 ms 冷卻）。
 *
 * 執行緒：
 *   congestion_t ── 放在 session_t::video，所有成員函式都要握 video.abrMutex 才能呼叫
 *                   （ENet control 執行緒與 picoquic IO 執行緒都會進來）。
 *   idr_gap_hint ── 行程內唯一的 atomic。寫：握 abrMutex 的 ABR 那一側（run_abr_aimd、abr_on_idr_request）；
 *                   讀：編碼執行緒（video.cpp 的 IDR 閘門）。值與寫入時刻包在同一個 64 位元裡，讀寫各一次、不會撕裂。
 *                   只有一份，所以只在「行程內只有一場 session」時有效：同時超過一場時寫入端一律寫 0
 *                   （idr_hint_for_publish；stream.cpp 的 abr_publish_idr_hint 用 running_sessions 判斷），每一場的閘門
 *                   都回到原本的規則，不會把一場的間隔套到另一場。提示 2 秒沒有更新就失效，
 *                   所以上一個 session 留下的值、ABR 停擺、沒有 RTT 樣本時，閘門也自動回到原本的規則。
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>

namespace abr_cong {

  using steady = std::chrono::steady_clock;

  // ── 常數（全部寫死，沒有設定項）────────────────────────────────────────────
  /// L3 進入：RTT 高出基線 max(500 ms, 8 × 抖動)，持續 2 輪且至少 k_deep_sustain
  constexpr int k_deep_enter_excess_ms = 500;
  constexpr double k_deep_jitter_mult = 8.0;
  /// 審查 11-20 第三輪 C01：8 × 抖動那一項的上限。抖動再大的路徑，高出基線 1 秒也已經是佇列滿出來
  constexpr double k_deep_jitter_cap_ms = 1000.0;
  /// 審查 11-20 第三輪 C01：L3 門檻用的「平常抖動」要往上調，必須先連續乾淨這麼久（＝延遲趨勢估計器的歷史視窗
  /// k_trend_history_window，10 秒）——視窗裡還有上一次壅塞的樣本時 p90−p10 就是那次壅塞的膨脹量，不是路徑的抖動。
  /// 往下調、以及還沒有任何值時的第一筆，不必等。審查 11-20 第四輪：往上調時採用的是最近這麼久之內乾淨輪抖動的
  /// 最小值（不是這一輪的值），壅塞剛開始、還沒判成 L1 的那幾輪就推不高它
  constexpr std::chrono::milliseconds k_calm_jitter_settle {10000};
  /// 審查 11-20 第四輪：第一筆平常抖動要等延遲趨勢視窗有這麼多個樣本才採用（＝abr_delay_trend.h 的
  /// k_trend_min_samples_base；樣本少於它時估計器的抖動是 max−min，開場只有 1～2 筆時接近 0）。cong_in_t 沒有樣本數，
  /// 以「間隔至少 k_calm_jitter_warmup_gap 的有樣本輪」計數（ENet ping 約 500 ms 一次，ABR 約 500 ms 一輪）。
  /// 數滿之前乾淨輪的值只是暫定（跟著估計器走、不鎖住），數滿那一輪才定下來
  constexpr int k_calm_jitter_warmup_rounds = 5;
  constexpr std::chrono::milliseconds k_calm_jitter_warmup_gap {450};
  /// 審查 11-20 第三輪 C03：「排空中」要持續有進展——每 3 秒 RTT 要比上一個檢查點再低一成，停在平台上就不算排空
  constexpr std::chrono::milliseconds k_drain_checkpoint {3000};
  /// L3 退出：RTT 高出基線不到 300 ms，持續 2 輪且至少 k_deep_sustain（500 與 300 之間是遲滯帶）
  constexpr int k_deep_exit_excess_ms = 300;
  /// ABR 大約 500 ms 一輪；其他入口（FEC status、loss stats）可能插進來，所以除了輪數也看時間
  constexpr std::chrono::milliseconds k_deep_sustain {450};
  /// L1／L2 往下掉要先連續這麼久都在較低的等級（往上升立刻生效）
  constexpr std::chrono::milliseconds k_level_exit_hold {1000};
  /// 延遲降碼（趨勢 ×0.85、4 倍且多 200 ms ×0.70）兩刀之間的最短間隔
  constexpr std::chrono::milliseconds k_cut_cooldown {2000};
  /// 緊急降碼（×0.50）兩刀之間的最短間隔
  constexpr std::chrono::milliseconds k_emergency_cooldown {3000};
  constexpr int k_cut_trend_pct = 85;
  /// §ABR-TREND-FLOOR（2026-11-26）：趨勢過載要真的降碼，RTT 還得已經高出基線至少這麼多（或平常抖動，取大者）；
  /// 不到就只暫停回升（L1）。11-25 使用者 log：區網 base 1 ms、RTT 1→6 ms（抖動 5 ms）時趨勢判過載，2D 場連砍兩刀
  /// （8308→7062 kbps）。6 ms＝延遲趨勢門檻 γ 的地板（abr_delay_trend.h），趨勢預估 2 秒後膨脹超過它、實際膨脹量也已經
  /// 到它才算佇列真的在長
  constexpr double k_trend_cut_min_excess_ms = 6.0;
  constexpr int k_cut_severe_pct = 70;
  constexpr int k_cut_emergency_pct = 50;
  /// 塞車點：記下後 5 秒內的後續刀不覆寫；30 秒沒有再到 L2 以上就清掉；快回升只能到它的 9 成
  constexpr std::chrono::milliseconds k_point_keep {5000};
  constexpr std::chrono::milliseconds k_point_ttl {30000};
  constexpr int k_point_cap_pct = 90;
  /// IDR 間隔提示：L1 不提示、L2 是 1500 ms（＝原本的冷卻），L3 是 clamp(1.5 × RTT + 500, 1500, 6000)。
  /// L1（暫停回升）的條件很容易成立——Wi-Fi 一陣丟包時 RTT 常常短暫高出基線一倍——那種時候正是 §IDR-FAST
  /// 要快速補送的場合，所以 L1 不改 IDR 的間隔，也不觸發緊急降碼。
  constexpr int k_idr_gap_base_ms = 1500;
  constexpr int k_idr_gap_max_ms = 6000;
  /// IDR 的長間隔（提示）與「IDR 請求觸發的緊急降碼」只在 RTT 本身夠長時才用：RTT 到 150 ms 開、回到 100 ms 以下關
  /// （遲滯）。RTT 比這個短時，§IDR-FAST 的 250 ms 間隔本來就比一個來回加排隊長，上一張 IDR 到不了的話 250 ms 後
  /// 的請求就是新的一次丟失，不是同一次凍結的重複請求——照 §IDR-FAST 快速補送才對。看的是量到的 RTT，不分路徑種類。
  constexpr uint32_t k_idr_slow_enter_rtt_ms = 150;
  constexpr uint32_t k_idr_slow_exit_rtt_ms = 100;
  /// RTT 樣本超過這麼久沒有更新就當成沒有樣本（ENet 的 ping 是 reliable 封包，丟包時會被重傳延後，所以不能太短）
  constexpr std::chrono::milliseconds k_rtt_fresh {3000};
  /// 審查 11-20 第二輪（D1／D3）：超過 k_rtt_fresh、但還在「ping 被 ENet 重傳擋住」可能的範圍內時，壅塞狀態維持原樣
  /// （不歸零、也不依凍結的值做任何新動作）。範圍＝max(3 秒, min(4 × RTT, 4 秒) + 1 秒)：
  /// client 的 ENet 重傳逾時是 RTT + min(RTT, 4 × 變異)、上限 timeoutMaximum/5＝2 秒（Windows 至少 15 ms；protocol.c；enet_peer_timeout
  /// 10000），所以同一個 ping 連丟兩次最多擋 min(4 × RTT, 4 秒)，再加 ping 間隔與上行排隊的餘量 1 秒。
  /// RTT 500 ms 以下時範圍就是 3 秒（＝沒有維持段，行為與以前相同）；最長 5 秒，遠短於 ENet 的斷線逾時（10 秒）。
  constexpr uint32_t k_rtt_hold_rto_cap_ms = 2000;
  constexpr uint32_t k_rtt_hold_slack_ms = 1000;
  inline std::chrono::milliseconds rtt_hold_window(uint32_t last_rtt_ms) {
    const uint64_t two_rto = std::min<uint64_t>((uint64_t) last_rtt_ms * 4, (uint64_t) k_rtt_hold_rto_cap_ms * 2);
    const auto w = std::chrono::milliseconds {(int64_t) (two_rto + k_rtt_hold_slack_ms)};
    return std::max(w, k_rtt_fresh);
  }
  /// 提示寫入後超過這麼久沒有更新就當成沒有提示
  constexpr int64_t k_idr_hint_ttl_us = 2'000'000;
  /// IDR 請求觸發緊急降碼時，等級必須是這麼久以內算出來的
  constexpr std::chrono::milliseconds k_level_fresh {2000};

  enum class level_e : int {
    clean = 0,  ///< L0：沒有壅塞跡象（或沒有 RTT 樣本）
    hold = 1,  ///< L1：暫停回升
    cut = 2,  ///< L2：延遲降碼的條件成立
    deep = 3  ///< L3：深度壅塞
  };

  enum class action_e {
    none,
    cut_trend,  ///< 延遲趨勢過載：×0.85
    cut_severe,  ///< RTT ≥ 4 倍基線且多 200 ms 連 2 輪：×0.70
    cut_emergency  ///< 深度壅塞，或壅塞中收到 IDR 請求：×0.50
  };

  constexpr int action_pct(action_e a) {
    switch (a) {
      case action_e::cut_trend:
        return k_cut_trend_pct;
      case action_e::cut_severe:
        return k_cut_severe_pct;
      case action_e::cut_emergency:
        return k_cut_emergency_pct;
      case action_e::none:
        break;
    }
    return 100;
  }

  constexpr const char *action_name(action_e a) {
    switch (a) {
      case action_e::cut_trend:
        return "cut-trend";
      case action_e::cut_severe:
        return "cut-severe";
      case action_e::cut_emergency:
        return "emergency-cut";
      case action_e::none:
        break;
    }
    return "none";
  }

  /// L3 的進入門檻（ms）：max(500, min(8 × 抖動, 1000))。抖動要用壅塞前的值（congestion_t 的 calm_jitter_ms_）
  inline double deep_enter_threshold_ms(double jitter_ms) {
    const double mult = std::min(k_deep_jitter_mult * std::max(0.0, jitter_ms), k_deep_jitter_cap_ms);
    return std::max((double) k_deep_enter_excess_ms, mult);
  }

  /// 這個等級要給 IDR 閘門的最短間隔（ms）；0＝不提示（照原本的規則）。
  /// congestion_t::idr_gap_hint() 另外要求 RTT 夠長（k_idr_slow_*）才會用到這個值
  inline int idr_gap_hint_ms(level_e level, uint32_t rtt_ms) {
    switch (level) {
      case level_e::clean:
      case level_e::hold:
        return 0;
      case level_e::cut:
        return k_idr_gap_base_ms;
      case level_e::deep:
        {
          // 請求上行約 RTT/2、IDR 下行約 RTT/2 再加排隊：上一張還沒到之前的重複請求都屬於同一次凍結
          const int64_t gap = (int64_t) rtt_ms * 3 / 2 + 500;
          return (int) std::clamp<int64_t>(gap, k_idr_gap_base_ms, k_idr_gap_max_ms);
        }
    }
    return 0;
  }

  /**
   * @brief IDR 閘門這一刻的最短間隔（ms）。純函式，video.cpp 的編碼迴圈用。
   * @param calm §IDR-FAST 的「平常」狀態（最近 10 秒送出的 IDR 不到 3 張）。VR 恆為 false。
   * @param cooldown_ms 這個 session 的冷卻（桌面 1500、VR 300）。
   * @param fast_ms §IDR-FAST 的快速間隔（250）。
   * @param hint_ms 壅塞提示；0＝沒有。VR 一律傳 0。
   * @param burst_ms 丟包連發（不是平常）時的間隔，idr_burst_gap_ms() 算的；0＝用冷卻。
   * 有提示時不走快速間隔，間隔＝提示值（不短於冷卻、不長於 6 秒）。
   */
  constexpr int idr_gate_gap_ms(bool calm, int cooldown_ms, int fast_ms, int hint_ms, int burst_ms = 0) {
    if (hint_ms > 0) {
      const int capped = hint_ms > k_idr_gap_max_ms ? k_idr_gap_max_ms : hint_ms;
      return capped > cooldown_ms ? capped : cooldown_ms;
    }
    if (calm) {
      return fast_ms;
    }
    return burst_ms > 0 && burst_ms < cooldown_ms ? burst_ms : cooldown_ms;
  }

  /**
   * @brief §IDR-BURST：丟包連發時兩張 IDR 之間最少隔多久（ms）。
   * 冷卻要擋的是「大張的 IDR 一張接一張，塞住已經很擠的線路」。原本不管大小一律 1500 ms：兩條線路、主路每 5 秒斷
   * 0.2 秒時，補送的那張 13 KB、送完只要 20 ms，下一次請求卻等了 1.4 秒，畫面整段停住。
   * 改成 IDR 的流量不超過目前碼率的 1/4：間隔＝一張的位元數 ÷ (碼率 ÷ 4)，夾在 fast_ms 與 cooldown_ms 之間。
   * 不知道大小或碼率時照舊用冷卻。
   */
  constexpr int idr_burst_gap_ms(uint64_t last_idr_bytes, int bitrate_kbps, int fast_ms, int cooldown_ms) {
    if (last_idr_bytes == 0 || bitrate_kbps <= 0) {
      return cooldown_ms;
    }
    const uint64_t ms = last_idr_bytes * 8 * 4 / (uint64_t) bitrate_kbps;  // 位元 ÷ kbps ＝ ms
    if (ms >= (uint64_t) cooldown_ms) {
      return cooldown_ms;
    }
    return (int) ms > fast_ms ? (int) ms : fast_ms;
  }

  /**
   * @brief 實際要發布的提示：行程內同時超過一場 session 時一律 0（提示只有一份，不能把一場的間隔套到另一場）。
   * 寫 0 會立刻清掉另一場留下的值，所以第二場加入後最慢一輪 ABR（約 500 ms）內兩場都回到原本的規則。
   */
  constexpr int idr_hint_for_publish(int hint_ms, unsigned running_sessions) {
    return running_sessions > 1 ? 0 : hint_ms;
  }

  /**
   * @brief host 自己發了一張不經閘門的 IDR（RFI 做不到退回 IDR）時，延後中的 client 請求要不要取消。
   * 有壅塞提示時取消：那一張就是完整的恢復點，再補一張只是往塞住的佇列多排一張大幀；它丟了的話 client 會再要。
   * 沒有提示（平常的 250 ms 快速路徑）時不取消，行為與以前相同——寧可多一張也不要回到 1 秒凍結。
   */
  constexpr bool host_idr_cancels_deferred(int hint_ms) {
    return hint_ms > 0;
  }

  /// RTT 樣本還算不算新（沒有樣本、時刻不合理、超過 k_rtt_fresh 沒更新都回 false）
  inline bool rtt_sample_fresh(bool sampled, steady::time_point sampled_at, steady::time_point now) {
    return sampled && now >= sampled_at && now - sampled_at <= k_rtt_fresh;
  }

  /// 樣本已經不新（超過 k_rtt_fresh），但還在 rtt_hold_window(last_rtt_ms) 內：壅塞狀態維持原樣（cong_in_t::held）
  inline bool rtt_sample_held(bool sampled, steady::time_point sampled_at, steady::time_point now, uint32_t last_rtt_ms) {
    return sampled && now >= sampled_at && now - sampled_at > k_rtt_fresh && now - sampled_at <= rtt_hold_window(last_rtt_ms);
  }

  /// §ABR-TAKEOVER-HOLD：控制連線被同一個 client 換路接手，舊的 RTT 樣本作廢，但壅塞沒有結束（只是換了一條控制路徑）。
  /// 作廢後、新連線還沒有第一筆樣本之前，等級要沿用 held。時間從作廢那一刻起算——樣本是被拿掉的，不是還在等一支遲到的 ping，
  /// 所以不像 rtt_sample_held 要先過 k_rtt_fresh。最長 rtt_hold_window(作廢前的 RTT)：逾時仍沒有樣本就照 NO-SAMPLE 歸零，
  /// 避免連線真的沒了還一直撐著舊等級。now < forgot_at 是時刻不合理（呼叫端的 now 比作廢還早），不當成維持。
  inline bool rtt_takeover_held(bool forgot, steady::time_point forgot_at, steady::time_point now, uint32_t last_rtt_ms) {
    return forgot && now >= forgot_at && now - forgot_at <= rtt_hold_window(last_rtt_ms);
  }

  /// 丟包分支與壅塞建議同一輪都要降碼時怎麼合併（stream.cpp 的 run_abr_aimd 用）
  struct loss_merge_t {
    int target = 0;  ///< 合併後的目標（還沒夾下限）
    bool cong_wins = false;  ///< 壅塞建議降得比較多
    bool commit = false;  ///< 要不要呼叫 commit_cut 記帳
  };

  /**
   * @param loss_target 丟包分支算出來的目標；cong_target＝壅塞建議的目標；applied＝已套用的碼率；floor＝下限。
   * 目標取兩者較小的。記帳：壅塞建議降得多時照舊一定記（已在下限由 commit_cut 自己擋塞車點）；丟包降得一樣多或
   * 更多時，只要這一輪真的有降（夾過下限後低於已套用值）也要記——否則冷卻與塞車點都沒有起算，下一輪又砍一次、
   * 回升時直接衝回剛才塞住的碼率。
   */
  constexpr loss_merge_t merge_loss_cut(int loss_target, int cong_target, int applied, int floor) {
    loss_merge_t m;
    m.cong_wins = cong_target < loss_target;
    m.target = m.cong_wins ? cong_target : loss_target;
    const int after = m.target > floor ? m.target : floor;
    m.commit = m.cong_wins || after < applied;
    return m;
  }

  /// 2D 的隨機掉包（延遲沒有上升、host 也沒有自己丟）要多重才降碼：每秒超過這麼多個，而且至少占送出封包的這個比例
  constexpr int k_desk_random_loss_per_sec = 30;
  constexpr int k_desk_random_loss_pct = 1;
  /// 這段時間估出來的封包數少於這麼多時比例沒有意義，只看每秒幾個
  constexpr int k_desk_random_min_expected = 200;

  /**
   * §REVIEW-1224 P5-1：每秒幾個是照 20 Mbps 左右定的；100 Mbps 每秒約 9000 個封包，0.35% 就超過 30 個，會一路降到
   * 每秒剛好 30 個的碼率。client 的丟包回報以前常在送出前就被 ENet 丟掉，所以不明顯；現在每一則都會到，要再看比例。
   * @param expected_pkts 這段時間照已套用的碼率大約送出的影像封包數（不含 FEC）；估不出來傳 0
   */
  constexpr bool desk_random_loss_heavy(int loss, long long elapsed_ms, int expected_pkts) {
    const long long ms = elapsed_ms > 1 ? elapsed_ms : 1;
    if ((long long) loss * 1000 <= k_desk_random_loss_per_sec * ms) {
      return false;
    }
    return expected_pkts < k_desk_random_min_expected ||
           (long long) loss * 100 >= (long long) expected_pkts * k_desk_random_loss_pct;
  }

  /**
   * §REVIEW-1224 P5-1：不到 1% 的隨機掉包（FEC 與 RFI 處理得掉）不可以擋住回升。client 的丟包回報現在每一則都會到，
   * 有任何掉包就把「連續幾輪零丟包」歸零的話，線路有零星掉包時降過一次就回不到上限。封包數估不出來時當成不輕微，照舊。
   */
  constexpr bool desk_random_loss_light(int loss, int expected_pkts) {
    return expected_pkts >= k_desk_random_min_expected && (long long) loss * 100 < (long long) expected_pkts * k_desk_random_loss_pct;
  }

  /**
   * §ABR-STALE-ONCE：主機自己從佇列丟掉的影像封包，約一個來回之後 client 會當成掉包再回報一次。同一輪取大者只擋得住
   * 剛好同時到的；晚一輪到的會讓同一批再砍一半（2026-12-25 行動網路實測：13139 → 6569 → 3284，0.7 秒內兩刀）。
   * 這裡記住主機丟了幾個，之後 k_keep 內回報的掉包先從裡面扣；扣完還有剩的才是線路上另外掉的。
   */
  class stale_loss_dedup_t {
  public:
    static constexpr std::chrono::milliseconds k_keep {3000};

    /// @return 這一輪扣掉「主機自己丟過的」之後的掉包數（不含這一輪的 stale）
    int client_loss(int lost, std::uint64_t stale, steady::time_point now) {
      if (stale > 0) {
        credit_ = (now - last_stale_ > k_keep ? 0 : credit_) + stale;
        last_stale_ = now;
      } else if (now - last_stale_ > k_keep) {
        credit_ = 0;
      }
      const auto dup = std::min<std::uint64_t>(credit_, (std::uint64_t) std::max(lost, 0));
      credit_ -= dup;
      return std::max(lost, 0) - (int) dup;
    }

  private:
    std::uint64_t credit_ = 0;
    steady::time_point last_stale_ {};
  };

  /**
   * §ABR-STALE-ONCE：主機自己丟封包時要降到原本的百分之幾。丟掉的比例就是碼率超出線路的比例，直接照它降、再多降一成讓
   * 佇列排空；以前不看比例，500 ms 內丟 16 個就砍半，6 Mbps 的線路會一直在 2.7～6 Mbps 之間來回。
   * 最多降到一半、最少降 15%。封包數估不出來或太少時照舊砍半。
   */
  constexpr int stale_cut_pct(std::uint64_t dropped, int expected) {
    if (expected < 100) {
      return 50;
    }
    const auto lost_pct = std::min<std::uint64_t>(dropped * 100 / (std::uint64_t) expected, 100);
    return std::clamp((100 - (int) lost_pct) * 90 / 100, 50, 85);
  }

  /**
   * §ABR-DELIVERED：主機的 QUIC 佇列塞到要丟影像時，直接降到「線路這半秒實際送到的量」放得下的碼率。
   *
   * 塞住的時候送到多少就是線路有多寬，不必一刀一刀猜；以前每半秒砍半，前一刀還沒生效就再砍，6 Mbps 的線路兩秒內從
   * 26 Mbps 砍到 2 Mbps（2026-12-25 限速實測）。已經降到放得下之後 k_settle 內還在丟的，是降之前堆的，不再降；
   * 過了還在丟才再降 15%。量不到送達量時照丟掉的比例降（stale_cut_pct）。
   */
  class delivered_cut_t {
  public:
    static constexpr std::chrono::milliseconds k_settle {1500};

    /// 線路送得到 delivered_kbps 時影像碼率放多少：扣掉音訊與控制，再扣補償、標頭與一點餘裕讓佇列排空
    static constexpr int fit_kbps(int delivered_kbps) {
      return std::max(delivered_kbps - 500, 0) * 3 / 4;
    }

    int target(int base, std::uint64_t dropped, int expected, int delivered_kbps, steady::time_point now) {
      if (delivered_kbps <= 0) {
        last_cut_ = now;
        return base * stale_cut_pct(dropped, expected) / 100;
      }
      const int step = base * 85 / 100;
      const int fit = fit_kbps(delivered_kbps);
      if (fit >= step) {
        if (settling(now)) {
          return base;
        }
        last_cut_ = now;
        return step;
      }
      last_cut_ = now;
      return std::max(fit, base / 4);
    }

    /// 剛因為佇列塞住降過碼
    bool settling(steady::time_point now) const {
      return last_cut_ != steady::time_point {} && now - last_cut_ < k_settle;
    }

  private:
    steady::time_point last_cut_ {};
  };

  /**
   * §DESK-LOSSRATE-TRIAL（2026-12-24）：2D 的「延遲沒升的掉包」先分是塞車還是線路自己的隨機掉包。
   *
   * 現況：延遲正常時只要 > 30 個／秒且 ≥ 1% 就每 500 ms 降 15%，一路降到每秒低於 30 個——固定 1% 的隨機掉包
   * 會把 40 Mbps 砍到約 16 Mbps，畫面變糊但掉包率完全沒少（VR 有 §ABR-LOSSRATE-VERIFY 做一樣的驗證，且 1～3% 只降 10%）。
   * 短佇列的瓶頸只靠丟包、RTT 幾乎不變：降碼真的會讓丟包比例下降；隨機掉包不會。
   *
   * 做法：第一次重度隨機掉包時先降（與舊規則相同的 15%），接下來三秒照舊處理塞車降碼（塞車反應不變慢，
   * 但觀察期間暫停一般回升）；
   * 同時累積降後的掉包比例（觀察期間不做一般回升，前後比較才有意義）；降後仍持續 ≥15% 當成塞車，或掉包比例
   * 顯著低於降前（z ≥ 2.5，而且 ≤ 0.45 倍，或降後仍在 1% 以上且至少低 0.5 個百分點）就確認是塞車、記住降前碼率並恢復原來規則。
   * 沒有下降就判定是線路自己的隨機掉包：還原降前碼率（不超過目前允許的上限）、記住降後那一窗的基準；
   * 之後只要掉包比例沒有比基準高出 max(1 個百分點, 基準的一半)，就跟「很輕微的掉包」一樣處理：不降、也不擋回升——
   * 擋著的話，之後因為別的原因降過一次就永遠回不去。基準只能往上漂到試驗當時的值再加同樣的餘裕，不然慢慢變嚴重的
   * 塞車會被一路當成正常。
   * 基準遇到明顯更高的掉包（例如後來真的短佇列塞車）會再開一次試驗。60 秒沒再看到掉包後基準自動清掉。
   * 試驗與基準都綁定路徑世代：換路或換網路就丟掉、不還原；Tailscale 中繼期間不跑試驗。
   *
   * 只用在 2D、自動碼率、有新鮮 RTT、沒有 server 丟包／QUIC 壅塞／延遲趨勢過載／延遲降碼的場次
   * （desk_loss_context）；舊 client 沒有 RTT、瀏覽器（auto_adjust=false）、中繼（relay=true 或 Tailscale 中繼）與 VR 完全不進來。
   * 模擬：moonlight-qt/tests/desk_lossrate_sim/test_desk_lossrate_sim.cpp。
   */
  struct desk_loss_context_t {
    bool is_vr = false;
    bool auto_adjust = false;
    bool relay = false;
    bool rtt_fresh = false;
    bool no_server_drops = false;
    bool quic_congested = false;
    bool trend_over = false;
    bool delay_cut = false;
    bool ts_relay = false;  ///< Tailscale 中繼（DERP）：期間不跑試驗
  };

  constexpr bool desk_loss_context(const desk_loss_context_t &c) {
    return !c.is_vr && c.auto_adjust && !c.relay && !c.ts_relay && c.rtt_fresh && c.no_server_drops &&
           !c.quic_congested && !c.trend_over && !c.delay_cut;
  }

  /**
   * @brief 路徑世代：tsPathGen、直連↔中繼計數、換網路事件與目前路徑狀態混合成一個代號。
   * 任何一項變了代號就不同；只依賴整數，測試不必連網。
   */
  constexpr std::uint64_t desk_loss_path_gen(std::uint64_t ts_path_gen, std::uint64_t relay_entries, std::uint64_t direct_upgrades,
                                             std::uint64_t network_changes, bool on_relay, bool on_direct) {
    const auto mix = [](std::uint64_t x) constexpr {
      x += 0x9e3779b97f4a7c15ull;
      x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
      x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
      return x ^ (x >> 31);
    };
    const std::uint64_t path = (on_relay ? 1ull : 0ull) | (on_direct ? 2ull : 0ull);
    return mix(ts_path_gen) ^ mix(relay_entries + 0x100000001ull) ^ mix(direct_upgrades + 0x200000003ull) ^
           mix(network_changes + 0x300000007ull) ^ mix(path + 0x40000000bull);
  }

  /**
   * @brief 降後掉包比例是否確認是塞車：降後仍 ≥15%，或兩段比例差距顯著（z ≥ 2.5）且
   * 降後 ≤ 降前的 0.45 倍；或降後仍在 1% 以上且至少比降前低 0.5 個百分點。
   */
  inline bool desk_loss_confirms_congestion(int pre_lost, int pre_expected, int post_lost, int post_expected) {
    const double pre_rate = pre_expected > 0 ? (double) pre_lost / (double) pre_expected : 0.0;
    const double post_rate = post_expected > 0 ? (double) post_lost / (double) post_expected : 0.0;
    if (post_rate * 100.0 >= 15.0) {
      return true;
    }
    if (!(pre_rate > 0.0 && pre_expected > 0 && post_expected > 0)) {
      return false;
    }
    const double pooled = (double) (pre_lost + post_lost) / (double) (pre_expected + post_expected);
    const double se = std::sqrt(std::max(1e-12, pooled * (1.0 - pooled) *
                                                   (1.0 / (double) pre_expected + 1.0 / (double) post_expected)));
    if (!(se > 0.0)) {
      return false;
    }
    const double z = (pre_rate - post_rate) / se;
    if (z < 2.5) {
      return false;
    }
    if (post_rate <= pre_rate * 0.45) {
      return true;
    }
    // 絕對下降門檻只用在降後仍是重度掉包（≥1%）：低於 1% 是輕微掉包，而且 40 Mbps 下一窗只有約
    // 2500 個封包，0.5% 的線路偶爾衝到 1% 觸發試驗後回歸均值就會被誤認成塞車
    return post_rate * 100.0 >= 1.0 && (pre_rate - post_rate) * 100.0 >= 0.5;
  }

  /// 還原目標：不低於下限，也不高於目前允許的上限（cap_kbps<=0＝不知道上限）
  constexpr int desk_loss_restore_target(int pre_kbps, int floor_kbps, int cap_kbps) {
    int restored = pre_kbps > floor_kbps ? pre_kbps : floor_kbps;
    if (cap_kbps > 0 && restored > cap_kbps) {
      restored = cap_kbps;
    }
    return restored;
  }

  /// 這一輪的降碼是試驗自己造成的：尾段天花板先不記，確認塞車才補記一次
  constexpr bool desk_loss_trial_cut_defers_pace(bool cut) {
    return cut;
  }

  class desk_loss_trial_t {
  public:
    enum class action_e {
      pass,  ///< 照既有規則（含正常降碼／回升）
      cut,  ///< 這一輪照既有隨機掉包規則降（一般是 15%；尾段照 §PACE-2D），同時開始觀察
      ignore,  ///< 已知的線路掉包：當成沒有掉包（不降、不擋回升）
      restore  ///< 不是塞車：還原 trial_pre_kbps
    };

    struct in_t {
      bool context = false;  ///< desk_loss_context 的結果（再加上 elapsed>0、不是 local-sat）
      bool heavy = false;  ///< desk_random_loss_heavy 的結果
      int lost = 0;  ///< 這一窗的缺包數
      int expected = 0;  ///< 這一窗估計送出的影像封包數（不含 FEC）
      int applied_kbps = 0;
      int target_kbps = 0;
      int floor_kbps = 0;
      int cap_kbps = 0;  ///< 目前允許的上限；0＝不知道（不夾）
      std::uint64_t path_gen = 0;  ///< 路徑世代（tsPathGen 與換路／換網路事件混合）
    };

    struct out_t {
      action_e action = action_e::pass;
      int target_kbps = 0;  ///< restore 時要還原到的碼率
      bool started = false;
      bool reverted = false;
      bool confirmed = false;
      bool known = false;  ///< 線路自己的掉包基準正在生效
      double pre_pct = 0.0;  ///< 判斷時降前那一窗的掉包比例（%）
      double post_pct = 0.0;  ///< 判斷時降後累積的掉包比例（%）
    };

    static constexpr int k_trial_ms = 3000;  ///< 降後觀察 3 秒（同時照舊規則行動，塞車反應不變慢）
    static constexpr int k_settle_ms = 500;  ///< 降完 500 ms 才開始累計降後的掉包比例
    static constexpr double k_effective_ratio = 0.45;  ///< 降後比例要低於降前這個倍數且有統計顯著才確認塞車
    static constexpr double k_z = 2.5;  ///< 兩比例差距的 z 門檻（避免把隨機波動當成塞車）
    static constexpr double k_persistent_high_pct = 15.0;  ///< 降後還是一直掉這麼多：當塞車（不還原）
    static constexpr double k_min_drop_pct = 0.5;  ///< 或顯著下降至少這麼多個百分點
    static constexpr double k_known_margin_pct = 1.0;  ///< 重新試驗要高出基準至少這麼多個百分點
    static constexpr double k_known_margin_ratio = 0.5;  ///< 或基準的一半（取大者）
    static constexpr std::chrono::milliseconds k_known_ttl {60000};  ///< 預設 60 秒沒再看到掉包就忘掉基準
    static constexpr int k_confirm_cooldown_ms = 10000;  ///< 確認塞車後這段時間交給既有規則，不重複開試驗

    desk_loss_trial_t() = default;
    explicit desk_loss_trial_t(std::chrono::milliseconds known_ttl) : known_ttl_(known_ttl) {}

    out_t step(const in_t &in, steady::time_point now) {
      out_t out;
      out.target_kbps = in.target_kbps;
      if (!have_path_) {
        have_path_ = true;
        path_gen_ = in.path_gen;
      } else if (in.path_gen != path_gen_) {
        // 換路或換網路：舊路徑的試驗與基準都不算數，丟掉也不還原
        path_gen_ = in.path_gen;
        reset_path_state();
        return out;
      }
      if (!in.context) {
        prev_round_had_loss_ = false;
        if (state_ == state_e::observing) {
          state_ = state_e::idle;
        }
        return out;
      }
      const bool burst_start = in.lost > 0 && !prev_round_had_loss_;
      prev_round_had_loss_ = in.lost > 0;
      const double pct = in.expected > 0 ? 100.0 * (double) in.lost / (double) in.expected : 0.0;
      if (state_ == state_e::known && now >= last_loss_at_ && now - last_loss_at_ >= known_ttl_) {
        state_ = state_e::idle;
        known_pct_ = 0.0;
        known_cap_pct_ = 0.0;
      }
      if (state_ == state_e::idle) {
        if (now < confirm_cooldown_until_) {
          if (burst_start && in.heavy) {
            // 冷卻期間又開始下一波重度掉包：當成同一次塞車還沒結束，冷卻重新起算，避免週期 burst 每 8 秒重開一次試驗
            confirm_cooldown_until_ = now + std::chrono::milliseconds(k_confirm_cooldown_ms);
          }
          return out;
        }
        if (in.lost > 0 && in.heavy) {
          start_trial(in, now);
          out.action = action_e::cut;
          out.started = true;
        }
        return out;
      }
      if (state_ == state_e::observing) {
        if (in.lost > 0 && in.heavy) {
          out.action = action_e::cut;
        } else {
          out.action = action_e::pass;
        }
        if (in.lost > 0 && now > last_loss_at_) {
          last_loss_at_ = now;
        }
        if (now >= start_ && now - start_ >= std::chrono::milliseconds(k_settle_ms)) {
          post_lost_ += in.lost;
          post_expected_ += in.expected;
        }
        if (now >= start_ && now - start_ >= std::chrono::milliseconds(k_trial_ms)) {
          const double pre_rate = pre_expected_ > 0 ? (double) pre_lost_ / (double) pre_expected_ : 0.0;
          const double post_rate = post_expected_ > 0 ? (double) post_lost_ / (double) post_expected_ : 0.0;
          const bool congestion = desk_loss_confirms_congestion(pre_lost_, pre_expected_, post_lost_, post_expected_);
          state_ = state_e::idle;
          out.pre_pct = pre_rate * 100.0;
          out.post_pct = post_rate * 100.0;
          if (congestion) {
            confirm_cooldown_until_ = now + std::chrono::milliseconds(k_confirm_cooldown_ms);
            out.action = action_e::pass;
            out.confirmed = true;
            return out;
          }
          state_ = state_e::known;
          // 記降後那一窗的比例：降前的掉包可能被塞車灌高，不能拿來當這條線自己的基準
          known_pct_ = (post_expected_ > 0 ? post_rate : pre_rate) * 100.0;
          known_cap_pct_ = known_pct_ + known_margin(known_pct_);
          out.action = action_e::restore;
          out.reverted = true;
          out.target_kbps = desk_loss_restore_target(pre_kbps_, in.floor_kbps, in.cap_kbps);
          return out;
        }
        return out;
      }
      // 已知是線路自己的隨機掉包
      out.known = true;
      if (in.lost == 0) {
        return out;
      }
      if (now > last_loss_at_) {
        last_loss_at_ = now;
      }
      if (pct > known_pct_ + known_margin(known_pct_)) {
        if (in.heavy) {
          start_trial(in, now);
          out.action = action_e::cut;
          out.started = true;
        }
        return out;  // 比平常多、但個數還不到重度：照既有規則（不降，也不回升）
      }
      if (in.expected > 0) {
        known_pct_ = std::min(known_cap_pct_, known_pct_ * 0.95 + pct * 0.05);
        out.action = action_e::ignore;
      }
      return out;
    }

    bool observing() const {
      return state_ == state_e::observing;
    }
    bool known() const {
      return state_ == state_e::known;
    }
    double known_pct() const {
      return known_pct_;
    }

  private:
    enum class state_e { idle, observing, known };

    static constexpr double known_margin(double pct) {
      return std::max(k_known_margin_pct, pct * k_known_margin_ratio);
    }

    void start_trial(const in_t &in, steady::time_point now) {
      state_ = state_e::observing;
      start_ = now;
      pre_kbps_ = in.applied_kbps;
      pre_lost_ = in.lost;
      pre_expected_ = in.expected;
      post_lost_ = 0;
      post_expected_ = 0;
      last_loss_at_ = now;
    }

    void reset_path_state() {
      state_ = state_e::idle;
      start_ = {};
      pre_kbps_ = 0;
      pre_lost_ = 0;
      pre_expected_ = 0;
      post_lost_ = 0;
      post_expected_ = 0;
      known_pct_ = 0.0;
      known_cap_pct_ = 0.0;
      last_loss_at_ = {};
      confirm_cooldown_until_ = {};
      prev_round_had_loss_ = false;
    }

    state_e state_ = state_e::idle;
    bool have_path_ = false;
    std::uint64_t path_gen_ = 0;
    bool prev_round_had_loss_ = false;  ///< 上一輪有沒有掉包（看下一波 burst 的開始）
    steady::time_point start_ {};
    int pre_kbps_ = 0;
    int pre_lost_ = 0;
    int pre_expected_ = 0;
    int post_lost_ = 0;
    int post_expected_ = 0;
    double known_pct_ = 0.0;
    double known_cap_pct_ = 0.0;  ///< known_pct_ 最多漂到這裡
    steady::time_point last_loss_at_ {};  ///< 最近一次看到掉包（基礎到期用）
    std::chrono::milliseconds known_ttl_ {k_known_ttl};  ///< 多久沒再看到掉包就忘掉基準
    steady::time_point confirm_cooldown_until_ {};
  };

  // ── 給編碼執行緒的提示（唯一的跨執行緒狀態）──────────────────────────────
  /// 低 13 位元＝間隔（ms，1～8191）、其餘＝寫入時刻（steady_clock µs）；0＝沒有提示
  constexpr int64_t k_idr_hint_ms_span = 8192;
  inline std::atomic<int64_t> idr_gap_hint {0};

  constexpr int64_t idr_hint_pack(int gap_ms, int64_t at_us) {
    if (gap_ms <= 0 || at_us <= 0) {
      return 0;
    }
    const int ms = gap_ms >= k_idr_hint_ms_span ? (int) k_idr_hint_ms_span - 1 : gap_ms;
    return at_us * k_idr_hint_ms_span + ms;
  }

  /// 解出還有效的提示（ms）；沒有提示、過期（超過 2 秒）或時刻不合理都回 0
  constexpr int idr_hint_unpack(int64_t packed, int64_t now_us) {
    if (packed <= 0) {
      return 0;
    }
    const int64_t at_us = packed / k_idr_hint_ms_span;
    const int ms = (int) (packed % k_idr_hint_ms_span);
    if (now_us < at_us || now_us - at_us > k_idr_hint_ttl_us) {
      return 0;
    }
    return ms;
  }

  inline int64_t steady_us(steady::time_point tp) {
    return std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
  }

  inline void idr_hint_store(int gap_ms, steady::time_point now) {
    idr_gap_hint.store(idr_hint_pack(gap_ms, steady_us(now)), std::memory_order_relaxed);
  }

  inline int idr_hint_load(steady::time_point now) {
    return idr_hint_unpack(idr_gap_hint.load(std::memory_order_relaxed), steady_us(now));
  }

  // ── 壅塞等級 ─────────────────────────────────────────────────────────────
  /// 每一輪 ABR 的輸入。hold／trend_over／severe 是 run_abr_aimd 既有的判斷，這裡不重算
  struct cong_in_t {
    bool sampled = false;  ///< 有沒有 RTT 樣本；沒有就固定 L0、所有新規則不動作
    /// sampled＝false 時才看：樣本只是被 ENet 重傳暫時擋住（rtt_sample_held），或控制連線被接手、新連線還沒有第一筆
    /// 樣本（rtt_takeover_held）。等級與事件狀態維持原樣、不建議動作、IDR 請求不降碼；超過維持範圍（呼叫端不再設
    /// 這個旗標）才照「沒有樣本」歸零
    bool held = false;
    uint32_t rtt_ms = 0;  ///< 最近一次 RTT
    uint32_t base_ms = 0;  ///< 基線（兩段 30 秒視窗最小值）
    double jitter_ms = 0.0;  ///< 延遲趨勢估計器的抖動（p90−p10）
    bool hold = false;  ///< 暫停回升的條件（趨勢過載或剛過載、排空中、2 倍且多 50 ms、QUIC 背壓）
    bool trend_over = false;  ///< 趨勢現在是過載
    bool severe = false;  ///< RTT ≥ 4 倍基線且多 200 ms，已經連 2 輪
  };

  struct cong_out_t {
    level_e level = level_e::clean;
    level_e prev_level = level_e::clean;
    action_e action = action_e::none;  ///< 這一輪建議的降碼；真的降了要呼叫 commit_cut
    bool point_expired = false;  ///< 這一輪塞車點過期被清掉
    int expired_kbps = 0;
    bool held = false;  ///< 這一輪是「樣本被擋住、狀態維持」
    bool prev_held = false;  ///< 上一輪是不是（給 log 判斷進出）
  };

  class congestion_t {
  public:
    /// 每輪 ABR 呼叫一次
    cong_out_t update(const cong_in_t &in, steady::time_point now) {
      cong_out_t out;
      out.prev_level = level_;
      out.prev_held = held_;
      have_update_ = true;
      last_update_ = now;

      // 塞車點過期（和有沒有樣本無關）。和 local-sat 共用同一個入口，過期條件只寫在一處
      if (const int expired = expire_congestion_point(now)) {
        out.point_expired = true;
        out.expired_kbps = expired;
      }

      // 審查 11-20 第二輪（D1／D3）：樣本只是被 ENet 重傳擋住——等級、L3 鎖定、排空基準、rtt_slow_、上一個 RTT
      // （IDR 提示用）全部維持，也不往下掉（below_ 計時不動）；不建議動作。凍結的值不拿來做新判斷，
      // 但也不因為「暫時量不到」就把深度壅塞當成乾淨網路（IDR 回到 250 ms 快速補送、下一個樣本來時重新數輪再砍一刀）
      // §ABR-TAKEOVER-HOLD 也走這裡：控制連線被接手時樣本被作廢，但壅塞沒結束，呼叫端在維持窗內仍設 held。
      held_ = !in.sampled && in.held;
      if (held_) {
        out.held = true;
        out.level = level_;
        return out;
      }
      last_rtt_ms_ = in.sampled ? in.rtt_ms : 0;

      // IDR 長間隔與 IDR 請求降碼用的「RTT 夠長」：150 ms 開、100 ms 以下關；沒有樣本就關
      if (!in.sampled || in.rtt_ms < k_idr_slow_exit_rtt_ms) {
        rtt_slow_ = false;
      } else if (in.rtt_ms >= k_idr_slow_enter_rtt_ms) {
        rtt_slow_ = true;
      }

      if (!in.sampled) {
        // 沒有 RTT 樣本（QUIC-only、peer 還沒連上、樣本太舊）：等級歸零，行為與沒有這個類別時相同
        clear_drain();  // 「排空中」的比較基準只在同一次壅塞事件內有效
        calm_since_valid_ = false;  // 平常抖動本身保留（那是路徑的性質，不屬於這一次事件），但乾淨期要重新數
        deep_latched_ = false;
        deep_rounds_ = 0;
        exit_rounds_ = 0;
        below_ = false;
        level_ = level_e::clean;
        out.level = level_;
        return out;
      }

      // 審查 11-20 第三輪 C01：L3 門檻用壅塞前的抖動。in.jitter_ms 是 10 秒視窗的 p90−p10，RTT 一路膨脹時它就是膨脹量本身，
      // 8 × 它永遠大於膨脹量，L3 要等視窗九成換成高原值（約 9～10 秒）才進得去。這裡只在「這一輪完全乾淨」（等級 L0、
      // 沒有暫停回升、趨勢沒過載、沒有嚴重膨脹、L3 沒鎖著）時更新：往下調、第一筆立刻採用；往上調要先連續乾淨滿
      // k_calm_jitter_settle（視窗裡已經沒有上一次壅塞的尾巴）。還沒有值時用 0（門檻＝下限 500 ms）。
      // 審查 11-20 第四輪：(a) 往上調只採用最近 k_calm_jitter_settle 內乾淨輪的最小值——乾淨很久之後 calm_since_ 停在
      // 很久以前，舊寫法每一輪都直接採用這一輪的值，RTT 緩慢爬升、還沒判成 L1 的那幾輪會把膨脹量學進去；
      // (b) 第一筆要等趨勢視窗的樣本夠（k_calm_jitter_warmup_rounds）才定下來，之前只是暫定值——開場的值接近 0，抖動大的
      // 路徑上 L1 常常閃一下、乾淨期一直數不滿 10 秒，舊寫法會讓它整場停在 0
      if (warm_rounds_ < k_calm_jitter_warmup_rounds && (warm_rounds_ == 0 || now - warm_last_ >= k_calm_jitter_warmup_gap)) {
        ++warm_rounds_;
        warm_last_ = now;
      }
      const bool calm_round = level_ == level_e::clean && !deep_latched_ && !in.hold && !in.trend_over && !in.severe;
      if (calm_round) {
        if (!calm_since_valid_) {
          calm_since_valid_ = true;
          calm_since_ = now;
        }
        const double j = std::max(0.0, in.jitter_ms);
        if (warm_rounds_ < k_calm_jitter_warmup_rounds) {
          calm_jitter_ms_ = j;  // 暖身中：暫定值跟著估計器走（往上往下都跟），不鎖住
        } else {
          push_calm_sample(j, now);
          if (!calm_locked_ || j <= calm_jitter_ms_) {
            calm_jitter_ms_ = j;  // 暖身後第一筆一律採用（定下來）；往下調立刻採用
            calm_locked_ = true;
          } else if (now - calm_since_ >= k_calm_jitter_settle) {
            calm_jitter_ms_ = std::max(calm_jitter_ms_, calm_window_min());
          }
        }
      } else {
        calm_since_valid_ = false;  // 進 L1 以上就凍結
      }

      const double excess = in.rtt_ms > in.base_ms ? (double) (in.rtt_ms - in.base_ms) : 0.0;
      const bool deep_now = excess >= deep_enter_threshold_ms(calm_jitter_ms_ < 0.0 ? 0.0 : calm_jitter_ms_);

      // L3 進入：條件連續成立 2 輪且滿 k_deep_sustain
      if (deep_now) {
        if (deep_rounds_ == 0) {
          deep_since_ = now;
        }
        ++deep_rounds_;
      } else {
        deep_rounds_ = 0;
      }
      const bool deep_sustained = deep_now && deep_rounds_ >= 2 && now - deep_since_ >= k_deep_sustain;
      if (deep_sustained) {
        deep_latched_ = true;
      }

      // L3 退出：低於退出門檻連續 2 輪且滿 k_deep_sustain
      bool deep_left = false;
      if (deep_latched_ && excess < (double) k_deep_exit_excess_ms) {
        if (exit_rounds_ == 0) {
          exit_since_ = now;
        }
        ++exit_rounds_;
        if (exit_rounds_ >= 2 && now - exit_since_ >= k_deep_sustain) {
          deep_latched_ = false;
          deep_left = true;
          // 這一次壅塞事件結束：「排空中」的比較基準作廢。不清的話，之後 RTT 較低的深度壅塞（例如上次 3000 ms、
          // 這次 900 ms）永遠被當成「還在排空」，緊急降碼整場不再觸發。冷卻（have_emergency_／last_emergency_）不動
          clear_drain();
          exit_rounds_ = 0;
        }
      } else {
        exit_rounds_ = 0;
      }

      // §ABR-TREND-FLOOR：趨勢過載但實際膨脹量還很小 → 只算 L1（暫停回升），不降碼
      const double trend_excess = static_cast<double>(in.rtt_ms) - static_cast<double>(in.base_ms);
      const bool trend_cut = in.trend_over && trend_excess >= std::max(k_trend_cut_min_excess_ms, in.jitter_ms);
      level_e raw = level_e::clean;
      if (deep_latched_) {
        raw = level_e::deep;
      } else if (trend_cut || in.severe) {
        raw = level_e::cut;
      } else if (in.hold || in.trend_over) {
        raw = level_e::hold;
      }

      if (deep_left && level_ == level_e::deep) {
        // L3 自己有進出門檻的遲滯；出來先落在 L2，再照下面的規則往下掉
        level_ = std::max(raw, level_e::cut);
        below_ = false;
      }
      if (raw >= level_) {
        level_ = raw;
        below_ = false;
      } else {
        if (!below_) {
          below_ = true;
          below_since_ = now;
        }
        if (now - below_since_ >= k_level_exit_hold) {
          level_ = raw;
          below_ = false;
        }
      }

      if (raw >= level_e::cut && point_have_) {
        point_seen_at_ = now;  // 還在塞（看這一輪的條件，不看遲滯撐住的等級）：塞車點的 30 秒重新起算
      }

      // 這一輪建議的動作
      // 上一刀之後 RTT 已經降了一成以上＝管線正在排空（ENet 的平滑 RTT 降得慢），不再追加一刀；否則會一路砍到下限。
      // 基準（emergency_rtt_ms_）離開 L3 或沒有樣本時歸零，歸零後這個條件恆不成立
      // 審查 11-20 第三輪 C03：基準每 k_drain_checkpoint（3 秒）往前推一格——比較的是「上一個檢查點的 RTT」，所以
      // 每 3 秒要再低一成才繼續算排空；停在平台上（佇列滿著、只是不再漲）最慢約 6 秒就不算排空，降碼恢復。
      // 不推的話 RTT 降一成後停住，排空就整段 L3 都成立，碼率永遠不再往下
      advance_drain(in.rtt_ms, now);
      const bool draining = draining_for(in.rtt_ms);
      // C03：L3 鎖著而且正在排空時，嚴重膨脹（×0.70）也不追加——ENet 的平滑 RTT 降得慢，絕對值還在 4 倍以上
      // 只是因為還沒排完。趨勢過載（×0.85）照舊：那代表佇列又在長大。沒有在排空（RTT 沒降）時行為不變
      const bool drain_block = deep_latched_ && draining;
      if (deep_sustained && !draining && cooled(have_emergency_, last_emergency_, now, k_emergency_cooldown)) {
        out.action = action_e::cut_emergency;
      } else if (cooled(have_cut_, last_cut_, now, k_cut_cooldown)) {
        if (in.severe && !drain_block) {
          out.action = action_e::cut_severe;
        } else if (trend_cut) {
          out.action = action_e::cut_trend;
        }
      }

      out.level = level_;
      return out;
    }

    /**
     * @brief 收到 client 的 IDR 請求時問：要不要當場做一次緊急降碼。
     * 要同時成立：等級是最近 2 秒內算出來的、已經在 L2 以上（延遲降碼的條件成立＋畫面已經壞掉，兩個獨立訊號）、
     * RTT 夠長（k_idr_slow_*；RTT 只有幾十毫秒時趨勢短暫過載加上丟一張不算深度壅塞，砍半並鎖進 L3 會把
     * §IDR-FAST 的快速補送關掉）、距上一次緊急降碼滿 3 秒。乾淨網路上單獨的 IDR 請求（L0）一律回 false。
     */
    bool idr_request_wants_cut(steady::time_point now) const {
      if (!have_update_ || now - last_update_ > k_level_fresh || held_) {
        return false;  // held_：RTT 量不到的那幾秒不做新的降碼（等級照舊撐住、IDR 間隔照舊）
      }
      if (!congested_for_recovery()) {
        return false;
      }
      // 審查 11-20 第三輪 C02：和週期那條路用同一個「排空中」判斷。深度壅塞排空期間 client 的 watchdog 每秒都要 IDR，
      // 以前每 3 秒就砍一次 ×0.50 一路到下限（還把排空基準換成正在降的 RTT）。排空中不降碼，等級與 IDR 長間隔照舊
      if (draining_for(last_rtt_ms_)) {
        return false;
      }
      return cooled(have_emergency_, last_emergency_, now, k_emergency_cooldown);
    }

    /**
     * @brief 真的降碼了（或緊急降碼被觸發）時記帳：冷卻起算、記塞車點。
     * @param kbps_before 降碼前已套用的碼率。
     * @param kbps_after 降碼後的碼率；已經在下限、實際沒有降（≥ kbps_before）時不記塞車點——
     *                   否則下限會被記成「塞車的碼率」，回升一開始就被它壓住。−1＝不知道（照有降算）。
     * @return 這一次有沒有寫入（覆寫）塞車點。
     */
    bool commit_cut(action_e a, int kbps_before, steady::time_point now, int kbps_after = -1) {
      if (a == action_e::none) {
        return false;
      }
      have_cut_ = true;
      last_cut_ = now;
      if (a == action_e::cut_emergency) {
        have_emergency_ = true;
        last_emergency_ = now;
        emergency_rtt_ms_ = last_rtt_ms_;
        drain_next_ms_ = last_rtt_ms_;
        drain_at_ = now;
        // IDR 請求觸發的那一種也進 L3（IDR 閘門改用長間隔）；之後照 L3 的退出規則出來
        deep_latched_ = true;
        exit_rounds_ = 0;
        level_ = level_e::deep;
        below_ = false;
      }
      bool recorded = false;
      const bool lowered = kbps_after < 0 || kbps_after < kbps_before;
      if (lowered && kbps_before > 0 && (!point_have_ || now - point_set_at_ >= k_point_keep)) {
        point_kbps_ = kbps_before;
        point_set_at_ = now;
        recorded = true;
      }
      if (kbps_before > 0 || point_have_) {
        point_have_ = point_have_ || recorded;
        point_seen_at_ = now;
      }
      return recorded;
    }

    /**
     * @brief 只清掉 TTL 已到的塞車點。回傳被清掉的碼率；0＝沒有清（沒有點，或還沒滿 k_point_ttl，或 now 比點還早）。
     * 不改等級、輪數、冷卻、L3 鎖定、held_、rtt_slow_、below_、last_update_。
     * local-sat 不呼叫 update()（凍結的 RTT 不能再推進狀態），但接下來的 commit_cut 會把 point_seen_at_ 刷新；
     * 過期的點要先從這裡清掉，否則會被這一刀救活。update() 也走這裡，過期條件只有這一份。
     */
    int expire_congestion_point(steady::time_point now) {
      if (!point_have_ || now - point_seen_at_ < k_point_ttl) {
        return 0;
      }
      const int kbps = point_kbps_;
      point_have_ = false;
      point_kbps_ = 0;
      return kbps;
    }

    /**
     * @brief §ABR-LOCAL：送出端自己判定要降（連線送不出去），不靠這一輪有沒有 RTT 樣本。
     * commit_cut(cut_severe) 只記冷卻與塞車點，不升等級；停在 L0 時 IDR 間隔提示不會出現
     * （congested_for_recovery 要 L2 以上而且 RTT 夠長）。這裡把等級至少推到 L2，已在 L3 的留在 L3
     * （不降級、也不在這裡新鎖進 L3），並清掉正在往下掉的計時，
     * 免得等級剛補上、下一輪乾淨樣本又沿用舊的 below_ 計時把它打回 L0。
     * 不碰 held_（維持中的狀態照舊）、不碰 rtt_slow_（沒有量到長 RTT 就不假裝有，IDR 提示維持 0）、
     * 不寫 have_cut_／last_cut_（冷卻由同一輪的 commit_cut 起算）、也不刷新塞車點（同一輪的 commit_cut 已經處理；
     * 在這裡再寫一次會把剛剛清掉的過期塞車點救活。local-sat 要先呼叫 expire_congestion_point）。
     */
    void note_local_cut(steady::time_point now) {
      have_update_ = true;
      last_update_ = now;
      if (level_ < level_e::cut) {
        level_ = level_e::cut;
      }
      below_ = false;
    }

    level_e level() const {
      return level_;
    }

    /// 快回升的上限（kbps）；0＝沒有塞車點或已經過期
    int ramp_cap_kbps(steady::time_point now) const {
      if (!point_have_ || now - point_seen_at_ >= k_point_ttl) {
        return 0;
      }
      return (int) ((int64_t) point_kbps_ * k_point_cap_pct / 100);
    }

    int congested_kbps() const {
      return point_have_ ? point_kbps_ : 0;
    }

    /// 目前等級要給 IDR 閘門的間隔（ms）；0＝不提示。RTT 不夠長（k_idr_slow_*）時不提示，閘門照 §IDR-FAST 走
    int idr_gap_hint() const {
      return congested_for_recovery() ? idr_gap_hint_ms(level_, last_rtt_ms_) : 0;
    }

    /**
     * @brief 「這是壅塞，恢復手段要讓路」的共用判斷：等級 L2 以上，而且 RTT 夠長（k_idr_slow_*，150 ms 開、100 ms 以下關）。
     * 三處用同一個條件，免得又分岔：IDR 長間隔提示（idr_gap_hint）、IDR 請求觸發的緊急降碼（idr_request_wants_cut）、
     * 平面補包拒補（refuse_repair）。RTT 只有幾毫秒時，趨勢短暫過載加上一陣丟包是 Wi-Fi 的停頓不是佇列滿出來，
     * 補包與 §IDR-FAST 都照常。只看量到的 RTT 與等級，不分路徑種類。L3 的進入門檻（高出基線 ≥ 500 ms）本身就讓 RTT ≥ 150。
     */
    bool congested_for_recovery() const {
      return level_ >= level_e::cut && rtt_slow_;
    }

    /// §FLAT-REPAIR：平面補包要不要拒補（審查 11-20 第二輪 C09：以前只看 L2 以上，區網一陣丟包就把補包關掉）。
    /// 審查 11-21：ABR 停在 L3 之後如果不再有新的一輪，last_update_ 不前進，只看等級會永久拒絕補包。
    /// 等級必須還在 k_level_fresh（2 秒）內算出來，和 idr_request_wants_cut 的新鮮度同一條界線。
    bool refuse_repair(steady::time_point now) const {
      // §REVIEW-1215 R001：不修——held 期間仍沿用凍結前的深度等級來拒絕補包是刻意的
      // （test_abr_congestion 的 BlockedPingKeepsDeepState 明確要求），加上 !held_ 會讓測試失敗。
      return have_update_ && now - last_update_ <= k_level_fresh && congested_for_recovery();
    }

    /// 這一輪是不是「樣本被擋住、狀態維持」；給 log 與測試看
    bool held() const {
      return held_;
    }

    /// C01：L3 門檻用的壅塞前抖動（ms；還沒有值時 0）；給 log 與測試看
    double calm_jitter_ms() const {
      return calm_jitter_ms_ < 0.0 ? 0.0 : calm_jitter_ms_;
    }

    /// RTT 是否夠長（150 ms 開、100 ms 以下關）；給 log 與測試看
    bool rtt_slow() const {
      return rtt_slow_;
    }

  private:
    static bool cooled(bool have, steady::time_point last, steady::time_point now, std::chrono::milliseconds gap) {
      return !have || now - last >= gap;
    }

    /// 「排空中」：這一次壅塞事件裡有緊急降碼的基準，而且 RTT 比基準低一成以上。update() 與 idr_request_wants_cut() 共用
    bool draining_for(uint32_t rtt) const {
      return have_emergency_ && emergency_rtt_ms_ > 0 && (uint64_t) rtt * 10 < (uint64_t) emergency_rtt_ms_ * 9;
    }

    /// C03：排空基準每 k_drain_checkpoint 推一格（基準＝上一個檢查點記下的 RTT、再記下這一刻的 RTT）
    void advance_drain(uint32_t rtt, steady::time_point now) {
      if (emergency_rtt_ms_ == 0 || now < drain_at_ || now - drain_at_ < k_drain_checkpoint) {
        return;
      }
      emergency_rtt_ms_ = drain_next_ms_ > 0 ? drain_next_ms_ : rtt;
      drain_next_ms_ = rtt;
      drain_at_ = now;
    }

    void clear_drain() {
      emergency_rtt_ms_ = 0;
      drain_next_ms_ = 0;
      drain_at_ = {};
    }

    /// 審查 11-20 第四輪：最近 k_calm_jitter_settle 內乾淨輪抖動的滑動最小值（單調佇列：由前往後時間遞增、抖動遞增）
    void push_calm_sample(double j, steady::time_point now) {
      while (!calm_win_.empty() && now - calm_win_.front().at > k_calm_jitter_settle) {
        calm_win_.pop_front();
      }
      while (!calm_win_.empty() && calm_win_.back().j >= j) {
        calm_win_.pop_back();
      }
      calm_win_.push_back({now, j});
    }

    /// push_calm_sample 之後才呼叫（佇列不會是空的）
    double calm_window_min() const {
      return calm_win_.empty() ? 0.0 : calm_win_.front().j;
    }

    level_e level_ = level_e::clean;
    bool have_update_ = false;
    steady::time_point last_update_ {};
    uint32_t last_rtt_ms_ = 0;
    bool rtt_slow_ = false;  ///< RTT ≥ 150 ms 開、< 100 ms 關：IDR 長間隔、IDR 請求降碼、拒補才生效
    bool held_ = false;  ///< 最近一輪是 cong_in_t::held（樣本被 ENet 重傳擋住，或控制連線被接手、新樣本還沒到）

    bool deep_latched_ = false;
    int deep_rounds_ = 0;
    steady::time_point deep_since_ {};
    int exit_rounds_ = 0;
    steady::time_point exit_since_ {};

    bool below_ = false;  ///< 原始等級低於目前等級，正在等 k_level_exit_hold
    steady::time_point below_since_ {};

    bool have_cut_ = false;
    steady::time_point last_cut_ {};
    bool have_emergency_ = false;
    steady::time_point last_emergency_ {};
    uint32_t emergency_rtt_ms_ = 0;  ///< 「排空中」的比較基準（緊急降碼當時的 RTT，之後每 3 秒推一格）；0＝沒有基準
    uint32_t drain_next_ms_ = 0;  ///< 上一個檢查點記下的 RTT：下一格的基準
    steady::time_point drain_at_ {};  ///< 上一個檢查點（或緊急降碼）的時刻

    double calm_jitter_ms_ = -1.0;  ///< C01：壅塞前的抖動（L3 門檻用）；< 0＝還沒有值
    bool calm_since_valid_ = false;
    steady::time_point calm_since_ {};  ///< 這一段連續乾淨從什麼時候開始
    struct calm_sample_t {
      steady::time_point at;
      double j;
    };
    std::deque<calm_sample_t> calm_win_;  ///< 第四輪：最近 k_calm_jitter_settle 內乾淨輪的抖動（單調佇列）
    int warm_rounds_ = 0;  ///< 第四輪：數到 k_calm_jitter_warmup_rounds 才把平常抖動定下來（之前是暫定值）
    bool calm_locked_ = false;  ///< 第四輪：平常抖動已經定下來（之後往上調要等 k_calm_jitter_settle、用窗口最小值）
    steady::time_point warm_last_ {};

    bool point_have_ = false;
    int point_kbps_ = 0;
    steady::time_point point_set_at_ {};
    steady::time_point point_seen_at_ {};
  };

}  // namespace abr_cong
