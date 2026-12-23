/**
 * @file src/relay_tunnel_rate.h
 * @brief §RELAY-WS-RATE：經 relay 的 WebSocket 串流時的碼率控制（純邏輯：不碰 session、沒有 I/O、時間由呼叫端傳入）。
 *
 * 經 relay 串流有兩段：host→relay、relay→client，兩段各自走 UDP 或 WebSocket（TCP）。TCP 塞住時不會掉封包，是整段排隊：
 *   - host 這一段：核心的送出緩衝先滿，接著 relay_tx_queue.h 的佇列開始長，排超過 250 ms 就丟；
 *   - relay→client 那一段：relay_server.py 的寫入緩衝超過 128 KB 就一個一個丟。host 看不到這一段的佇列。
 * 丟了之後一幀少幾片就整幀作廢，client 停住等恢復。原本的做法是只要有一段是 WebSocket 就固定 1.5 Mbps，不管線路撐得住多少；
 * 而且 2～3 Mbps 的線照樣塞爆：影像封包固定長度、每幀又至少 2 個 parity，60 fps 的「1.5 Mbps」在線上是 3～4 Mbps。
 *
 * 現在照實測調（平面場次、任一段是 WebSocket 時，碼率由這裡決定，stream.cpp 的 run_abr_aimd 讓位）：
 *   1. 從低碼率起跑；一輪（1 秒）內佇列與往返時間都乾淨、編碼器又真的在用這個碼率才加 25%。靜態畫面不加碼——
 *      沒有真的送過的量不算數，否則畫面一動就把整條線塞滿。「有沒有在用」看每張新畫面用了它那份預算的幾成，不看整輪的
 *      位元組：60 fps 的遊戲放在 120 fps 的串流裡，一半是沒有內容的重複幀（§ENC-DUP），整輪永遠只有設定值的一半，
 *      但每張新畫面都把預算用滿了，加碼就會變清楚（規則在 wants_more）；
 *   2. 塞車看三個訊號：自己的佇列（等多久、丟了幾個）、往返時間比平常多多少（兩段都算在裡面）、client 回報的缺包；
 *   3. 剛開始排隊 → 小降，降了還在排就再小降；已經塞住（或小降之後明顯變長）→ 直接降到底把佇列排空。排空後回到
 *      「量到的容量」的八成五：容量用兩個 ping 之間送進去多少、排隊時間變了多少算出來，不是固定乘數；
 *   4. 記住塞住時的容量：快爬只到它的 92%，再往上每次只加 6%；在同一個地方又塞，下次就等久一點再試（5～40 秒）。
 * 固定碼率（使用者關掉自動碼率）也走這一套，差別是一輪只要 0.5 秒：幾秒內就爬到使用者設定的值，之後塞車才降、通了就爬回去。
 * 不從設定值起跑的理由是模型重演的結果：線路撐不住時開場就停住，比原本固定 1.5 Mbps 還糟。
 * 參數與這些取捨都是用塞車模型掃出來的，重演在 tests/unit/test_relay_ws_rate.cpp。
 */
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace relay_tunnel_rate {

  using clock = std::chrono::steady_clock;
  using std::chrono::milliseconds;

  // ── 常數（全部寫死，沒有設定項）────────────────────────────────────────────
  /// 起跑值，和 client 的 RelayStreamPlan::kWsTunnelStartKbps 一致（舊 host 把 client 那一個當成上限）
  constexpr int k_start_kbps = 1500;
  /// 下限：60 fps 時一幀剛好放進一個封包。再低也省不到線上的量，只會更糊
  constexpr int k_floor_kbps = 600;
  /// VR 不走 relay（/launch 就擋掉了）；萬一走到，照舊固定壓在這裡
  constexpr int k_vr_cap_kbps = 1500;
  /// 呼叫端多久取樣一次。ENet 的 ping 間隔也要縮到 k_ping_ms：預設 500 ms 加上 1/8 平滑，要好幾秒才看得出在排隊；
  /// 容量突然掉到四分之一時，relay 的 128 KB 只要 0.3 秒就滿
  constexpr milliseconds k_tick {20};
  constexpr int k_ping_ms = 50;

  constexpr milliseconds k_round {1000};  ///< 自動碼率：多久加一次碼
  constexpr milliseconds k_round_fixed {500};  ///< 固定碼率：使用者明確要那個值，爬快一點
  constexpr int k_climb_pct = 25;
  /// 一步最多加多少。relay 是看位元組丟的（128 KB）：高碼率時一步加 25%，還沒看到往返時間變長就丟了
  constexpr int k_climb_max_kbps = 1200;
  constexpr int k_climb_max_host_kbps = 3000;  ///< 只有 host 這一段是 WebSocket：自己的佇列看得到，可以大步一點
  /// 一張新畫面至少用到它那份預算（碼率 ÷ 幀率）的幾成才加碼：這一場平常用量的七成。編碼器在正常全速時只用到 66～89%
  /// （video.cpp 的 §VR-RATE-ENC 實測），所以跟它自己比，不是跟設定值比
  constexpr int k_fill_of_usual_pct = 70;
  constexpr int k_fill_usual_start_pct = 85;  ///< 開場還不知道平常用多少：先當成這麼多
  /// 平常用量再低，也不能低於這麼多。已知的界線：擷取端分不出重複幀（見 wants_more）、新畫面又不到串流幀率的三成時
  /// （30 fps 的內容放在 120 fps 的串流裡），跟靜態畫面分不開，碼率停在起跑值；10 秒那一行 log 看得出來
  constexpr int k_fill_min_pct = 30;
  constexpr milliseconds k_fill_window {10000};  ///< 平常用量＝最近 1～2 個這麼長的區間裡最高的一輪
  /// 連重複幀一起算，整輪至少送過設定值的幾成：只有零星幾張新畫面時，這條線等於沒有試過
  constexpr int k_sent_min_pct = 20;
  /// 整輪送的量也要有平常的這麼多：內容幀率忽高忽低（30 fps 的過場接 120 fps 的遊戲）時，低的那幾輪沒有試過這條線
  constexpr int k_sent_of_usual_pct = 60;
  constexpr int k_sent_proof_pct = 70;  ///< 整輪送過設定值的這麼多，「過了塞車點還是乾淨」才算數
  constexpr int k_near_pct = 92;  ///< 快爬只到塞車點的幾成
  constexpr int k_probe_pct = 6;  ///< 過了之後一輪加多少
  constexpr int k_after_pct = 85;  ///< 排空後回到量到的容量的幾成
  constexpr int k_blind_pct = 50;  ///< 沒量到容量時，回到塞住前的幾成
  constexpr milliseconds k_probe_wait_min {5000};
  /// 一直在同一個地方塞時，最多等這麼久才再往上試。每試一次碼率會動好幾次，Linux 上 libavcodec 的 NVENC 每改一次碼率就送
  /// 一張約 3.5 倍大的關鍵幀（2026-12-17 實測）：試得太勤畫質會一陣一陣；等太久則頻寬恢復了還停在低碼率
  constexpr milliseconds k_probe_wait_max {40000};

  constexpr int k_age_clean_ms = 8;  ///< 自己的佇列：最舊的封包等不到這麼久算乾淨
  constexpr int k_age_cut_ms = 25;  ///< 連兩次取樣都超過這麼久＝送出端卡住了（這時核心緩衝早就滿了）
  constexpr int k_age_cut_now_ms = 50;  ///< 一次就超過這麼久，不等第二次
  constexpr int k_delay_mild_ms = 45;  ///< 往返時間多出這麼多：小降
  constexpr int k_delay_deep_ms = 150;  ///< 多出這麼多：塞住了
  constexpr int k_pending_ms = 60;  ///< 還沒回來的 ping 比平常多等這麼久：塞住了，不等它回來才判斷
  constexpr milliseconds k_recut {250};
  constexpr milliseconds k_rebase {3000};  ///< 降到底這麼久，往返時間還是不變短：不是排隊，是線路變遠了
  constexpr std::int64_t k_relay_drop_bytes = 128 * 1024;  ///< relay_server.py 的寫入緩衝超過這麼多就丟
  constexpr int k_packet_bytes = 1400;  ///< 把「丟了幾個」換成位元組用的約略值

  /// 這一場的兩段哪一段走 WebSocket
  struct legs_t {
    bool host_ws = false;  ///< host→relay（看得到自己的送出佇列）
    bool client_ws = false;  ///< relay→client（client 在 SDP 裡說的；舊 client 不會說，當成不知道＝false）

    bool any() const {
      return host_ws || client_ws;
    }

    bool all_tcp() const {
      return host_ws && client_ws;
    }

    bool operator==(const legs_t &) const = default;
  };

  /// 每次取樣的輸入（累計值都只增不減）
  struct sample_t {
    bool queue_valid = false;  ///< host 這一段是 WebSocket，下面兩個才有意義
    int oldest_ms = 0;  ///< 還沒交給系統的封包裡最舊的等了多久（relay_txq::backlog_t）
    std::uint64_t dropped = 0;  ///< 累計：自己的佇列塞住而丟掉的封包
    std::uint64_t tunnel_bytes = 0;  ///< 累計：送進隧道的位元組（影像＋FEC＋聲音＋控制）
    std::uint64_t video_bytes = 0;  ///< 累計：編碼器產出的位元組
    std::uint64_t picture_bytes = 0;  ///< 累計：其中有新畫面的幀（擷取端給了時間戳；重編上一張的重複幀沒有）
    std::uint64_t picture_frames = 0;  ///< 累計：有新畫面的幀有幾張
    bool rtt_valid = false;
    int rtt_ms = 0;  ///< ENet 平滑過的往返時間
    std::uint32_t rtt_ack = 0;  ///< 最近一次 ack 的時刻；變了＝有新的一筆
    int rtt_age_ms = 0;  ///< 距離那次 ack 多久
  };

  enum class event_e {
    none,
    climb,  ///< 一輪乾淨：加 25%
    probe,  ///< 在塞車點附近往上探
    resume,  ///< 排空了：回到量到的容量的八成五
    cut_queue,  ///< 自己的佇列卡住
    cut_drop,  ///< 自己的佇列已經丟了
    cut_delay,  ///< 往返時間變長
    cut_stuck,  ///< 小降之後還是沒有變短
    cut_loss,  ///< client 回報缺包，而且是 relay 那一段丟的
    rebase,  ///< 往返時間本來就變長了（換路），重新取基準
  };

  constexpr const char *event_name(event_e e) {
    switch (e) {
      case event_e::none:
        return "none";
      case event_e::climb:
        return "climb";
      case event_e::probe:
        return "probe";
      case event_e::resume:
        return "resume";
      case event_e::cut_queue:
        return "cut-queue";
      case event_e::cut_drop:
        return "cut-drop";
      case event_e::cut_delay:
        return "cut-delay";
      case event_e::cut_stuck:
        return "cut-stuck";
      case event_e::cut_loss:
        return "cut-loss";
      case event_e::rebase:
        return "rebase";
    }
    return "?";
  }

  /// 影像封包的 FEC 怎麼送
  enum class fec_e : int {
    unchanged = 0,  ///< 照平常（自適應百分比、每幀至少 2 個 parity）
    light,  ///< 設定的百分比、每幀至少 1 個
    off,  ///< 不送
  };

  /**
   * @brief 把 ENet 平滑過的往返時間還原成這一個 ack 的原始值（誤差 ±4 ms）。
   * ENet 每個 ack 往樣本走 (差＋7)/8（protocol.c），剛開始排隊時要好幾個 ack 才看得出來；取樣夠密，相鄰兩次讀值之間只有一個 ack。
   * 一個 ack 最多只能往下 1/8：降得更多＝換了一條控制連線，或中間不只一個 ack，直接用讀到的值。
   */
  constexpr int raw_rtt_ms(int prev_smoothed, int smoothed) {
    const int step = smoothed - prev_smoothed;
    if (step == 0 || -step * 8 > prev_smoothed + 7) {
      return smoothed;
    }
    const int raw = prev_smoothed + step * 8 + (step > 0 ? -4 : 4);
    return raw > 0 ? raw : 0;
  }

  /// 10 秒一行的統計
  struct stats_t {
    int oldest_max_ms = 0;
    int delay_max_ms = 0;
    std::uint64_t host_dropped = 0;  ///< 自己的佇列丟的
    int client_lost = 0;  ///< client 回報、扣掉自己佇列丟的
    int cuts = 0;
    int deep_cuts = 0;  ///< 其中降到底的
    int used_pct = 0;  ///< 編碼器整體用了設定值的幾成（含重複幀）
    int picture_fps = 0;  ///< 每秒幾張新畫面；0＝擷取端不給時間戳，或畫面完全靜止
    int fill_pct = 0;  ///< 每張新畫面用了它那份預算的幾成
    int light_rounds = 0;  ///< 線路乾淨、卻因為畫面用不到這個碼率而沒加碼的有幾輪
  };

  struct options_t {
    int ceiling_kbps = 0;  ///< 使用者要的碼率（編碼器的份額）
    int start_kbps = k_start_kbps;
    bool fixed = false;  ///< 使用者關掉自動碼率
    /// 編碼器改碼率要整個重建（AMF／MediaFoundation／VAAPI／Vulkan／VideoToolbox、QuickSync 的 AV1）：每次一張關鍵幀，QuickSync 實測畫面停 0.3～2.5 秒。一直調的話，重建造成的停格比塞車還多：
    /// 碼率釘在起跑值，只套用 FEC 的規則
    bool pinned = false;
    int fps = 60;
  };

  /// 不是執行緒安全的：呼叫端自己序列化（stream.cpp 放在 video.abrMutex 底下）
  class controller_t {
  public:
    /// 開始（或載體變了重新開始）
    void begin(legs_t legs, const options_t &o, clock::time_point now) {
      *this = controller_t {};
      legs_ = legs;
      fixed_ = o.fixed;
      const int fps = std::clamp(o.fps, 10, 240);
      fps_ = fps;
      frame_ms_ = 1000 / fps;
      parity_kbps_ = fps * k_packet_bytes * 8 / 1000;
      ceiling_ = std::max(1, o.ceiling_kbps);
      floor_ = std::min(k_floor_kbps, ceiling_);
      kbps_ = std::clamp(o.start_kbps, floor_, ceiling_);
      if (o.pinned) {
        ceiling_ = floor_ = kbps_;
      }
      round_at_ = now;
    }

    bool active() const {
      return legs_.any();
    }

    const legs_t &legs() const {
      return legs_;
    }

    /// 現在該用的編碼碼率
    int kbps() const {
      return kbps_;
    }

    int ceiling_kbps() const {
      return ceiling_;
    }

    /// 記住的塞車點；0＝沒有
    int point_kbps() const {
      return point_;
    }

    /// 最近一筆往返時間比平常多多少
    int delay_ms() const {
      return delay_[0];
    }

    /// 還沒回來的 ping 比平常多等了多久。由它觸發降碼時還沒有新的往返時間，log 要印這個，不然看到的是 +0 ms
    int pending_now_ms() const {
      return pending_ms(prev_);
    }

    int rtt_base_ms() const {
      return std::max(0, base_);
    }

    /**
     * @brief 影像的 FEC。TCP 不會掉單一封包，parity 在低碼率時卻佔掉一半的線（每幀至少 2 個，跟資料差不多多）。
     * 兩段都是 TCP，或正在排空：不送。另一段是 UDP：平常留 1 個，最近一分鐘真的量到隨機丟包才照平常的送；
     * 線很窄時一個就佔掉三分之一以上，沒有隨機丟包就不送。
     */
    fec_e fec(clock::time_point now) const {
      if (!active()) {
        return fec_e::unchanged;
      }
      if (draining_ && deep_) {
        return fec_e::off;
      }
      return fec_at(point_, now);
    }

    stats_t take_stats() {
      stats_t s = stats_;
      if (budget_bits_ > 0) {
        s.used_pct = (int) ((std::int64_t) (prev_.video_bytes - logged_.video_bytes) * 800 / budget_bits_);
      }
      if (log_ms_ > 0) {
        s.picture_fps = (int) ((std::int64_t) (prev_.picture_frames - logged_.picture_frames) * 1000 / log_ms_);
      }
      if (picture_budget_bits_ > 0) {
        s.fill_pct = (int) ((std::int64_t) (prev_.picture_bytes - logged_.picture_bytes) * 800 / picture_budget_bits_);
      }
      stats_ = {};
      logged_ = prev_;
      budget_bits_ = picture_budget_bits_ = log_ms_ = 0;
      return s;
    }

    /// 控制連線換了一條（ENet 重連或接手）：往返時間要從頭量，碼率與塞車點照舊
    void on_new_connection() {
      base_ = -1;
      delay_ = {};
      est_open_ = false;
    }

    /// 每 k_tick 呼叫一次
    event_e tick(const sample_t &s, clock::time_point now) {
      if (!active()) {
        return event_e::none;
      }
      if (!have_) {
        have_ = true;
        prev_ = logged_ = s;
        prev_at_ = fill_at_ = now;
        start_round(s, now);
      }
      hist_[hist_n_++ % hist_.size()] = {now, s.tunnel_bytes, s.video_bytes};
      const std::int64_t tick_ms = std::chrono::duration_cast<milliseconds>(now - prev_at_).count();
      prev_at_ = now;
      log_ms_ += tick_ms;
      budget_bits_ += tick_ms * kbps_;
      picture_budget_bits_ += (std::int64_t) (s.picture_frames - prev_.picture_frames) * kbps_ * 1000 / fps_;
      const bool fresh = track_rtt(s, now);

      const std::uint64_t new_drops = s.queue_valid && s.dropped > prev_.dropped ? s.dropped - prev_.dropped : 0;
      const int age = s.queue_valid ? s.oldest_ms : 0;
      own_drops_ += new_drops;
      lost_packets_ += (std::int64_t) new_drops;
      stats_.host_dropped += new_drops;
      stats_.oldest_max_ms = std::max(stats_.oldest_max_ms, age);

      const int pending = pending_ms(s);
      const int d2 = std::min(delay_[0], delay_[1]);  // 取連續幾筆裡最小的：抖動是偶爾一筆高，排隊是每一筆都高
      const int mild = mild_ms();
      const int hold = hold_ms(mild);

      event_e jam = event_e::none;  // 已經塞住
      if (new_drops > 0) {
        jam = event_e::cut_drop;
      } else if (age >= k_age_cut_now_ms || (age >= k_age_cut_ms && prev_.oldest_ms >= k_age_cut_ms)) {
        jam = event_e::cut_queue;
      } else if (pending >= pending_limit_ms() || d2 >= std::max(k_delay_deep_ms, mild * 2)) {
        jam = event_e::cut_delay;
      }
      // 剛開始排隊：連三筆都高，或一筆比一筆高
      const bool building = std::min(d2, delay_[2]) >= mild || (delay_[0] >= mild && delay_[0] > delay_[1] && delay_[1] * 2 >= mild);

      event_e ev = event_e::none;
      if (!draining_) {
        if (jam != event_e::none) {
          ev = cut(jam, true, s, now);
        } else if (building) {
          ev = cut(event_e::cut_delay, false, s, now);
        } else if (!s.rtt_valid || age >= k_age_clean_ms || d2 >= hold || pending >= k_delay_mild_ms) {
          dirty_ = true;
        } else if (now - round_at_ >= (fixed_ ? k_round_fixed : k_round)) {
          ev = end_round(s, now);
        }
      } else if (!deep_ && jam != event_e::none && now - cut_at_ >= k_recut) {
        ev = cut(jam, true, s, now);
      } else if (fresh && after_cut_) {
        // 降下來之後才送出的 ping 回來了：不再排隊＝排空；還在排而且沒有變短＝這一刀不夠，再小降一次；
        // 明顯變長才降到底（每次往上探失敗都降到底的話，畫面會閃一下糊）
        if (delay_[0] < std::max(hold, hold_ms(k_delay_mild_ms)) && age < k_age_clean_ms) {
          ev = resume(s, now);
        } else if (kbps_ > floor_ && delay_[0] * 10 >= cut_delay_ * 9) {
          ev = cut(event_e::cut_stuck, delay_[0] * 10 >= cut_delay_ * 13 + 100, s, now);
        } else {
          cut_delay_ = std::min(cut_delay_, delay_[0]);
          ev = check_rebase(s, now);
        }
      }
      prev_ = s;
      return ev;
    }

    /// 每一輪 client 回報（約 500 ms）：這段時間缺幾個封包。送了幾個由隧道位元組算（影像封包固定長度）
    event_e on_client_loss(int lost, clock::time_point now) {
      if (!active()) {
        return event_e::none;
      }
      const auto expected = (std::int64_t) (prev_.tunnel_bytes - reported_tunnel_) / k_packet_bytes;
      reported_tunnel_ = prev_.tunnel_bytes;
      // 自己的佇列丟掉的，client 也會回報（晚一輪）：已經處理過，不要算成後面那一段
      const std::uint64_t own = own_drops_prev_ + own_drops_;
      own_drops_prev_ = own_drops_;
      own_drops_ = 0;
      const int beyond = lost - (int) std::min<std::uint64_t>(own, 1u << 30);
      if (beyond <= 0) {
        heavy_ = 0;
        return event_e::none;
      }
      dirty_ = true;
      stats_.client_lost += beyond;
      // relay 要積滿 128 KB 才丟。兩段都是 TCP 時只有它會丟；有一段是 UDP 時，排隊時間夠長才算它的，否則是無線的隨機丟包
      const bool relay_full = legs_.all_tcp() || (legs_.client_ws && std::min(delay_[0], delay_[1]) * 2 >= relay_full_ms());
      if (relay_full) {
        lost_packets_ += beyond;
        if (have_cut_ && now - cut_at_ < milliseconds(700 + std::max(0, base_))) {
          return event_e::none;  // 這一輪累積的多半是降之前丟的
        }
        return cut(event_e::cut_loss, true, prev_, now);
      }
      random_loss_ = true;
      random_loss_at_ = now;
      // 沒有排隊卻一直丟一成以上：線路上有人直接丟（限速器），降一點
      heavy_ = expected > 0 && beyond * 8 >= expected ? heavy_ + 1 : 0;
      if (heavy_ < 2 || draining_) {
        return event_e::none;
      }
      heavy_ = 0;
      return cut(event_e::cut_loss, false, prev_, now);
    }

  private:
    fec_e fec_at(int point, clock::time_point now) const {
      if (legs_.all_tcp()) {
        return fec_e::off;
      }
      const bool narrow = point > 0 && point < 2 * parity_kbps_;
      if (!random_loss_ || now - random_loss_at_ >= std::chrono::seconds(60)) {
        return narrow ? fec_e::off : fec_e::light;
      }
      return narrow || kbps_ < k_start_kbps ? fec_e::light : fec_e::unchanged;
    }

    /// 排空時不送 FEC，那時量到的容量要扣掉恢復後 FEC 會佔的量，不然一恢復又塞
    int after_fec(int kbps, clock::time_point now) const {
      if (kbps <= 0 || !deep_) {
        return kbps;
      }
      const int with_fec = std::max(floor_, kbps - std::max(parity_kbps_, kbps / 10));
      return fec_at(with_fec, now) == fec_e::off ? kbps : with_fec;
    }

    struct hist_t {
      clock::time_point t {};
      std::uint64_t tunnel = 0;
      std::uint64_t video = 0;
    };

    /// 照目前送的量，relay 的寫入緩衝裝滿要多久
    int relay_full_ms() const {
      return (int) std::min<std::int64_t>(5000, k_relay_drop_bytes * 8 / std::max(500, tunnel_kbps_));
    }

    /// 排隊多久算「開始塞」。relay 看位元組丟，碼率越高能排的時間越短；無線抖動大的線路跟著放寬；
    /// 一幀的封包一起進佇列，剛好排在一幀後面的 ping 本來就會多等最多一個幀間隔
    int mild_ms() const {
      const int m = legs_.client_ws ? std::clamp(relay_full_ms() * 35 / 100, 15, k_delay_mild_ms) : k_delay_mild_ms;
      return std::max({m, 8 + noise_x16_ / 4, frame_ms_ * 3 / 2 + 8});
    }

    /// 排隊多久就先不加碼
    int hold_ms(int mild) const {
      return std::max({mild * 45 / 100, noise_x16_ * 3 / 16, frame_ms_ * 11 / 10});
    }

    int pending_ms(const sample_t &s) const {
      return s.rtt_valid && base_ >= 0 ? std::max(0, s.rtt_age_ms - k_ping_ms - 30 - base_) : 0;
    }

    /// UDP 那一段掉一個 ping，ENet 最慢 2 倍往返時間後重送：量到過隨機丟包的線路要把它排除
    int pending_limit_ms() const {
      return random_loss_ ? std::max(k_delay_deep_ms, 2 * base_ + 80) : k_pending_ms;
    }

    void start_round(const sample_t &s, clock::time_point now) {
      const auto span = std::chrono::duration_cast<milliseconds>(now - round_at_).count();
      if (span >= 200) {
        tunnel_kbps_ = (int) ((std::int64_t) (s.tunnel_bytes - round_tunnel_) * 8 / span);
      }
      round_at_ = now;
      round_video_ = s.video_bytes;
      round_picture_bytes_ = s.picture_bytes;
      round_pictures_ = s.picture_frames;
      round_tunnel_ = s.tunnel_bytes;
      dirty_ = false;
    }

    /// t 那一刻的累計位元組（最近約 2.5 秒內；更早就用最舊的一筆）
    hist_t at(clock::time_point t) const {
      const std::size_t n = std::min(hist_n_, hist_.size());
      hist_t best = hist_[(hist_n_ - n) % hist_.size()];
      for (std::size_t i = 0; i < n; ++i) {
        const auto &h = hist_[(hist_n_ - 1 - i) % hist_.size()];
        if (h.t <= t) {
          return h;
        }
        best = h;
      }
      return best;
    }

    /// 有新的 ack 就更新基準與排隊時間；回傳有沒有新的
    bool track_rtt(const sample_t &s, clock::time_point now) {
      if (!s.rtt_valid || (s.rtt_ack == prev_.rtt_ack && base_ >= 0)) {
        return false;
      }
      const bool first = base_ < 0;
      const int raw = first ? s.rtt_ms : raw_rtt_ms(rtt_prev_, s.rtt_ms);
      rtt_prev_ = s.rtt_ms;
      // 基準＝最近 30～60 秒的最小值（兩段輪換）：久到蓋得住一次塞車，又會跟著線路變
      if (first || now - base_at_ >= std::chrono::seconds(30)) {
        base_old_ = first ? raw : base_cur_;
        base_cur_ = raw;
        base_at_ = now;
      } else {
        base_cur_ = std::min(base_cur_, raw);
      }
      base_ = std::min(base_old_, base_cur_);
      const int d = std::max(0, raw - base_);
      if (!first && !draining_ && d < 80 && delay_[0] < 80) {
        noise_x16_ += std::abs(d - delay_[0]) - noise_x16_ / 16;
      }
      delay_ = {d, delay_[0], delay_[1]};
      stats_.delay_max_ms = std::max(stats_.delay_max_ms, d);
      const auto sent_at = now - milliseconds(s.rtt_age_ms + raw);
      after_cut_ = draining_ && sent_at >= cut_at_;
      measure(d, sent_at);
      return true;
    }

    /**
     * @brief 用排隊時間量容量。佇列沒空過的期間，兩個 ping（送出時刻 s0、s1，各排了 d0、d1）之間送進去的位元組 B 滿足
     *        B ÷ 容量 ＝ (s1 − s0) ＋ (d1 − d0)。
     * 看的是整條路（host 的核心緩衝、relay、兩段網路都在內），所以看不到佇列的那一段也量得出來。
     * 第二個 ping 已經不用排隊（佇列在中間空了）時，同一個式子給的是容量的下限。
     */
    void measure(int d, clock::time_point sent_at) {
      const hist_t h = at(sent_at);
      const bool queued = d >= std::max({12, 4 + noise_x16_ / 8, frame_ms_});
      if (!est_open_) {
        if (queued) {
          est_open_ = true;
          est_ = 0;
          bound_ = 0;
          est0_ = {sent_at, h.tunnel, h.video};
          est0_delay_ = d;
        }
        return;
      }
      if (queued) {
        if (const int k = solve(h, sent_at, d, milliseconds(250)); k > 0) {
          est_ = k;
        }
        return;
      }
      if (draining_ && est_ == 0) {
        bound_ = solve(h, sent_at, d, milliseconds(100));
      }
      est_open_ = false;
    }

    /// 換算成編碼器的設定值：扣掉同一段時間裡不是影像的量（FEC、標頭、聲音）與丟掉的（沒有佔用那條線），
    /// 再除以編碼器多送的倍數——不除的話，多送一兩成的編碼器回到八成五還是塞，會一直反覆
    int solve(const hist_t &h, clock::time_point sent_at, int d, milliseconds least) const {
      const auto span = std::chrono::duration_cast<milliseconds>(sent_at - est0_.t).count();
      const auto busy = span + (d - est0_delay_);
      if (span < least.count() || busy <= 50) {
        return 0;
      }
      const auto sent = (std::int64_t) (h.tunnel - est0_.tunnel);
      const auto other = sent - (std::int64_t) (h.video - est0_.video);
      const auto through = std::max<std::int64_t>(sent / 10, sent - lost_packets_ * k_packet_bytes);
      return (int) std::clamp<std::int64_t>((through * 8 / busy - other * 8 / span) * 100 / gain_x100_, floor_, ceiling_);
    }

    /// deep＝已經塞住：降到底排空；否則小降
    event_e cut(event_e why, bool deep, const sample_t &s, clock::time_point now) {
      const int before = kbps_;
      if (deep) {
        kbps_ = floor_;
      } else {
        // 這一次排隊還在量的容量才能用；上一次留下的可能是別的線路狀況
        const bool measured = est_open_ && est_ > 0;
        kbps_ = std::max(floor_, measured ? std::min(before * 90 / 100, est_ * k_after_pct / 100) : before * 80 / 100);
      }
      if (!draining_) {
        peak_ = before;
        est_ = 0;
        bound_ = 0;
        est_open_ = false;
        lost_packets_ = 0;
      }
      draining_ = true;
      deep_ = deep;
      after_cut_ = false;
      have_cut_ = true;
      cut_at_ = now;
      cut_delay_ = std::max(delay_[0], 1);
      ++stats_.cuts;
      stats_.deep_cuts += deep;
      start_round(s, now);
      dirty_ = true;
      return kbps_ < before ? why : event_e::none;
    }

    event_e resume(const sample_t &s, clock::time_point now) {
      const int before = kbps_;
      const int old_point = point_;
      int to = 0;
      est_ = after_fec(est_, now);
      bound_ = after_fec(bound_, now);
      if (est_ > 0) {
        point_ = est_;
        to = est_ * k_after_pct / 100;
      } else if (deep_) {
        // 排得很快，沒有兩個都排到隊的 ping：用下限，夾在塞住前的 50%～85%。下限本身就有塞住前的九成＝只是線路停了一下，
        // 不是容量變小，塞車點不動
        to = std::clamp(bound_ * 90 / 100, peak_ * k_blind_pct / 100, peak_ * k_after_pct / 100);
        point_ = bound_ * 10 >= peak_ * 9 ? old_point : peak_;
      } else {
        point_ = peak_;
      }
      const bool same_place = old_point > 0 && point_ * 10 >= old_point * 8 && point_ * 10 <= old_point * 12;
      probe_wait_ = same_place ? std::min(probe_wait_ * 2, k_probe_wait_max) : k_probe_wait_min;
      probe_at_ = now + probe_wait_;
      draining_ = false;
      kbps_ = std::clamp(to, kbps_, std::max(kbps_, peak_));
      start_round(s, now);
      return kbps_ > before ? event_e::resume : event_e::none;
    }

    /// 已經降到底，往返時間還是沒有變短：那不是排隊，是線路本身變遠了（換路）。重新取基準，從目前的碼率爬
    event_e check_rebase(const sample_t &s, clock::time_point now) {
      if (kbps_ > floor_) {
        return event_e::none;
      }
      if (rebase_at_ <= cut_at_) {
        rebase_at_ = now;
        rebase_delay_ = delay_[0];
        return event_e::none;
      }
      if (now - rebase_at_ < k_rebase) {
        return event_e::none;
      }
      const bool flat = delay_[0] * 100 >= rebase_delay_ * 85 && s.oldest_ms < k_age_clean_ms;
      rebase_at_ = now;
      rebase_delay_ = delay_[0];
      if (!flat) {
        return event_e::none;
      }
      base_ += std::min({delay_[0], delay_[1], delay_[2]});
      base_cur_ = base_old_ = base_;
      base_at_ = now;
      delay_ = {};
      est_open_ = false;
      draining_ = false;
      start_round(s, now);
      return event_e::rebase;
    }

    /**
     * @brief 這一輪的畫面是不是真的在用目前的碼率（用得上才值得加）。
     * 只看有新畫面的幀：重複幀幾乎沒有內容，NVENC 的 VBV 又只有約一幀，新畫面拿不到重複幀省下來的份額。
     * 擷取端不給時間戳時（Linux 的 NvFBC）、或它照固定頻率取、每張都蓋時間戳（KMS、X11）時分不出來，
     * 就靠「跟這一場平常的用量比」：一直都只用一半＝編碼器就是這樣，可以加；忽高忽低＝低的那幾輪是畫面靜下來，不加。
     */
    bool wants_more(const sample_t &s, int sent_pct, clock::time_point now) {
      const auto frames = (std::int64_t) (s.picture_frames - round_pictures_);
      const int fill = frames > 0 ? (int) std::min<std::int64_t>(100, (std::int64_t) (s.picture_bytes - round_picture_bytes_) * 8 * fps_ / (frames * kbps_ * 10)) :
                                    std::min(100, sent_pct);
      const int sent = std::min(100, sent_pct);
      fill_cur_ = std::max(fill_cur_, fill);
      sent_cur_ = std::max(sent_cur_, sent);
      const int usual = std::max(fill_cur_, fill_old_);
      const int usual_sent = std::max(sent_cur_, sent_old_);
      if (now - fill_at_ >= k_fill_window) {
        fill_at_ = now;
        fill_old_ = fill_cur_;
        sent_old_ = sent_cur_;
        fill_cur_ = sent_cur_ = 0;
      }
      return sent >= std::max(k_sent_min_pct, usual_sent * k_sent_of_usual_pct / 100) && fill >= std::max(k_fill_min_pct, usual * k_fill_of_usual_pct / 100);
    }

    event_e end_round(const sample_t &s, clock::time_point now) {
      const bool dirty = dirty_;
      const auto span = std::chrono::duration_cast<milliseconds>(now - round_at_).count();
      const std::int64_t used = (std::int64_t) (s.video_bytes - round_video_) * 8 / std::max<std::int64_t>(1, span);
      const int sent_pct = (int) std::min<std::int64_t>(1000, used * 100 / kbps_);
      const bool used_up = wants_more(s, sent_pct, now);
      if (used_up) {
        gain_x100_ += (std::clamp(sent_pct, 100, 150) - gain_x100_) / 2;
      }
      start_round(s, now);
      if (dirty || kbps_ >= ceiling_) {
        return event_e::none;
      }
      if (!used_up) {
        ++stats_.light_rounds;
        return event_e::none;
      }
      const int fast_to = point_ * k_near_pct / 100;
      if (point_ <= 0 || kbps_ < fast_to) {
        int next = kbps_ + std::min(kbps_ * k_climb_pct / 100, legs_.client_ws ? k_climb_max_kbps : k_climb_max_host_kbps);
        if (point_ > 0) {
          next = std::min(next, fast_to);
        }
        kbps_ = std::min(next, ceiling_);
        return event_e::climb;
      }
      if (now < probe_at_) {
        return event_e::none;
      }
      kbps_ = std::min(kbps_ + std::max(kbps_ * k_probe_pct / 100, 50), ceiling_);
      if (kbps_ * 100 > point_ * (100 + k_probe_pct)) {
        if (sent_pct >= k_sent_proof_pct) {
          point_ = 0;  // 過了以前塞住的地方還是乾淨：容量變大了，改回快爬
          probe_wait_ = k_probe_wait_min;
        } else {
          // 設定值過了，實際送的量還沒有（一半是重複幀）：不能證明容量變大。塞車點跟著往上挪，一步一步慢慢試
          point_ = kbps_;
          probe_at_ = now + probe_wait_;
        }
      }
      return event_e::probe;
    }

    legs_t legs_ {};
    bool fixed_ = false;
    bool have_ = false;
    int fps_ = 60;
    int frame_ms_ = 16;
    int parity_kbps_ = 0;  ///< 每幀一個 parity 佔多少
    int ceiling_ = 0;
    int floor_ = 0;
    int kbps_ = 0;

    int point_ = 0;
    milliseconds probe_wait_ {k_probe_wait_min};
    clock::time_point probe_at_ {};

    clock::time_point round_at_ {};
    std::uint64_t round_video_ = 0;
    std::uint64_t round_tunnel_ = 0;
    std::uint64_t round_picture_bytes_ = 0;
    std::uint64_t round_pictures_ = 0;
    int fill_cur_ = 0;  ///< 這個區間裡用得最滿的一輪
    int fill_old_ = k_fill_usual_start_pct;  ///< 上一個區間的
    int sent_cur_ = 0;  ///< 同上，整輪送的量（含重複幀）
    int sent_old_ = 0;
    clock::time_point fill_at_ {};
    int tunnel_kbps_ = 0;  ///< 上一輪隧道實際送的量
    bool dirty_ = false;
    int gain_x100_ = 100;  ///< 編碼器實際產出是設定值的百分之幾（只記超出的部分）

    bool draining_ = false;
    bool deep_ = false;
    bool after_cut_ = false;  ///< 最近一筆往返時間的 ping 是降碼之後才送出的
    bool have_cut_ = false;
    clock::time_point cut_at_ {};
    int cut_delay_ = 0;
    int peak_ = 0;  ///< 塞住前的碼率
    clock::time_point rebase_at_ {};
    int rebase_delay_ = 0;

    std::uint64_t own_drops_ = 0;
    std::uint64_t own_drops_prev_ = 0;
    std::int64_t lost_packets_ = 0;  ///< 這一次塞車丟了幾個（兩段合計）
    std::uint64_t reported_tunnel_ = 0;  ///< 上一次 client 回報時的隧道位元組
    bool random_loss_ = false;
    clock::time_point random_loss_at_ {};
    int heavy_ = 0;

    int rtt_prev_ = 0;
    int base_ = -1;  ///< −1＝還沒有
    int base_cur_ = 0;
    int base_old_ = 0;
    clock::time_point base_at_ {};
    std::array<int, 3> delay_ {};  ///< 最近三筆往返時間比基準多多少（[0] 最新）
    int noise_x16_ = 0;  ///< 相鄰兩筆平均差多少（×16）：線路的抖動

    bool est_open_ = false;  ///< 正在量（第一個排到隊的 ping 記在 est0_）
    hist_t est0_ {};
    int est0_delay_ = 0;
    int est_ = 0;  ///< 量到的容量（換算成編碼器的碼率）；0＝沒量到
    int bound_ = 0;  ///< 只量到下限

    std::array<hist_t, 128> hist_ {};  ///< 約 2.5 秒：往返時間要回來才知道 ping 是什麼時候送的
    std::size_t hist_n_ = 0;
    sample_t prev_ {};
    clock::time_point prev_at_ {};
    stats_t stats_ {};
    sample_t logged_ {};  ///< 上一行 log 那時的累計值
    std::int64_t log_ms_ = 0;
    std::int64_t budget_bits_ = 0;  ///< 這一行期間照設定值該產出多少
    std::int64_t picture_budget_bits_ = 0;  ///< 其中新畫面那幾張的份額
  };

}  // namespace relay_tunnel_rate
