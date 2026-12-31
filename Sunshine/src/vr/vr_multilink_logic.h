/**
 * @file src/vr/vr_multilink_logic.h
 * @brief VipleStream 2.0 §VR-MULTILINK：多連線的純邏輯（去重視窗、飽和偵測、故障注入、TLV 編解碼）。
 *
 * 只依賴標準函式庫與 VipleVr.h，單元測試直接 include（tests/unit/test_vr_multilink.cpp）。
 * socket、執行緒與加密在 vr_multilink.h／.cpp。
 *
 * 2026-10-06 的連線層實測（docs/steam_frame_client.md §8.7）決定了這裡的兩個規則：
 *   - 兩條連線共用頭盔的無線電，不是互相獨立：往一條送不動的鏈路硬送影像，會把另一條也拖垮
 *     （家用 Wi-Fi 送達率 99.8% → 91.5%）。所以鏈路送不動時要暫停在它上面送影像（saturation_t）。
 *   - Windows 對卡住的 Wi-Fi 網卡做阻塞式 UDP 送出，一次可以卡 10 秒。所以每條連線自己的佇列與
 *     執行緒、非阻塞送出、過期就丟。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

namespace vr::multilink {
  constexpr int kMaxLinks = VIPLE_VR_LINK_MAX;

  /**
   * @brief DATA 訊息的去重與防重放：64 格滑動視窗。同一則訊息在每條連線各送一份、seq 相同，
   *        先到的那份被接受，其餘（以及重放的舊封包）被擋掉。
   *
   * fresh() 不改狀態：必須在解密成功之後才 mark()，否則偽造的封包可以毒化視窗。
   */
  struct replay_window_t {
    uint32_t top = 0;
    uint64_t bits = 0;
    bool any = false;

    bool fresh(uint32_t seq) const {
      if (!any) {
        return true;
      }
      const int32_t d = (int32_t) (seq - top);
      if (d > 0) {
        return true;
      }
      if (d <= -64) {
        return false;
      }
      return !(bits & (1ull << (-d)));
    }

    void mark(uint32_t seq) {
      if (!any) {
        any = true;
        top = seq;
        bits = 1;
        return;
      }
      const int32_t d = (int32_t) (seq - top);
      if (d > 0) {
        bits = d >= 64 ? 0 : bits << d;
        bits |= 1;
        top = seq;
      } else if (d > -64) {
        bits |= 1ull << (-d);
      }
    }
  };

  /**
   * @brief 送出飽和偵測。每個影像批次回報一次「在期限內送完了沒」；1 s 視窗內至少 24 個批次、
   *        其中 40% 以上沒送完，就建議暫停在這條連線送影像（all：第一次 2 s，連續發生時加倍到 30 s，
   *        健康滿 10 s 後退避歸零；auto：退回探測，由量測決定何時恢復）。暫停期間連線仍保持
   *        （ping、追蹤、音訊照送）。
   *
   * 門檻來自 2026-10-07 在遊玩位置的實測：適配器那條每秒約有一次 50～100 ms（偶爾 150～200 ms）的停頓，
   * 停頓時送出會卡住、那段時間的批次會過期，但它整體送達 99.98%，是兩條裡比較好的一條——這種「短停頓」
   * 不能判成送不動（1 s 裡過期的不到 25%）。真的送不動的鏈路（另一個位置：PHY 只有 17～50 Mbps）
   * 幾乎每一批都送不完，1 s 內就會被判定。
   *
   * 只在這條連線的送出執行緒呼叫。是否真的暫停由呼叫端決定（最後一條可用的連線不暫停）。
   */
  struct saturation_t {
    using clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kWindow {1000};
    static constexpr int kMinBatches = 24;
    static constexpr int kBadPct = 40;
    static constexpr std::chrono::milliseconds kHoldMin {2000};
    static constexpr std::chrono::milliseconds kHoldMax {30000};
    static constexpr std::chrono::milliseconds kHealthyReset {10000};

    clock::time_point win_start {};
    int ok = 0;
    int bad = 0;
    std::chrono::milliseconds hold {0};
    clock::time_point healthy_since {};
    bool healthy = false;
    int last_ok_pct = 100;  ///< 上一個結算視窗裡「期限內送完」的批次比例

    /// @return true＝這個視窗判定為飽和（建議暫停）。呼叫端決定暫停時再呼叫 next_hold()。
    bool report(bool sent_ok, clock::time_point now) {
      if (win_start == clock::time_point {}) {
        win_start = now;
      }
      (sent_ok ? ok : bad)++;
      if (now - win_start < kWindow) {
        return false;
      }
      const int total = ok + bad;
      last_ok_pct = total > 0 ? ok * 100 / total : 100;
      const bool saturated = total >= kMinBatches && bad * 100 >= total * kBadPct;
      if (saturated) {
        healthy = false;
      } else if (total >= kMinBatches) {
        if (!healthy) {
          healthy = true;
          healthy_since = win_start;
        } else if (now - healthy_since >= kHealthyReset) {
          hold = std::chrono::milliseconds {0};
        }
      }
      ok = bad = 0;
      win_start = now;
      return saturated;
    }

    /// 重新開始統計（連線剛從探測轉為送影像）：視窗與健康狀態歸零，退避時間保留。
    void restart() {
      win_start = clock::time_point {};
      ok = bad = 0;
      healthy = false;
      healthy_since = clock::time_point {};
    }

    /// 決定暫停時呼叫：回傳這次要暫停多久，並把下一次的時間加倍。
    std::chrono::milliseconds next_hold() {
      hold = hold.count() == 0 ? kHoldMin : std::min(hold * 2, kHoldMax);
      return hold;
    }
  };

  /**
   * @brief `vr_multilink = auto` 的恢復閘門。暫停送影像的連線每秒只送一批影像當探測；client 把這批封包到達的
   *        速率放在 PING 裡回報（burstSeq 每量到一次加一）。連續 kNeed 次新的量測都 ≥ 需求，才恢復在這條連線送影像。
   *
   * 只看「新的量測」：PING 每 250 ms 一個、探測每秒一批，同一個量測會被回報好幾次。
   * 只在 hub 的接收執行緒呼叫。
   */
  struct probe_gate_t {
    static constexpr int kNeed = 2;

    /// 上一次「夠快」之後又送了超過這麼多批探測、卻沒有新的夠快量測：那些探測沒量到（封包沒到齊），
    /// 之前的成績作廢。用「送了幾批探測」而不是時間來算，探測間隔怎麼變都成立；2＝容許回報晚一批。
    static constexpr uint32_t kMaxProbeGap = 2;

    /// 放行前探測封包至少要送到這個比例。到達速率只說明「到的那些封包來得多快」：鏈路在掉包時，到的那一半
    /// 照樣量得出很高的速率（2026-10-07 配戴實測：量到 151 Mbps 放行，一送影像就掉 46%）。
    static constexpr uint32_t kDelivPct = 85;
    static constexpr uint32_t kDelivMinPkts = 32;  ///< 送出不到這麼多就判不出比例，不擋

    uint8_t last_seq = 0;
    bool have_seq = false;
    int good = 0;
    uint32_t last_good_probe = 0;
    bool have_base = false;
    uint32_t tx0 = 0;
    uint32_t rx0 = 0;

    /// @param probes_sent server 到目前為止在這條連線送了幾批探測
    /// @param need_good 要連續幾次合格的量測（見 probe_need_good）
    /// @param tx_pkts／rx_pkts server 在這條連線累計送出的影像封包數、client 在 PING 回報的累計收到數（低 32 bit）
    /// @return true＝已經連續 need_good 次量到足夠的速率、成績還沒過期，而且這段探測期間的封包確實送到了
    bool on_report(uint8_t burst_seq, uint32_t burst_mbps, uint32_t need_mbps, uint32_t probes_sent = 0, int need_good = kNeed,
                   uint32_t tx_pkts = 0, uint32_t rx_pkts = 0) {
      if (!have_base) {
        have_base = true;
        tx0 = tx_pkts;
        rx0 = rx_pkts;
      }
      if (good > 0 && probes_sent - last_good_probe > kMaxProbeGap) {
        good = 0;  // 同一個 seq 被重複回報時也要檢查：不能拿很久以前的量測放行
      }
      if (have_seq && burst_seq == last_seq) {
        return good >= need_good;
      }
      have_seq = true;
      last_seq = burst_seq;
      if (burst_mbps >= need_mbps) {
        ++good;
        last_good_probe = probes_sent;
      } else {
        good = 0;
      }
      if (good >= need_good) {
        // 速率夠了，再看這段探測期間送出的封包有沒有到：沒到齊就從頭來（基準移到現在，下一輪只看之後的）
        const uint32_t dtx = tx_pkts - tx0;
        const uint32_t drx = rx_pkts - rx0;
        if (dtx >= kDelivMinPkts && (uint64_t) drx * 100 < (uint64_t) dtx * kDelivPct) {
          good = 0;
          tx0 = tx_pkts;
          rx0 = rx_pkts;
        }
      }
      return good >= need_good;
    }

    void reset() {
      good = 0;
      have_base = false;
    }

    /// 退回探測時用：歸零，並把「已看過的量測」對齊到當下，退回之前（還在送影像時）量到的那一筆不算
    void reset(uint8_t current_seq, uint32_t tx_pkts = 0, uint32_t rx_pkts = 0) {
      good = 0;
      have_seq = true;
      last_seq = current_seq;
      have_base = true;
      tx0 = tx_pkts;
      rx0 = rx_pkts;
    }
  };

  /// 一條連線剛放行不久（kQuickFail 內）就又被判送不動，算一次「放行失敗」：下一次要更多次連續合格的量測
  /// （2、4、8 次；探測每秒一批，最多多等約 8 秒），免得每隔幾秒就把畫面拖下去一次。撐過 kQuickFail 就歸零。
  constexpr int64_t kProbeQuickFailNs = 10'000'000'000;
  constexpr int kProbeMaxStrikes = 2;

  inline int probe_need_good(int strikes) {
    return probe_gate_t::kNeed << std::clamp(strikes, 0, kProbeMaxStrikes);
  }

  /// 探測中的連線等不到夠大的批次（每批不到 kProbeMinPkts 個封包、量不出速率）時，等多久就不量測直接開始送。
  constexpr int64_t kProbeBlindBaseNs = 2'000'000'000;

  /**
   * §VR-RADIO-BUDGET-STICKY-1214：「量不出速率就直接開始送」（盲目放行）的等待時間。
   *
   * 12-14 真頭盔 b3：§VR-RADIO-BUDGET 降到下限（80000，FEC 40% 時每份 27739）、控制器自己又降到 17～25 Mbps，
   * 每幀不到 32 個封包，探測一次也量不到；轉接器那條每次都在 2 s 後盲目放行、1～4 s 內又被判送不動（暫停 8 s），
   * 固定約 11 秒一輪、整場 14 次。盲目放行沒有設放行時刻，「剛放行就又送不動」的次數（strikes）不會累加，所以永遠不退避；
   * 每次放行那 1 秒又在同一顆無線電上丟包、把控制器再壓下去，碼率更低、更量不到，形成循環。
   * 改成：別條有送達率夠好的連線在送時，盲目放行的等待隨 strikes 拉長（2 → 8 → 32 s）；沒有別條可用時照舊 2 s（要靠它）。
   * 呼叫端在盲目放行時也要記放行時刻，快速失敗才會累加 strikes。
   */
  /**
   * §VR-RADIO-BUDGET-EVIDENCE-1214：放行後撐了 stint_ns 又被判送不動時，strikes 怎麼變。
   *
   * 原本撐過 kProbeQuickFailNs（10 s）就歸零。12-14 apon／apoff 逐筆對時間軸：轉接器那條每次放行撐 15～30 s 才失敗
   * （apon_s 11:10:17 → 11:10:32、11:11:20 → 11:11:46；apon_d2 11:35:11 → 11:35:41），一律歸零；盲目放行又剛好都接在這種
   * 失敗之後，所以每一行「could not be measured … (strikes N)」印的都是 0、等待永遠是 2 s——不是盲目放行沒記放行時刻
   * （2c70aff6 已補），是「撐 10～60 s 再失敗」被當成撐得夠久。改成：
   *   - 10 s 內失敗：+1（照舊）；
   *   - 10～60 s：不變（不加也不歸零：這種一兩輪就又送不動的，不算「好了」）；
   *   - 撐過 kProbeStrikeKeepNs（60 s）才歸零。
   */
  constexpr int64_t kProbeStrikeKeepNs = 60'000'000'000;

  inline int probe_strikes_after_fail(int strikes, int64_t stint_ns) {
    if (stint_ns >= 0 && stint_ns < kProbeQuickFailNs) {
      return std::min(strikes + 1, kProbeMaxStrikes);
    }
    if (stint_ns >= 0 && stint_ns < kProbeStrikeKeepNs) {
      return std::clamp(strikes, 0, kProbeMaxStrikes);
    }
    return 0;
  }

  inline int64_t probe_blind_wait_ns(int strikes, bool other_good) {
    if (!other_good) {
      return kProbeBlindBaseNs;
    }
    return kProbeBlindBaseNs << (2 * std::clamp(strikes, 0, kProbeMaxStrikes));
  }

  /**
   * @brief 影像位元率的近期峰值（保持 kHold）。恢復門檻要用它算：斷訊時 ABR 會把位元率砍到很低，
   *        拿那一刻的位元率當門檻（1.5 倍、最低 50 Mbps）等於沒有門檻，而鏈路一恢復 ABR 就把位元率拉回去。
   */
  struct peak_rate_t {
    static constexpr int64_t kHoldNs = 30'000'000'000;
    uint32_t peak = 0;
    int64_t at_ns = 0;

    uint32_t update(uint32_t mbps, int64_t now_ns) {
      if (mbps >= peak || now_ns - at_ns > kHoldNs) {
        peak = mbps;
        at_ns = now_ns;
      }
      return peak;
    }
  };

  /**
   * @brief §ML-PHANTOM-LOSS（2026-12-23）：2D 多連線場次裡，client 回報的「缺包」是不是只是兩條連線的到達順序。
   *
   * client 的缺包數＝目前收到的最大序號之前還沒到的封包數，幀一湊齊就把當下的數字送出來。兩條連線送同一份影像、其中一條
   * 掉得很兇時，那條漏過來的幾個封包會先到，好的那條還在路上的就被算成缺——其實一個都沒掉。實測（一條丟 80%）：好的那條
   * 10 秒送 13,974 個、收 13,978 個，主機每半秒卻收到 17～25 個缺包，碼率從 44 一路砍到 7.6 Mbps、FEC 升到 50%；
   * FEC 越高幀越早湊齊，誤算也越多，自己停不下來。
   *
   * 判斷：最近有兩條以上在送，而且在送的裡面最好的一條送達率 ≥ k_clean_pct ＝合起來不可能真的缺這麼多，當成沒有丟包。
   * 送達率約每秒結算一次，好的那條突然斷掉時會慢一秒知道，所以缺到 k_outage_pct 以上的視窗一律當真。
   * 單一連線、送達率不知道（流量太小）時不介入。呼叫者自己上鎖。
   */
  struct phantom_loss_t {
    static constexpr int k_clean_pct = 97;
    static constexpr int k_outage_pct = 30;
    /// 差的那條會在「活著」與「沒回應」之間跳；最近這麼久內有過兩條在送，視窗裡就還有它的封包
    static constexpr int64_t k_multi_memory_ns = 1'500'000'000;

    /**
     * @param sending 現在在送影像的連線數
     * @param best_pct 在送的連線裡最好的送達率（−1＝不知道）
     * @param lost 這個視窗回報的缺包數
     * @param sent 同一個視窗送出的封包數（一份，不是各條加總）
     * @return true＝不是真的丟包
     */
    bool update(int sending, int best_pct, int64_t lost, int64_t sent, int64_t now_ns) {
      if (sending >= 2) {
        multi_ns_ = now_ns;
        seen_ = true;
      }
      if (lost <= 0 || !seen_ || now_ns - multi_ns_ > k_multi_memory_ns || best_pct < k_clean_pct) {
        return false;
      }
      return sent > 0 && lost * 100 < sent * k_outage_pct;
    }

  private:
    int64_t multi_ns_ = 0;
    bool seen_ = false;
  };

  /**
   * @brief §ML-PHANTOM-LOSS：把主機自己丟掉的也算進一條連線的送達率。
   *
   * deliv_pct＝client 收到 ÷ 主機真的送出去的；佇列過期或塞滿而沒送出去的不在分母裡。好的那條若是主機網卡送不及，
   * deliv_pct 還是 100，真的缺包會被當成到達順序。這裡用最近 1～2 秒的送出與丟棄數打折。呼叫者自己上鎖。
   */
  struct local_drop_t {
    static constexpr int64_t k_window_ns = 1'000'000'000;

    /// @return 打折後的送達率；deliv_pct 不知道，或這條剛出現、還沒有比較的起點時回 −1
    int pct(int id, int deliv_pct, uint64_t tx, uint64_t drop, int64_t now_ns) {
      if (!valid_ || id != id_ || tx < cur_.tx || drop < cur_.drop) {
        valid_ = true;
        id_ = id;
        prev_ = cur_ = {tx, drop, now_ns};
        return -1;
      }
      if (now_ns - cur_.at >= k_window_ns) {
        prev_ = cur_;
        cur_ = {tx, drop, now_ns};
      }
      const uint64_t dt = tx - prev_.tx;
      const uint64_t dd = drop - prev_.drop;
      return deliv_pct < 0 || dt == 0 ? -1 : (int) ((uint64_t) deliv_pct * dt / (dt + dd));
    }

  private:
    struct mark_t {
      uint64_t tx = 0;
      uint64_t drop = 0;
      int64_t at = 0;
    };

    bool valid_ = false;
    int id_ = 0;
    mark_t prev_, cur_;
  };

  /**
   * @brief 一條連線的實際送達率：client 在 PING 回報的累計收到數 ÷ server 的累計送出數，約每秒結算一次。
   *        經路由器的那條連線，host 的網卡永遠送得出去，丟包發生在後面的 Wi-Fi——只有這個數字看得出來。
   *        pct＝-1 表示還不知道（剛建立、剛恢復，或這一秒幾乎沒送）。只在 hub 的接收執行緒呼叫。
   */
  struct delivery_t {
    uint64_t tx0 = 0;
    uint32_t rx0 = 0;
    int64_t t0 = 0;
    uint32_t c0 = 0;  ///< 上一次結算那個 PING 的 client 時戳（µs，低 32 bit）
    bool init = false;
    int pct = -1;

    /**
     * @param client_us PING 標頭的 client 時戳（µs）；0＝不知道，不校正
     *
     * §VR-UPLINK-DELAY（2026-12-22）：收到數是 client 送出 PING 那一刻的，送出數是 PING 到 host 這一刻的。上行突然慢 250 ms
     * 時，這一秒的收到數只涵蓋 client 的 0.75 秒，送達率變成 79%，影像其實全到了（回歸案例 V-2 就這樣被砍了三次碼率）。
     * 所以送出數按「client 經過的時間 ÷ host 經過的時間」縮放，兩邊比同樣長的一段。影像真的沒到時 client 的時間照走，照樣看得出來。
     */
    void on_ping(uint64_t tx_pkts, uint32_t client_rx_pkts, int64_t now_ns, uint32_t client_us = 0) {
      if (!init) {
        init = true;
        c0 = client_us;
        tx0 = tx_pkts;
        rx0 = client_rx_pkts;
        t0 = now_ns;
        return;
      }
      if (now_ns - t0 < 1'000'000'000) {
        return;
      }
      uint64_t dtx = tx_pkts - tx0;
      if (client_us != 0 && c0 != 0) {
        const double ratio = (double) (int32_t) (client_us - c0) * 1000.0 / (double) (now_ns - t0);
        // 差太多＝PING 亂序、client 換了時鐘或睡過：這一次不校正
        if (ratio >= 0.2 && ratio <= 5.0) {
          dtx = (uint64_t) ((double) dtx * ratio);
        }
      }
      c0 = client_us;
      // §REVIEW-1215 R027：不修——client 重建影像管線讓 rxPkts 歸零時這一秒會算成 100%；判重置的容許量沒有實測依據，
      // 定太小會把補包多收的封包當成重置（送達率變成不知道），要兩端實測才能動。recover_gate_t 的 drx 同理。
      const uint32_t drx = client_rx_pkts - rx0;  // 32 bit 繞回也正確
      pct = dtx >= 500 ? (int) std::min<uint64_t>(100, (uint64_t) drx * 100 / dtx) : -1;
      tx0 = tx_pkts;
      rx0 = client_rx_pkts;
      t0 = now_ns;
    }
  };

  /**
   * @brief §VR-UPLINK-DELAY（2026-12-22）：一條連線的上行比平常慢多少，以及往返時間扣掉這一段之後（＝影像方向那一半）是多少。
   *        PING 帶 client 的單調時戳，(host 收到的時刻 − client 時戳) 比這條連線看過的最低值多出來的就是上行排隊／延遲，不需要對時。
   *        「上行塞車」不是降影像碼率的理由：往返時間直接拿去判斷會誤砍。只在 hub 的接收執行緒呼叫。
   */
  struct uplink_delay_t {
    /// 最低值每秒往上放這麼多：吸收兩邊時鐘的漂移（100 ppm），又不會在上行持續塞幾分鐘時把它當成平常
    static constexpr double kFloorLeakMsPerS = 0.1;
    /// 多出來的量保留這麼久：PING 帶的往返時間是前一個 PONG 量的，上行剛恢復時還會報幾百毫秒的舊值
    static constexpr int64_t kHoldNs = 1'500'000'000;
    static constexpr double kResetMs = 5000.0;  ///< 多出這麼多＝client 的時鐘停過（休眠），重新開始

    bool init = false;
    uint32_t ref = 0;
    double floor_ms = 0.0;
    int64_t last_ns = 0;
    double hold_ms = 0.0;
    int64_t hold_at_ns = 0;
    double rtt_floor_ms = -1.0;

    void on_ping(uint32_t client_us, int64_t now_ns) {
      const uint32_t diff = (uint32_t) (now_ns / 1000) - client_us;
      const double rel_ms = init ? (double) (int32_t) (diff - ref) / 1000.0 : 0.0;
      if (!init || rel_ms - floor_ms > kResetMs) {
        *this = uplink_delay_t {};
        init = true;
        ref = diff;
        last_ns = now_ns;
        return;
      }
      floor_ms = std::min(rel_ms, floor_ms + kFloorLeakMsPerS * (double) std::max<int64_t>(0, now_ns - last_ns) / 1e9);
      last_ns = now_ns;
      const double ex = rel_ms - floor_ms;
      if (ex >= hold_ms || now_ns - hold_at_ns > kHoldNs) {
        hold_ms = ex;
        hold_at_ns = now_ns;
      }
    }

    double excess_ms() const { return hold_ms; }

    /// 往返時間（0.1 ms；−1＝不知道）扣掉上行多出來的部分，但不低於這條連線看過的最低往返時間——還沒反映上行延遲的舊值不可以扣成 0
    int down_rtt_ms10(int rtt_ms10) {
      if (rtt_ms10 < 0) {
        return -1;
      }
      const double rtt = rtt_ms10 / 10.0;
      if (rtt_floor_ms < 0.0 || rtt < rtt_floor_ms) {
        rtt_floor_ms = rtt;
      }
      return (int) (std::max(rtt_floor_ms, rtt - hold_ms) * 10.0 + 0.5);
    }
  };

  /// 恢復送影像需要量到的速率：目前影像位元率的 1.5 倍，至少 50 Mbps（位元率還沒量到時也適用）
  inline uint32_t probe_need_mbps(uint32_t video_mbps) {
    return std::max<uint32_t>(50, video_mbps + video_mbps / 2);
  }

  /**
   * @brief 開發用故障注入：`vr_multilink_fault = <linkId>:<on_ms>:<off_ms>[:<phase_ms>][,…]`。
   *        每個週期（on＋off）裡的 off 期間，這條連線的收與送全部丟棄，用來在單一網卡上模擬鏈路空檔。
   *        另一種項目 `r<linkId>:<mbps>`：把這條連線的影像送出限制在這個速率（逐封包排隊），模擬送不動的慢鏈路。
   *        `c:<on_ms>:<off_ms>[:<phase_ms>]`：off 期間 ENet 控制通道上的 VR 即時訊息（LOSS、LATCH、REFRESH_START）
   *        全部丟掉，模擬 session 位址那條鏈路變弱（連線上的資料報不受影響）。
   */
  struct fault_t {
    struct rule_t {
      int on_ms = 0;
      int off_ms = 0;
      int phase_ms = 0;

      bool blocked(int64_t now_ms) const {
        const int64_t period = (int64_t) on_ms + off_ms;
        if (period <= 0 || off_ms <= 0) {
          return false;
        }
        const int64_t t = (((now_ms + phase_ms) % period) + period) % period;
        return t >= on_ms;
      }
    };

    std::array<std::optional<rule_t>, kMaxLinks + 1> rules {};
    std::optional<rule_t> ctrl;  ///< c:… 規則（ENet 上的 VR 即時訊息）

    /// b<linkId>:<period_ms>:<pkts>：這條連線每隔 period_ms 連續掉 pkts 個影像封包（只算第一次送出的，補包不受影響）。
    /// 模擬 Wi-Fi 一次聚合框的損失——比 FEC 補得起來的多、又不到整幀
    struct burst_t {
      int period_ms = 0;
      int pkts = 0;
    };
    std::array<burst_t, kMaxLinks + 1> burst {};
    std::array<int, kMaxLinks + 1> rate_mbps {};  ///< 0＝不限速
    /// d<linkId>:<ms>，0＝不延遲：這條連線的每一批晚這麼久才送；§VR-REPAIR-RTT 起，這條連線收到的 C2S
    /// （NACK／LOSS／LATCH）也晚這麼久才處理。只延後送出時 PONG 晚兩趟、補包卻只晚一趟，client 量到的往返
    /// 會比補包實際要花的時間長，本機模擬會高估補包趕得上的機率
    std::array<int, kMaxLinks + 1> delay_ms {};

    bool any() const {
      if (ctrl) {
        return true;
      }
      for (const auto &r : rules) {
        if (r) {
          return true;
        }
      }
      for (const int r : rate_mbps) {
        if (r > 0) {
          return true;
        }
      }
      for (const int d : delay_ms) {
        if (d > 0) {
          return true;
        }
      }
      for (const auto &b : burst) {
        if (b.pkts > 0) {
          return true;
        }
      }
      return false;
    }

    burst_t burst_rule(int link_id) const {
      return link_id >= 0 && link_id <= kMaxLinks ? burst[link_id] : burst_t {};
    }

    int delay(int link_id) const {
      return link_id >= 0 && link_id <= kMaxLinks ? delay_ms[link_id] : 0;
    }

    int rate_cap(int link_id) const {
      return link_id >= 0 && link_id <= kMaxLinks ? rate_mbps[link_id] : 0;
    }

    bool blocked(int link_id, int64_t now_ms) const {
      if (link_id < 0 || link_id > kMaxLinks || !rules[link_id]) {
        return false;
      }
      return rules[link_id]->blocked(now_ms);
    }

    bool ctrl_blocked(int64_t now_ms) const {
      return ctrl && ctrl->blocked(now_ms);
    }

    /// 解析失敗回 nullopt（呼叫端警告後當成沒設）
    static std::optional<fault_t> parse(std::string_view spec) {
      fault_t f;
      while (!spec.empty()) {
        const auto comma = spec.find(',');
        std::string_view item = spec.substr(0, comma);
        spec = comma == std::string_view::npos ? std::string_view {} : spec.substr(comma + 1);
        if (!item.empty() && item.front() == 'b') {
          // b<linkId>:<period_ms>:<pkts>
          item.remove_prefix(1);
          int v[3] = {0, 0, 0};
          int n = 0;
          while (n < 3 && !item.empty()) {
            const auto colon = item.find(':');
            const std::string_view tok = item.substr(0, colon);
            item = colon == std::string_view::npos ? std::string_view {} : item.substr(colon + 1);
            const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v[n]);
            if (res.ec != std::errc {} || res.ptr != tok.data() + tok.size()) {
              return std::nullopt;
            }
            ++n;
          }
          if (n != 3 || !item.empty() || v[0] < 1 || v[0] > kMaxLinks || v[1] < 10 || v[1] > 60000 || v[2] < 1 || v[2] > 4000) {
            return std::nullopt;
          }
          f.burst[v[0]] = burst_t {v[1], v[2]};
          continue;
        }
        if (item.size() >= 2 && item[0] == 'c' && item[1] == ':') {
          // c:<on_ms>:<off_ms>[:<phase_ms>]
          item.remove_prefix(2);
          int v[3] = {0, 0, 0};
          int n = 0;
          while (n < 3 && !item.empty()) {
            const auto colon = item.find(':');
            const std::string_view tok = item.substr(0, colon);
            item = colon == std::string_view::npos ? std::string_view {} : item.substr(colon + 1);
            const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v[n]);
            if (res.ec != std::errc {} || res.ptr != tok.data() + tok.size()) {
              return std::nullopt;
            }
            ++n;
          }
          if (n < 2 || !item.empty() || v[0] < 0 || v[1] < 0 || v[0] + v[1] <= 0) {
            return std::nullopt;
          }
          f.ctrl = rule_t {v[0], v[1], v[2]};
          continue;
        }
        if (!item.empty() && (item.front() == 'r' || item.front() == 'd')) {
          // r<linkId>:<mbps>（限速）或 d<linkId>:<ms>（延遲，1～40：再久就超過每條連線 1 MB 的佇列上限，變成丟包）
          const char kind = item.front();
          item.remove_prefix(1);
          const auto colon = item.find(':');
          int id = 0;
          int mbps = 0;
          if (colon == std::string_view::npos) {
            return std::nullopt;
          }
          const auto a = std::from_chars(item.data(), item.data() + colon, id);
          const auto b = std::from_chars(item.data() + colon + 1, item.data() + item.size(), mbps);
          if (a.ec != std::errc {} || a.ptr != item.data() + colon || b.ec != std::errc {} || b.ptr != item.data() + item.size() ||
              id < 1 || id > kMaxLinks || mbps < 1 || mbps > (kind == 'd' ? 40 : 100000)) {
            return std::nullopt;
          }
          (kind == 'd' ? f.delay_ms : f.rate_mbps)[id] = mbps;
          continue;
        }
        int v[4] = {0, 0, 0, 0};
        int n = 0;
        while (n < 4 && !item.empty()) {
          const auto colon = item.find(':');
          const std::string_view tok = item.substr(0, colon);
          item = colon == std::string_view::npos ? std::string_view {} : item.substr(colon + 1);
          const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v[n]);
          if (res.ec != std::errc {} || res.ptr != tok.data() + tok.size()) {
            return std::nullopt;
          }
          ++n;
        }
        if (n < 3 || !item.empty() || v[0] < 1 || v[0] > kMaxLinks || v[1] < 0 || v[2] < 0 || v[1] + v[2] <= 0) {
          return std::nullopt;
        }
        f.rules[v[0]] = rule_t {v[1], v[2], v[3]};
      }
      return f;
    }
  };

  // ── §VR-LINK-REPAIR：補包 ─────────────────────────────────────────
  //
  // server 保留最近幾個 FEC block 已加密的封包。client 回報「正在等的那個 block 手上有哪些 shard」（NACK），
  // server 決定補哪些，把倉裡的封包原樣再送一次——位元組與第一次完全相同（同一個 IV、同一份密文），client 的接收路徑
  // 不必知道它是補的。絕不能改任何位元組後沿用原 IV 重新加密（AES-GCM 的 nonce 不可重複用在不同的明文）。

  /// 影像執行緒交給 hub 的一批封包屬於哪一幀、哪個 FEC block 的哪幾個 shard
  struct video_meta_t {
    uint32_t frame = 0;
    uint8_t block = 0;  ///< FEC block 序號（0 起）
    uint16_t first_shard = 0;  ///< 這一批的第一個封包是 block 裡的第幾個 shard
    uint16_t data_shards = 0;  ///< 這個 block 的 data shard 數
    uint16_t total_shards = 0;  ///< data＋parity
  };

  using shard_bits_t = std::array<uint8_t, 32>;  ///< 256 個 shard 的位元圖

  inline bool bit_get(const shard_bits_t &b, unsigned i) {
    return i < 256 && ((b[i >> 3] >> (i & 7)) & 1);
  }

  inline void bit_set(shard_bits_t &b, unsigned i) {
    if (i < 256) {
      b[i >> 3] |= (uint8_t) (1u << (i & 7));
    }
  }

  /**
   * @brief 封包倉：最近 kBlocks 個 FEC block 的封包，環狀覆寫。只存 total ≤ 255 的 block（不做 FEC 的超大幀
   *        一個 block 可以到上千個 shard，位元圖描述不了，也不該補）。不是 thread-safe，由呼叫端加鎖。
   */
  class packet_store_t {
  public:
    static constexpr size_t kBlocks = 24;  ///< 一般幀 1～2 個 block：至少約 12 幀

    struct block_t {
      bool used = false;
      uint32_t frame = 0;
      uint8_t block = 0;
      uint16_t data = 0;
      uint16_t total = 0;
      uint32_t pkt_size = 0;
      int64_t first_ns = 0;  ///< 第一批進來的時間
      uint8_t rounds = 0;  ///< 已經補過幾輪
      int64_t last_round_ns = 0;  ///< 上一輪補包的時間（0＝還沒補過）
      shard_bits_t resent {};  ///< 上一輪補了哪些（可能還在路上）
      shard_bits_t stored {};  ///< 倉裡有的 shard
      std::vector<uint8_t> bytes;  ///< total × pkt_size

      const uint8_t *pkt(unsigned shard) const {
        return bytes.data() + (size_t) shard * pkt_size;
      }
    };

    /// @return 有沒有存進去（meta 不合理、或是不該補的 block 時回 false）
    bool put(const video_meta_t &m, const uint8_t *pkts, size_t pkt_size, size_t count, int64_t now_ns) {
      if (pkt_size == 0 || count == 0 || m.total_shards == 0 || m.total_shards > 255 || m.data_shards == 0 || m.data_shards > m.total_shards ||
          (size_t) m.first_shard + count > m.total_shards) {
        return false;
      }
      block_t *b = find(m.frame, m.block);
      if (b && (b->total != m.total_shards || b->data != m.data_shards || b->pkt_size != pkt_size)) {
        b = nullptr;  // 同一個（幀, block）卻對不上：當成新的（幀號繞回一圈才可能）
      }
      if (!b) {
        b = &blocks_[next_];
        next_ = (next_ + 1) % kBlocks;
        b->used = true;
        b->frame = m.frame;
        b->block = m.block;
        b->data = m.data_shards;
        b->total = m.total_shards;
        b->pkt_size = (uint32_t) pkt_size;
        b->first_ns = now_ns;
        b->rounds = 0;
        b->last_round_ns = 0;
        b->resent.fill(0);
        b->stored.fill(0);
        b->bytes.resize((size_t) m.total_shards * pkt_size);  // 容量會留著重複使用
      }
      std::memcpy(b->bytes.data() + (size_t) m.first_shard * pkt_size, pkts, count * pkt_size);
      for (size_t i = 0; i < count; ++i) {
        bit_set(b->stored, (unsigned) (m.first_shard + i));
      }
      last_ = b;
      return true;
    }

    block_t *find(uint32_t frame, uint8_t block) {
      if (last_ && last_->used && last_->frame == frame && last_->block == block) {
        return last_;  // 同一個 block 的下一批：最常見
      }
      for (auto &b : blocks_) {
        if (b.used && b.frame == frame && b.block == block) {
          return &b;
        }
      }
      return nullptr;
    }

  private:
    std::array<block_t, kBlocks> blocks_ {};
    size_t next_ = 0;
    block_t *last_ = nullptr;
  };

  /// 解析後的 NACK
  struct nack_t {
    uint32_t frame = 0;
    uint8_t block = 0;
    uint8_t flags = 0;  ///< §VR-REPAIR-RTT：VIPLE_VR_NACK_F_RTT｜eta（毫秒）；沒協商時 client 填 0
    uint8_t need = 0;
    uint8_t total = 0;  ///< 0＝client 一個封包都沒收到（沒有位元圖）
    uint8_t attempt = 0;
    shard_bits_t have {};
  };

  /// 解析 0x5507/0B 的 TLV 本體：VIPLE_VR_TLV_NACK＋have[(total+7)/8]。長度不夠回 false。
  inline bool parse_nack(const uint8_t *body, size_t len, nack_t &out) {
    VIPLE_VR_TLV_NACK n;
    if (body == nullptr || len < sizeof(n)) {
      return false;
    }
    std::memcpy(&n, body, sizeof(n));
    const size_t bytes = ((size_t) n.total + 7) / 8;
    if (len < sizeof(n) + bytes) {
      return false;
    }
    out = nack_t {};
    out.frame = n.frame;
    out.block = n.block;
    out.flags = n.flags;
    out.need = n.need;
    out.total = n.total;
    out.attempt = n.attempt;
    std::memcpy(out.have.data(), body + sizeof(n), bytes);
    // 最後一個 byte 裡超出 total 的位元不算
    if (n.total % 8 != 0 && bytes > 0) {
      out.have[bytes - 1] &= (uint8_t) ((1u << (n.total % 8)) - 1);
    }
    return true;
  }

  /// 同一個 block 最多補幾輪。client 一般回報 3 次；鏈路整個斷一小段時，空檔裡的回報不算次數、恢復後再報（最多多 2 次）
  inline constexpr unsigned kRepairMaxRounds = 5;

  /// 同一個 block 兩輪補包之間：上一輪補的在這段時間內當成「還在路上」（＝連線的往返時間＋3 ms，夾在這兩個值之間）
  inline constexpr int64_t kRepairGapMinNs = 4'000'000;
  inline constexpr int64_t kRepairGapMaxNs = 12'000'000;

  // ── §VR-REPAIR-RTT：帶旗標的回報放寬兩道上限 ─────────────────────────────
  //
  // 原本這兩道上限是替「一個幀週期內補得回來」的區網訂的。協商了 VIPLE_VR_LINK_F_REPAIR_RTT 之後，client 自己照量到的
  // 往返時間決定來不來得及、等多久，並把它的估計（eta）放在 NACK 的 flags；server 這一端只留保險用的上限。
  // 沒協商、或 client 這一份回報沒帶旗標（它這一刻走的是原本的規則）時，兩道上限都和原本相同。

  /// 帶旗標的回報：block 第一批送出超過這麼久才不補（封包倉留 24 個 block：144 fps 是 167 ms、72 fps 是 333 ms）。
  /// §VR-REPAIR-WAN（2026-11-15）：100 → 160 ms。client 合法的最大年齡≈(缺幀＋1)×幀週期＋往返＋eta；72 fps、往返 34 ms 的
  /// 遠端路徑一輪就到 97 ms、重報一輪要 140 ms 上下，100 ms 的上限會把還來得及的回報擋掉
  inline constexpr int64_t kRepairRttMaxAgeNs = 160'000'000;
  /// 帶旗標的回報：「上一輪還在路上」的視窗上限
  inline constexpr int64_t kRepairRttGapMaxNs = 60'000'000;

  /// 這份回報是不是照 §VR-REPAIR-RTT 的規則送的：要協商過（features 有 VIPLE_VR_LINK_F_REPAIR_RTT）才看旗標
  inline bool nack_rtt_mode(uint8_t features, uint8_t nack_flags) {
    return (features & VIPLE_VR_LINK_F_REPAIR_RTT) != 0 && (nack_flags & VIPLE_VR_NACK_F_RTT) != 0;
  }

  /// client 估的「回報→補包到齊」（毫秒；0＝沒帶）
  inline unsigned nack_eta_ms(uint8_t nack_flags) {
    return nack_flags & VIPLE_VR_NACK_ETA_MASK;
  }

  /// block 第一批送出多久之後就不補了。原本＝三個幀週期（video_max_age 是兩個）
  inline int64_t repair_max_age_ns(bool rtt_mode, int64_t video_max_age_ns) {
    return rtt_mode ? kRepairRttMaxAgeNs : video_max_age_ns * 3 / 2;
  }

  /// 上一輪補的封包多久之內算「還在路上」。帶旗標的回報用 client 的 eta 的四分之三（它過了 eta 才會重報，那時上一輪
  /// 早該到了；提早報的那一份才要擋），沒帶 eta 就照原本的（legacy_gap_ns＝連線的往返時間＋3 ms，已經夾過）
  inline int64_t repair_in_flight_gap_ns(bool rtt_mode, unsigned eta_ms, int64_t legacy_gap_ns) {
    if (!rtt_mode || eta_ms == 0) {
      return legacy_gap_ns;
    }
    return std::clamp<int64_t>((int64_t) eta_ms * 750'000, kRepairGapMinNs, kRepairRttGapMaxNs);
  }

  // §FLAT-REPAIR（2026-11-20）：平面（2D）場次的補包。數值與 client 的 VipleVr.h 相同；這裡另外定義是因為 server 用的
  // 那一份標頭（third-party/moonlight-common-c）還沒有這個位元。client 在平面場次的 LINK_HELLO 提出、server 在 LINK_READY
  // 的 hubCaps 連同 F_CTRL｜F_REPAIR 一起回才成立；VR 場次兩邊都不提、不回。
#ifndef VIPLE_VR_LINK_F_REPAIR_FLAT
  #define VIPLE_VR_LINK_F_REPAIR_FLAT 0x40
#endif

  /**
   * @brief 連線層功能的協商：client 提出的（每條連線的 flags 取交集）裡，server 的開關也開的才啟用。
   *        REPAIR 要 CTRL 成立，REPAIR_RTT 要 REPAIR 成立；HOTADD 與 GAME_MV 獨立（不依賴 CTRL／REPAIR）。不認得的位元一律不回。
   *        §VR-REPAIR-WAN：repair_rtt 關著、repair_far 開著（預設）時，client 有提 REPAIR_FAR 才給 REPAIR_RTT｜REPAIR_FAR
   *        （RTT 規則只用在原本規則不補的路徑上）；沒提 REPAIR_FAR 的舊 client 照舊拿不到 REPAIR_RTT。
   *        §VR-GAME-MV：game_mv 開著時，client 有提 F_GAME_MV 且非平面（2D）場次才給 F_GAME_MV。
   */
  inline uint8_t negotiate_link_features(uint8_t offered, bool ctrl, bool repair, bool repair_rtt, bool hotadd, bool repair_far = false, bool flat_repair = false, bool game_mv = false) {
    uint8_t feat = 0;
    if (hotadd && (offered & VIPLE_VR_LINK_F_HOTADD)) {
      feat |= VIPLE_VR_LINK_F_HOTADD;
    }
    if (flat_repair) {
      // §FLAT-REPAIR：平面（2D）場次的 hub。CTRL 與 REPAIR 只為補包而開，三個位元要嘛一起成立、要嘛都不給：
      // client 要提 REPAIR_FLAT（2.0.249 以前的 client 在平面場次也會提 CTRL｜REPAIR，但它的 2D 接收路徑沒有為補包
      // 驗過，不給它）。RTT 規則不在平面場次用。
      const uint8_t need = VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_REPAIR_FLAT;
      if (ctrl && repair && (offered & need) == need) {
        feat |= need;
      }
      return feat;
    }
    if (game_mv && (offered & VIPLE_VR_LINK_F_GAME_MV)) {
      feat |= VIPLE_VR_LINK_F_GAME_MV;
    }
    if (ctrl && (offered & VIPLE_VR_LINK_F_CTRL)) {
      feat |= VIPLE_VR_LINK_F_CTRL;
      if (repair && (offered & VIPLE_VR_LINK_F_REPAIR)) {
        feat |= VIPLE_VR_LINK_F_REPAIR;
        if (repair_rtt && (offered & VIPLE_VR_LINK_F_REPAIR_RTT)) {
          feat |= VIPLE_VR_LINK_F_REPAIR_RTT;
        } else if (repair_far && (offered & VIPLE_VR_LINK_F_REPAIR_RTT) && (offered & VIPLE_VR_LINK_F_REPAIR_FAR)) {
          feat |= VIPLE_VR_LINK_F_REPAIR_RTT | VIPLE_VR_LINK_F_REPAIR_FAR;
        }
      }
    }
    return feat;
  }

  /**
   * @brief 決定補哪些 shard（回傳 shard 序號，依送出順序）。空＝不用補（client 其實已經夠還原，或倉裡沒有它缺的）。
   *
   * 補到「夠還原」再多一點點餘裕就好（補包自己也可能掉）：client 一湊滿 data 個 shard 就做 Reed-Solomon 還原並往下走，
   * 之後才到的全被當成過期丟掉——多送的只是白佔空中時間與補包額度。先挑缺的 data shard（序號小的在前）：每補回一個
   * data，頭盔要還原的就少一個。只會挑倉裡有的 shard（還沒送出的不算缺）。
   *
   * @param data,total server 記的這個 block 的 data／全部 shard 數
   * @param stored     倉裡有的 shard
   * @param in_flight  剛補過、可能還在路上的 shard（上一輪補包距今不到一個往返時間時才給）：當成 client 會收到，
   *                   不再補一次——client 等不及而提早再報的那一份，位元圖還沒反映出路上的補包
   * @param needed     （輸出，可為 nullptr）補之前還差幾個 shard 才夠還原＝這份回報代表的缺包數（呼叫端記 ABR 的帳用）
   */
  inline std::vector<uint8_t> plan_repair(const nack_t &n, unsigned data, unsigned total, const shard_bits_t &stored, const shard_bits_t *in_flight = nullptr, unsigned *needed = nullptr) {
    std::vector<uint8_t> out;
    if (needed) {
      *needed = 0;
    }
    if (total == 0 || total > 255 || data == 0 || data > total) {
      return out;
    }
    // client 的 total 和我們的對不上（包含 0＝它什麼都沒收到）：位元圖不可信，當成全部都缺
    const bool trust = n.total == total;
    const auto has = [&](unsigned i) {
      return (trust && bit_get(n.have, i)) || (in_flight && bit_get(*in_flight, i));
    };
    const auto missing = [&](unsigned i) {
      return !has(i) && bit_get(stored, i);
    };
    unsigned have = 0;
    for (unsigned i = 0; i < total; ++i) {
      have += has(i) ? 1 : 0;
    }
    if (have >= data) {
      return out;  // 已經夠還原（這份回報過期了）
    }
    const unsigned need = data - have;
    if (needed) {
      *needed = need;
    }
    // data 的序號在前、parity 在後：照序號挑就是 data 優先，缺的 data 不在倉裡（還沒送出）時自然用 parity 湊
    const unsigned want = need + std::max<unsigned>(2, need / 8);
    for (unsigned i = 0; i < total && out.size() < want; ++i) {
      if (missing(i)) {
        out.push_back((uint8_t) i);
      }
    }
    return out;
  }

  /**
   * @brief 補包額度（token bucket，以封包計）：每秒補進「影像封包率 × kPct%」，最多存 kBurst 個。
   *        額度用完代表鏈路已經在大量掉包，這時加碼重送只會更擠——改由 FEC 與 refresh 處理，位元率交給 ABR。
   */
  struct repair_budget_t {
    static constexpr unsigned kPct = 15;
    /// 兩個最大的單一 block 各補一次再留一點（FEC 10% 時一個 block 最多 231 個 data → 一次 259 個、兩次 518）：
    /// 鏈路斷一小段、連續兩整幀沒到時兩幀都補得起。400 的時候 72／80 Hz 或高位元率（每幀超過約 185 個 data）只補得起
    /// 第一幀，第二幀拿不到額度——多送了一整幀補包、refresh 還是照走。長期上限仍是 kPct
    static constexpr double kBurst = 600;

    double tokens = kBurst;
    int64_t last_ns = 0;

    bool take(unsigned pkts, double video_pps, int64_t now_ns) {
      if (last_ns != 0 && now_ns > last_ns) {
        tokens = std::min(kBurst, tokens + video_pps * kPct / 100.0 * (double) (now_ns - last_ns) / 1e9);
      }
      last_ns = now_ns;
      if (tokens < (double) pkts) {
        return false;
      }
      tokens -= (double) pkts;
      return true;
    }
  };

  /**
   * @brief §FLAT-REPAIR：平面（2D）場次補包額度用的影像封包率。只給平面場次用，VR 場次的算法不經過這裡。
   * @details VR 的額度由整數 Mbps 反推封包率、量到 0 時用 15000 pps 保底——VR 永遠是幾十 Mbps，保底值碰不到。
   *          2D 很常低於 1 Mbps（靜態桌面、碼率設在 1000 kbps 以下、自動碼率降到下限），整數 Mbps＝0，
   *          額度就變成 15000 pps × 15%＝每秒 2250 個，等於沒有上限。所以平面場次改用實際量到的封包率；
   *          下限 kFlatRepairMinPps（約 1 Mbps 的封包率）：畫面幾乎不動時實際封包率趨近 0，額度補不回來會讓
   *          每一次掉包都退回 IDR；下限換算每秒約 15 個補包，流量可以忽略。場次剛開始還沒量到（0）也是用下限，
   *          開場靠桶子原有的 kBurst。
   */
  constexpr double kFlatRepairMinPps = 100.0;
  inline double flat_repair_video_pps(uint32_t measured_pps) {
    return std::max((double) measured_pps, kFlatRepairMinPps);
  }

  // ── LINK_HELLO／LINK_READY ─────────────────────────────────────────

  struct hello_link_t {
    uint8_t id = 0;
    std::array<uint8_t, 4> client_addr {};
    std::array<uint8_t, 4> server_addr {};
    uint16_t client_video_port = 0;
    uint16_t client_audio_port = 0;
    uint8_t flags = 0;  ///< VIPLE_VR_LINK_F_*：client 支援的連線層功能
    uint8_t epoch = 0;  ///< §VR-MULTILINK-HOTADD：LINK_HELLO 尾端可選的 epoch；舊 client 沒有＝0
    uint8_t radio = 0;  ///< §VR-LINK-RADIO：epoch 之後可選的 Wi-Fi 無線電編號（1～255）；0＝不知道（舊 client、非 Linux）

    /// epoch 與 radio 不參與「描述相同」的比較：同 id 重送（epoch 不變或只是更新防重放值）仍回原埠，不算 rebind。
    bool operator==(const hello_link_t &o) const {
      return id == o.id && client_addr == o.client_addr && server_addr == o.server_addr &&
             client_video_port == o.client_video_port && client_audio_port == o.client_audio_port && flags == o.flags;
    }
  };

  struct ready_link_t {
    uint8_t id = 0;
    uint8_t status = VIPLE_VR_LINK_READY_REFUSED;
    uint16_t server_video_port = 0;
    uint16_t server_audio_port = 0;
  };

  /// 解析 LINK_HELLO 的 TLV 本體：{u8 count, VIPLE_VR_LINK_DESC[count], [u8 epoch[count]]}。
  /// 長度不符、count 超過上限、linkId 超出範圍或重複、埠為 0 都回 false。
  /// §VR-MULTILINK-HOTADD：只有 len 足夠（多出 count 個 byte）才讀 epoch；否則整批當 legacy（epoch＝0）。
  inline bool parse_hello(const uint8_t *body, size_t len, std::vector<hello_link_t> &out) {
    out.clear();
    if (len < 1) {
      return false;
    }
    const size_t count = body[0];
    const size_t desc_bytes = count * sizeof(VIPLE_VR_LINK_DESC);
    if (count == 0 || count > (size_t) kMaxLinks || len < 1 + desc_bytes) {
      return false;
    }
    bool seen[kMaxLinks + 1] = {};
    for (size_t i = 0; i < count; ++i) {
      VIPLE_VR_LINK_DESC d;
      std::memcpy(&d, body + 1 + i * sizeof(d), sizeof(d));
      if (d.linkId < 1 || d.linkId > kMaxLinks || seen[d.linkId] || d.clientVideoPort == 0 || d.clientAudioPort == 0) {
        out.clear();
        return false;
      }
      seen[d.linkId] = true;
      hello_link_t h;
      h.id = d.linkId;
      std::memcpy(h.client_addr.data(), d.clientAddr, 4);
      std::memcpy(h.server_addr.data(), d.serverAddr, 4);
      h.client_video_port = d.clientVideoPort;  // 兩端都是 little-endian 平台（VipleVr.h 的前提）
      h.client_audio_port = d.clientAudioPort;
      h.flags = d.flags;
      out.push_back(h);
    }
    // §VR-MULTILINK-HOTADD：尾端可選的 epoch[count]（舊 server 只檢查最小長度，會自然忽略）
    if (len >= 1 + desc_bytes + count) {
      const uint8_t *epochs = body + 1 + desc_bytes;
      for (size_t i = 0; i < count; ++i) {
        out[i].epoch = epochs[i];
      }
    }
    // §VR-LINK-RADIO：epoch 之後可選的 radio[count]（舊 server 同樣只看最小長度）
    if (len >= 1 + desc_bytes + 2 * count) {
      const uint8_t *radios = body + 1 + desc_bytes + count;
      for (size_t i = 0; i < count; ++i) {
        out[i].radio = radios[i];
      }
    }
    return true;
  }

  /**
   * @brief §VR-LINK-RADIO（2026-12-07）：主連線（client 位址＝session 位址的第一條）和清單裡別條連線走同一顆 Wi-Fi 無線電嗎。
   *
   * 頭盔只有一顆無線電，同時掛家用 Wi-Fi 與串流轉接器熱點；兩條各送一份影像時兩邊搶空中時間，上行（手把姿態）每秒停頓一次
   * 40～150 ms（2026-12-07 配戴）。成立時 hub 只在同一顆無線電的其中一條送影像（哪一條由 radio_pick_t 依實測狀態選）。
   * @param other_id 成立時填同一顆無線電上的另一條連線的 id（只給 log；nullptr＝不要）
   */
  inline bool primary_shares_radio(const std::vector<hello_link_t> &links, const std::array<uint8_t, 4> &primary_client_addr, uint8_t *other_id = nullptr) {
    const hello_link_t *prim = nullptr;
    for (const auto &h : links) {
      if (h.client_addr == primary_client_addr) {
        prim = &h;
        break;
      }
    }
    if (prim == nullptr || prim->radio == 0) {
      return false;
    }
    for (const auto &h : links) {
      if (&h != prim && h.radio == prim->radio) {
        if (other_id) {
          *other_id = h.id;
        }
        return true;
      }
    }
    return false;
  }

  /// §VR-LINK-RADIO-PICK（2026-12-07）：同一顆無線電上的一條連線最近一個視窗（約 1 秒）的實測狀態
  struct radio_link_stat_t {
    uint8_t id = 0;
    bool usable = false;  ///< 現在還通（最近 0.7 s 有 PING、沒有被暫停）
    int uplink_pct = -1;  ///< 追蹤／控制資料在這條收到的份數 ÷ 不重複的總份數（%）；−1＝這個視窗沒有資料
    int first_pct = -1;  ///< 其中這條最先送到的比例（%）；−1＝沒有資料
    uint16_t rtt_ms10 = VIPLE_VR_LINK_RTT_UNKNOWN;  ///< client 在 PING 回報的往返時間（0.1 ms）
  };

  constexpr int kRadioPickUplinkMarginPct = 5;  ///< 上行收到的比例高出這麼多＝明顯較好（丟包少）
  constexpr int kRadioPickRttMarginMs10 = 20;  ///< 往返時間至少短這麼多（2 ms）…
  constexpr int kRadioPickRttMarginPct = 30;  ///< …而且至少短 30%
  constexpr int kRadioPickFirstMarginPct = 30;  ///< 前兩項不相上下時，最先送到的比例高出這麼多
  constexpr int64_t kRadioPickHoldNs = 3'000'000'000;  ///< 要連續這麼久都明顯較好才換（遲滯）

  /// a 明顯比 b 好嗎（只看實測：丟包 → 往返時間 → 誰先到）。reason 填一句英文理由給 log
  inline bool radio_link_better(const radio_link_stat_t &a, const radio_link_stat_t &b, const char **reason = nullptr) {
    auto say = [&](const char *r) {
      if (reason) {
        *reason = r;
      }
      return true;
    };
    if (a.uplink_pct >= 0 && b.uplink_pct >= 0) {
      if (a.uplink_pct >= b.uplink_pct + kRadioPickUplinkMarginPct) {
        return say("less uplink loss");
      }
      if (b.uplink_pct >= a.uplink_pct + kRadioPickUplinkMarginPct) {
        return false;
      }
    }
    const bool ra = a.rtt_ms10 != VIPLE_VR_LINK_RTT_UNKNOWN, rb = b.rtt_ms10 != VIPLE_VR_LINK_RTT_UNKNOWN;
    if (ra && rb) {
      const int margin = std::max<int>(kRadioPickRttMarginMs10, b.rtt_ms10 * kRadioPickRttMarginPct / 100);
      if ((int) a.rtt_ms10 + margin <= (int) b.rtt_ms10) {
        return say("shorter round trip");
      }
      const int margin_b = std::max<int>(kRadioPickRttMarginMs10, a.rtt_ms10 * kRadioPickRttMarginPct / 100);
      if ((int) b.rtt_ms10 + margin_b <= (int) a.rtt_ms10) {
        return false;
      }
    } else if (ra && !rb) {
      return say("round trip measurable only here");
    } else if (!ra && rb) {
      return false;
    }
    if (a.first_pct >= 0 && b.first_pct >= 0 && a.first_pct >= b.first_pct + kRadioPickFirstMarginPct) {
      return say("delivers tracking first more often");
    }
    return false;
  }

  /**
   * @brief §VR-LINK-RADIO-PICK：同一顆無線電上挑一條送影像。選路只看連線狀態，不綁網卡種類。
   *   - 目前那條不能用（或還沒選）：立刻換成能用的裡面最好的（沒有比它明顯好的就取清單順序的第一條）。
   *   - 另一條「明顯較好」要連續 kRadioPickHoldNs 才換；中間有一次不成立就重新起算（不來回跳）。
   */
  struct radio_pick_t {
    uint8_t current = 0;
    uint8_t cand = 0;
    int64_t cand_since_ns = 0;

    struct result_t {
      uint8_t pick = 0;  ///< 目前選的那條（0＝還沒選、也沒有能用的）
      bool changed = false;
      const char *reason = "";
    };

    void reset(uint8_t id) {
      current = id;
      cand = 0;
      cand_since_ns = 0;
    }

    result_t update(const std::vector<radio_link_stat_t> &links, int64_t now_ns) {
      result_t r;
      const radio_link_stat_t *cur = nullptr;
      for (const auto &l : links) {
        if (l.id == current) {
          cur = &l;
        }
      }
      if (cur == nullptr || !cur->usable) {
        const radio_link_stat_t *best = nullptr;
        for (const auto &l : links) {
          if (l.usable && (best == nullptr || radio_link_better(l, *best))) {
            best = &l;
          }
        }
        cand = 0;
        cand_since_ns = 0;
        if (best == nullptr) {
          r.pick = current;  // 都不能用：維持原來的選擇，交給保底規則（每條還活著的都送）
          return r;
        }
        r.changed = best->id != current;
        r.reason = current == 0 ? "first pick" : "current link not usable";
        current = best->id;
        r.pick = current;
        return r;
      }
      // 挑一條明顯比目前好的（好幾條都是時取彼此比較最好的那條）
      const radio_link_stat_t *best = nullptr;
      const char *why = "";
      for (const auto &l : links) {
        const char *w = "";
        if (&l != cur && l.usable && radio_link_better(l, *cur, &w) && (best == nullptr || radio_link_better(l, *best))) {
          best = &l;
          why = w;
        }
      }
      if (best == nullptr) {
        cand = 0;
        cand_since_ns = 0;
      } else if (cand != best->id) {
        cand = best->id;
        cand_since_ns = now_ns;
      } else if (now_ns - cand_since_ns >= kRadioPickHoldNs) {
        current = best->id;
        cand = 0;
        cand_since_ns = 0;
        r.changed = true;
        r.reason = why;
      }
      r.pick = current;
      return r;
    }
  };

  /**
   * @brief §VR-ML-ADAPTER-1214（2026-12-14）：主連線所在的那顆無線電上，有沒有一條是頭盔串流轉接器的熱點（VIPLE_VR_LINK_F_DEDICATED）。
   *
   * 使用者 12-14 決定：轉接器那條在的時候，VR 影像要走多連線（兩條都送），不是 §VR-LINK-RADIO 的「同一顆無線電只走一條」。
   * 只走一條時另一條沒影像、量不到送達率，永遠換不過去；碼率上限的轉接器例外也不成立（12-14 07:10 整場 75 Mbps）。
   * 成立時 hub 照 vr_multilink 的模式兩條都送，品質差的那條交給 §VR-LINKCAP-HOLD 依實測停送；只有實測顯示兩條都送拖垮上行或
   * 兩條的送達率（radio_dual_t）才暫時退回只走一條。
   */
  inline bool radio_group_has_adapter(const std::vector<hello_link_t> &links, const std::array<uint8_t, 4> &primary_client_addr) {
    uint8_t group = 0;
    for (const auto &h : links) {
      if (h.client_addr == primary_client_addr) {
        group = h.radio;
        break;
      }
    }
    if (group == 0) {
      return false;
    }
    for (const auto &h : links) {
      if (h.radio == group && (h.flags & VIPLE_VR_LINK_F_DEDICATED) != 0) {
        return true;
      }
    }
    return false;
  }

  /// §VR-ML-ADAPTER-1214：同一顆無線電、兩條都送時每秒一個視窗的實測
  struct radio_dual_window_t {
    bool both_sending = false;  ///< 同一顆無線電上至少兩條在送影像（只走一條時不看）
    int uplink_gap_ms = -1;  ///< 這一秒上行（追蹤／控制）不重複資料最長的空檔；−1＝資料太少、不知道
    int best_deliv = -1;  ///< 在送影像的連線裡最高的送達率（只走一條時＝那一條）；−1＝不知道
  };

  /// 上行空檔到這裡＝停頓。12-07 兩條都送約 187 Mbps 時 arrivalMaxMs 56～92；只走一條的 12-14 場次 21 ms、偶發 44 ms
  constexpr int kRadioDualStallMs = 50;
  /// 在送的連線裡最好的那條送達率低於這裡＝兩條一起變差（只有一條差的交給 §VR-LINKCAP-HOLD）；同 linkcap 的 k_bad_deliv_pct
  constexpr int kRadioDualBadDelivPct = 90;
  constexpr int kRadioDualWindows = 10;  ///< 看最近幾個 1 秒視窗
  constexpr int kRadioDualTrip = 6;  ///< 其中幾個不好才算（12-07 是「每秒一次」；偶發一兩秒不算）
  constexpr int64_t kRadioDualBackoffNs = 60'000'000'000;  ///< 退回只走一條多久後再試兩條都送
  constexpr int64_t kRadioDualBackoffMaxNs = 480'000'000'000;  ///< 再試又失敗時加倍的上限
  constexpr int64_t kRadioDualQuickFailNs = 120'000'000'000;  ///< 再試後這麼久內又退回＝再試失敗（退避加倍）
  constexpr int64_t kRadioDualCleanResetNs = 300'000'000'000;  ///< 兩條都送撐過這麼久沒退回：退避恢復成起始值
  constexpr int64_t kRadioDualTrialMinNs = 20'000'000'000;  ///< 只走一條至少這麼久，才判斷「只走一條也沒比較好」
  constexpr int64_t kRadioDualSuppressNs = 120'000'000'000;  ///< 只走一條沒比較好（不是互搶造成的）：這麼久內不再退回
  constexpr int64_t kRadioDualSuppressMaxNs = 480'000'000'000;

  /**
   * @brief §VR-ML-ADAPTER-1214：同一顆無線電上兩條都送（預設）與暫時只走一條之間的切換。只看實測，不綁網卡種類。
   *   - 兩條都送時，最近 10 秒有 6 秒「兩條都在送、而且上行空檔 ≥ 50 ms 或最好的那條送達率 < 90%」→ 退回只走一條
   *     （09a9aee7c 要防的問題：同一顆無線電上兩份影像互搶空中時間，手把姿態上行每秒停頓 40～150 ms）。
   *   - 只走一條至少 20 秒後，同樣的標準（上行空檔或那一條的送達率）10 秒裡還有 6 秒不好 → 不是互搶造成的，回到兩條都送，
   *     之後 suppress 期間不再退回（120 → 240 → 480 s）。
   *   - 只走一條滿退避時間 → 再試兩條都送；再試後 120 s 內又退回，退避加倍（60 → 120 → 240 → 480 s），
   *     兩條都送撐過 300 s 沒退回才恢復 60 s。
   */
  struct radio_dual_t {
    bool dual = true;
    std::array<int8_t, kRadioDualWindows> ring {};  ///< 1＝不好、0＝好或不知道
    int idx = 0;
    int filled = 0;
    int64_t since_ns = 0;  ///< 進入目前狀態的時刻
    int64_t backoff_ns = kRadioDualBackoffNs;
    int64_t suppress_ns = kRadioDualSuppressNs;
    int64_t suppress_until_ns = 0;
    int64_t last_retry_ns = 0;  ///< 最近一次從只走一條回到兩條都送（退避到期）的時刻
    int worst_gap_ms = -1;  ///< 目前這一段裡最長的上行空檔（給 log）
    int worst_deliv = -1;  ///< 目前這一段裡最低的「最好的送達率」（給 log）

    struct result_t {
      bool changed = false;
      bool dual = true;
      std::string reason;
    };

    void reset(int64_t now_ns) {
      *this = radio_dual_t {};
      since_ns = now_ns;
    }

    int bad_count() const {
      int n = 0;
      for (int i = 0; i < filled; ++i) {
        n += ring[(size_t) i];
      }
      return n;
    }

    result_t update(const radio_dual_window_t &w, int64_t now_ns) {
      result_t r;
      if (since_ns == 0) {
        since_ns = now_ns;
      }
      const bool stall = w.uplink_gap_ms >= kRadioDualStallMs;
      const bool low = w.best_deliv >= 0 && w.best_deliv < kRadioDualBadDelivPct;
      const bool bad = (dual ? w.both_sending : true) && (stall || low);
      if (bad) {
        worst_gap_ms = std::max(worst_gap_ms, w.uplink_gap_ms);
        if (low && (worst_deliv < 0 || w.best_deliv < worst_deliv)) {
          worst_deliv = w.best_deliv;
        }
      }
      ring[(size_t) idx] = bad ? 1 : 0;
      idx = (idx + 1) % kRadioDualWindows;
      filled = std::min(filled + 1, kRadioDualWindows);
      const int nbad = bad_count();
      auto detail = [&] {
        return std::to_string(nbad) + " of the last " + std::to_string(filled) + " s bad (worst uplink gap " +
               (worst_gap_ms < 0 ? std::string("?") : std::to_string(worst_gap_ms) + " ms") + ", lowest best delivery " +
               (worst_deliv < 0 ? std::string("-") : std::to_string(worst_deliv) + "%") + ")";
      };
      auto enter = [&](bool to_dual, std::string why) {
        r.changed = true;
        r.dual = to_dual;
        r.reason = std::move(why);
        dual = to_dual;
        since_ns = now_ns;
        ring.fill(0);
        idx = filled = 0;
        worst_gap_ms = worst_deliv = -1;
      };
      if (dual) {
        if (backoff_ns > kRadioDualBackoffNs && last_retry_ns != 0 && now_ns - last_retry_ns >= kRadioDualCleanResetNs) {
          backoff_ns = kRadioDualBackoffNs;  // 兩條都送撐很久了：退避恢復起始值
        }
        if (nbad >= kRadioDualTrip && now_ns >= suppress_until_ns) {
          if (last_retry_ns != 0 && now_ns - last_retry_ns < kRadioDualQuickFailNs) {
            backoff_ns = std::min(backoff_ns * 2, kRadioDualBackoffMaxNs);
          }
          enter(false, "video on both links: " + detail() + " - one link only for " + std::to_string(backoff_ns / 1'000'000'000) + " s");
        }
      } else if (now_ns - since_ns >= kRadioDualTrialMinNs && nbad >= kRadioDualTrip) {
        const int64_t sup = suppress_ns;
        suppress_until_ns = now_ns + sup;
        suppress_ns = std::min(suppress_ns * 2, kRadioDualSuppressMaxNs);
        enter(true, "one link is no better: " + detail() + " - not caused by sharing the radio; both links again, no fallback for " +
                      std::to_string(sup / 1'000'000'000) + " s");
      } else if (now_ns - since_ns >= backoff_ns) {
        last_retry_ns = now_ns;
        suppress_ns = kRadioDualSuppressNs;
        enter(true, "retry video on both links after " + std::to_string(backoff_ns / 1'000'000'000) + " s on one");
      }
      r.dual = dual;
      return r;
    }
  };

  /// 組 LINK_READY 的 TLV（含 subtype 與 len）。
  /// @param hub_caps server 同意啟用的連線層功能（VIPLE_VR_LINK_F_*）；0＝不附（位元組與舊版完全相同）
  inline std::vector<uint8_t> format_ready_tlv(const std::vector<ready_link_t> &links, uint8_t hub_caps = 0) {
    std::vector<uint8_t> tlv;
    const size_t n = std::min<size_t>(links.size(), kMaxLinks);
    const size_t extra = hub_caps != 0 ? 1 : 0;
    tlv.resize(2 + 1 + n * sizeof(VIPLE_VR_LINK_PORTS) + extra);
    tlv[0] = VIPLE_VR_S2C_LINK_READY;
    tlv[1] = (uint8_t) (1 + n * sizeof(VIPLE_VR_LINK_PORTS) + extra);
    if (extra) {
      tlv.back() = hub_caps;
    }
    tlv[2] = (uint8_t) n;
    for (size_t i = 0; i < n; ++i) {
      VIPLE_VR_LINK_PORTS p {};
      p.linkId = links[i].id;
      p.status = links[i].status;
      p.serverVideoPort = links[i].server_video_port;
      p.serverAudioPort = links[i].server_audio_port;
      std::memcpy(tlv.data() + 3 + i * sizeof(p), &p, sizeof(p));
    }
    return tlv;
  }

  // ── §VR-MULTILINK-HOTADD：熱插拔的判定與 LINK_ADDRS ─────────────────

  /// 同 id、desc 不同時，要「該連線已沒有 CONFIRMED 且 2 s 內也沒有 PING」才允許 rebind（防搶佔）。
  inline constexpr int64_t kHotaddRebindDeadNs = 2'000'000'000;
  /// slot 已滿時，只回收「整整 10 s 沒有任何動靜」的 slot（避免長場多次拔插後加不回來）。
  inline constexpr int64_t kHotaddReclaimDeadNs = 10'000'000'000;

  /// 這條連線最近一次有動靜是什麼時候（CONFIRMED 的 PING 或任何 PING）。0＝從來沒有。
  inline int64_t hotadd_last_activity_ns(int64_t last_confirmed_ns, int64_t last_ping_ns) {
    return std::max(last_confirmed_ns, last_ping_ns);
  }

  /// 同 id 重綁：死亡 ≥ 2 s（alive() 的 2 s 視窗過了，而且 2 s 內沒有 PING）。
  inline bool hotadd_rebind_allowed(int64_t now_ns, int64_t last_confirmed_ns, int64_t last_ping_ns) {
    const int64_t t = hotadd_last_activity_ns(last_confirmed_ns, last_ping_ns);
    return t == 0 || now_ns - t >= kHotaddRebindDeadNs;
  }

  /// slot 回收：死亡 ≥ 10 s。回傳 true 才可以就地重建那個 slot。
  inline bool hotadd_reclaim_allowed(int64_t now_ns, int64_t last_confirmed_ns, int64_t last_ping_ns) {
    const int64_t t = hotadd_last_activity_ns(last_confirmed_ns, last_ping_ns);
    return t == 0 || now_ns - t >= kHotaddReclaimDeadNs;
  }

  /// 組 LINK_ADDRS 的 TLV（含 subtype 與 len）：server 目前可廣告位址的完整快照。
  inline std::vector<uint8_t> format_addrs_tlv(const std::vector<std::array<uint8_t, 4>> &addrs) {
    const size_t n = std::min<size_t>(addrs.size(), VIPLE_VR_LINK_ADDR_MAX);
    std::vector<uint8_t> tlv(2 + 1 + n * 4);
    tlv[0] = VIPLE_VR_S2C_LINK_ADDRS;
    tlv[1] = (uint8_t) (1 + n * 4);
    tlv[2] = (uint8_t) n;
    for (size_t i = 0; i < n; ++i) {
      std::memcpy(tlv.data() + 3 + i * 4, addrs[i].data(), 4);
    }
    return tlv;
  }

  /// §CTRL-HOST-GONE：PONG 最長的大小（標頭＋選用本體）
  inline constexpr size_t kPongMaxLen = sizeof(VIPLE_VR_LINK_HDR) + sizeof(VIPLE_VR_LINK_PONG);

  /**
   * @brief §CTRL-HOST-GONE（2026-12-06）：組 PONG。ping_hdr 是收到的 PING 標頭（seq／arg 原樣帶回）。
   *        ctrl_gone＝這個場次的控制連線（ENet）在 server 端已經不在：附 4 B 本體、flags＝VIPLE_VR_LINK_PONG_F_CTRL_GONE（共 16 B）。
   *        否則只有 12 B 標頭，和舊版逐位元相同。
   * @return 要送出的長度
   */
  inline size_t build_pong(const VIPLE_VR_LINK_HDR &ping_hdr, bool ctrl_gone, std::array<uint8_t, kPongMaxLen> &out) {
    VIPLE_VR_LINK_HDR pong = ping_hdr;
    pong.type = VIPLE_VR_LINK_T_PONG;
    out.fill(0);
    std::memcpy(out.data(), &pong, sizeof(pong));
    if (!ctrl_gone) {
      return sizeof(pong);
    }
    VIPLE_VR_LINK_PONG body {};
    body.flags = VIPLE_VR_LINK_PONG_F_CTRL_GONE;
    std::memcpy(out.data() + sizeof(pong), &body, sizeof(body));
    return kPongMaxLen;
  }

  /**
   * @brief §ONE-LINK（2026-12-31）：「一次走一條」時影像走哪一條。
   *        原本主線斷了要等 2 秒才算不通，接手時又是剩下的每條都送。現在：正在走的那條 400 ms 沒有回音（PING 每 250 ms 一個）、
   *        而且別條最近還有回音才換，換到往返時間最短的那「一條」；主線連續 2 秒正常才換回去。
   *        大家一起沒聲音（client 自己卡住）時不換。只在影像執行緒呼叫。
   */
  struct one_link_t {
    static constexpr int64_t kSilentNs = 400'000'000;
    static constexpr int64_t kHeardNs = 300'000'000;
    static constexpr int64_t kBackNs = 2'000'000'000;

    struct cand_t {
      uint8_t id = 0;
      bool primary = false;
      bool alive = false;
      bool muted = false;
      int64_t ping_age_ns = 0;  ///< 距離上一個 PING；從來沒收過時 alive 就是 false
      uint32_t rtt_ms10 = 0xFFFF;
    };

    uint8_t cur = 0;
    int64_t primary_ok_since = 0;
    bool lost = false;  ///< 這次換線是因為原本那條斷了或送不動（中間的封包沒到），不是主線恢復後換回

    /// @return 影像該走的連線編號；0＝還沒有任何一條能用
    uint8_t update(const cand_t *c, int n, int64_t now_ns) {
      const cand_t *mine = nullptr;
      const cand_t *prim = nullptr;
      const cand_t *best = nullptr;
      for (int i = 0; i < n; ++i) {
        if (c[i].id == cur && cur != 0) {
          mine = &c[i];
        }
        if (c[i].primary) {
          prim = &c[i];
        }
        if (c[i].alive && !c[i].muted && c[i].ping_age_ns < kHeardNs && (!best || c[i].rtt_ms10 < best->rtt_ms10)) {
          best = &c[i];
        }
      }
      lost = false;
      const bool prim_ok = prim && prim->alive && !prim->muted && prim->ping_age_ns < kSilentNs;
      if (!prim_ok) {
        primary_ok_since = 0;
      } else if (primary_ok_since == 0) {
        primary_ok_since = now_ns;
      }
      if (!mine || !mine->alive) {
        // 起點，或正在走的那條已經不在：主線能用就用主線
        const auto *pick = prim_ok ? prim : best;
        lost = cur != 0 && pick && pick->id != cur;
        cur = pick ? pick->id : 0;
      } else if (mine->muted || mine->ping_age_ns >= kSilentNs) {
        if (best && best->id != cur) {
          cur = best->id;
          lost = true;
        }
      } else if (prim_ok && prim->id != cur && now_ns - primary_ok_since >= kBackNs) {
        cur = prim->id;
      }
      return cur;
    }
  };
}  // namespace vr::multilink
