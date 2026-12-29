/**
 * @file src/quic_dup_policy.h
 * @brief §Q-DUP：MPQUIC 內影像／聲音在每條可用路徑各送一份的純邏輯（單元測試在 tests/unit/test_quic_dup_policy.cpp）。
 *
 * 同一個 datagram（同一個外層 seq、同樣的 bytes）在每條合格路徑排一份，client 以既有的 seq 去重。
 * 這裡只放「哪些路徑合格、每條路排到多深、過期多久、什麼時候才算真的丟、送達量用哪條」的判定，
 * 實際佇列深度由 quic_server.cpp 在 drain 時逐路徑數出來帶進來。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace quic_dup_policy {
  /// 每條路徑的影像複本上限下限：低碼率時也要放得下一張完整畫面（約 4 張的量，和 starved 下限同一級）
  constexpr std::int64_t CAP_FLOOR = 240;
  /// 上限換成時間：每條路徑最多排我方產出約這麼久的影像，超過只丟這一條的複本
  constexpr std::int64_t CAP_MS = 150;
  /// 複本過期：排進 picoquic 佇列超過這麼久的影像複本不再排（遲到的畫面沒有播放價值）
  constexpr std::uint64_t EXPIRE_US = 150000;
  /// 每條路徑的聲音複本上限（和連線層佇列的 §AUD-Q-TRIM 同一個量）
  constexpr std::int64_t AUDIO_CAP = 75;

  /// 一條路徑在複製集篩選當下需要的欄位（由 quic_server.cpp 從 picoquic_path_t 抄過來）
  struct path_t {
    int index = -1;              ///< picoquic path 陣列的 index（0 = 握手路徑，一定算已驗證）
    std::uint64_t id = 0;        ///< unique_path_id
    bool verified = false;       ///< challenge_verified
    bool demoted = false;        ///< path_is_demoted
    bool backup = false;         ///< path_is_backup（未被 host latch 的備援，eligible 不收）
    bool standby = false;        ///< §CELL-BIND：對方標 backup 的計量路徑，host 已 latch（picoquic 端局部升回 available，見 quic_server.cpp）
    std::uint64_t cwin = 0;
  };

  /// 合格路徑：已驗證、沒有 demoted、沒有 backup、cwin 不是 0。
  /// index 0 是握手路徑，雙向已證明，不看 challenge_verified（和既有選路的 pathVerified 同一條規則）。
  [[nodiscard]] inline bool eligible(const path_t &p) {
    return (p.index == 0 || p.verified) && !p.demoted && !p.backup && p.cwin > 0;
  }

  /// standby（計量）路徑的合格判定：欄位規則與 eligible 相同，只是 backup 用 standby latch 表示
  /// （對方有意把這條當備援，host 已在 picoquic 端把狀態升回 available 以便佇列送出，見 quic_server.cpp）。
  [[nodiscard]] inline bool standby_eligible(const path_t &p) {
    return p.standby && (p.index == 0 || p.verified) && !p.demoted && !p.backup && p.cwin > 0;
  }

  /// 只剩 standby 合格路徑（沒有任何非 standby 合格路徑）→ standby 照常全送、接手全部影像
  [[nodiscard]] inline bool only_standby_left(std::span<const path_t> paths) {
    bool any_standby = false;
    for (const auto &p : paths) {
      if (eligible(p) && !p.standby) {
        return false;
      }
      if (standby_eligible(p)) {
        any_standby = true;
      }
    }
    return any_standby;
  }

  /// 合格路徑的 index 清單（順序照 path 陣列）
  [[nodiscard]] inline std::vector<int> eligible_indices(std::span<const path_t> paths) {
    std::vector<int> out;
    for (const auto &p : paths) {
      if (eligible(p)) {
        out.push_back(p.index);
      }
    }
    return out;
  }

  /// 每條路徑的影像複本上限（時間制，產出速率見 quic_video_backlog::limits_t）
  [[nodiscard]] inline std::int64_t cap_for_rate(std::int64_t per_second) {
    return std::max(CAP_FLOOR, per_second * CAP_MS / 1000);
  }

  /// 這一份複本過期了沒。完整畫面（豁免）不丟；enqueued_us 是 0（不知道進場時刻）不丟；
  /// 時鐘倒退也不丟。過期只丟這一條路徑的複本，不影響其他路徑。
  [[nodiscard]] inline bool expired(std::uint64_t now_us, std::uint64_t enqueued_us, bool exempt) {
    return !exempt && enqueued_us != 0 && now_us >= enqueued_us && now_us - enqueued_us > EXPIRE_US;
  }

  /// 完整畫面的上限放寬幾倍：一張大的完整畫面常常超過 150 ms 的量，照一般上限會在每條路徑同時被截斷，
  /// 對方解不出來又要一張，永遠好不了
  constexpr std::int64_t KEY_CAP_FACTOR = 8;

  /// 開場這段時間最通暢的那條再放寬：對方還不知道哪條快，收據會從慢的那條繞回來，快的那條被誤判掉包而暫時送不動，
  /// 這時照一般上限會兩條同時丟，畫面一開始就破、碼率跟著被砍
  constexpr std::uint64_t OPENING_US = 2000000;
  constexpr std::int64_t OPENING_CAP_FACTOR = 4;

  /// 這一份在這條路徑的上限。最通暢的那條用單一路徑的門檻（starved），其他的用較緊的複本上限：
  /// 複本是多出來的保險，丟了沒關係；最通暢的那條丟了畫面就破
  [[nodiscard]] inline std::int64_t path_cap(std::int64_t copy_cap, std::int64_t starved, bool clearest, bool key_frame, bool opening = false) {
    const std::int64_t base = clearest ? std::max(copy_cap, starved) * (opening ? OPENING_CAP_FACTOR : 1) : copy_cap;
    return key_frame ? base * KEY_CAP_FACTOR : base;
  }

  /// 這條路徑現在還收不收下一份複本（深度未達上限）
  [[nodiscard]] inline bool accept_at_depth(std::int64_t depth, std::int64_t cap) {
    return depth < cap;
  }

  /// 「真的丟」：同一段在所有「有嘗試送的路徑」都沒排進去才算。只要有一條排進去就算送達，不算掉。
  /// attempted_count 是這一段實際嘗試的路徑數：FULL 是合格路徑數，LIGHT 的非關鍵幀只有主載一條
  /// （其他路徑是故意不送，不是丟）。故意不送的路徑不可算進這裡，否則 LIGHT 下每個非關鍵幀都被誤記成真的丟。
  [[nodiscard]] inline bool all_dropped(int attempted_count, int queued_ok) {
    return attempted_count > 0 && queued_ok == 0;
  }

  /**
   * dup 時的送達量口徑：各路徑相加會變兩倍，所以每一段時間只算「這段送達最多」的那條，累加成一個只增不減的總數。
   *
   * 不可以直接取累計值最大的那條：載了半場的路徑斷掉之後它的累計值不再動，另一條要追很久才超過，
   * 這段期間速率會算成 0，自動碼率就一路砍到底。
   */
  class delivered_total_t {
  public:
    /// 一段多長。太短時每次只有其中一條收到 ACK，逐次取大者加起來又會接近兩條的總和
    static constexpr std::uint64_t STEP_US = 100000;

    /// @param paths 各路徑的 (unique_path_id, 累計送達位元組)；新出現的路徑只記起點
    std::uint64_t update(const std::vector<std::pair<std::uint64_t, std::uint64_t>> &paths, std::uint64_t now_us) {
      if (_last_us != 0 && now_us >= _last_us && now_us - _last_us < STEP_US) {
        return _total;
      }
      _last_us = now_us;
      std::uint64_t best = 0;
      std::unordered_map<std::uint64_t, std::uint64_t> next;
      for (const auto &[id, bytes] : paths) {
        const auto it = _seen.find(id);
        if (it != _seen.end() && bytes > it->second) {
          best = std::max(best, bytes - it->second);
        }
        next[id] = bytes;
      }
      _seen = std::move(next);
      _total += best;
      return _total;
    }

  private:
    std::unordered_map<std::uint64_t, std::uint64_t> _seen;
    std::uint64_t _total = 0;
    std::uint64_t _last_us = 0;
  };

  /**
   * 自動碼率看的「線路塞了多久」：各合格路徑的 RTT 比自己最低值多出來的量，取最小的那條（微秒）。
   * 控制連線可能正走在慢或塞住的那條，拿它的 RTT 來砍碼率，就是讓慢路拖累快路。沒有路徑回 -1。
   */
  [[nodiscard]] inline std::int64_t least_queueing_us(std::span<const std::pair<std::uint64_t, std::uint64_t>> smoothed_and_min) {
    std::int64_t best = -1;
    for (const auto &[smoothed, lowest] : smoothed_and_min) {
      const std::int64_t extra = smoothed > lowest ? (std::int64_t) (smoothed - lowest) : 0;
      best = best < 0 ? extra : std::min(best, extra);
    }
    return best;
  }

  /// §Q-STALE 在 dup 時改看最通暢的那條：用最小的逐路徑深度代表「最通暢的路徑還堆多少」；沒有路徑回 0
  [[nodiscard]] inline std::int64_t min_depth(const std::int64_t *depths, std::size_t count) {
    std::int64_t best = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < count; ++i) {
      best = std::min(best, depths[i]);
    }
    return count == 0 ? 0 : best;
  }

  /**
   * §Q-DUP LIGHT：總頻寬不夠兩份時自動只加送關鍵幀與聲音的狀態機（FULL ↔ LIGHT）。
   *
   * 兩條路常共用同一條對外線路（例如家裡上傳）。全送兩份把它塞滿時，兩條會一起排隊、一起掉，
   * 比只送一份還差。既有的「慢的那條不拖累快的」看的是最通暢那條，處理不了兩條一起塞。
   * LIGHT 時影像只在主載路徑送完整的一份，其他合格路徑只送關鍵幀（keyFrame／重送的 IDR），聲音照舊每條都送；
   * 沒有協商 dup 的場次不會用到這裡，行為跟以前逐項相同。
   *
   * 進入 LIGHT 看「每條路都塞」：每條合格路徑的排隊時間都超過自己那條的門檻（見 queueing_threshold_us）
   * 持續約 1 秒，或短時間內 allDropped 反覆增加。開場 OPENING_US 內不判斷。
   * 另一種是只有一條跟得上、其他都持續落後 LIGHT_LAGGING_US：落後那條的複本晚幾百毫秒才到，補不了快的那條，
   * 還讓跟在後面的聲音一起遲到。也改成只送關鍵幀與聲音，那條排空後，快的一斷才接得上。
   * 回 FULL 靠試：LIGHT 時通暢只代表一份放得下，不代表兩份放得下，所以通暢一段時間後定時試回 FULL；
   * 試回去後很快又塞，下次等待加倍（10 秒起、上限 2 分鐘），避免來回跳。
   * rtt_min 偏低或路徑本來就抖時，排隊可能永遠超過門檻、通暢永遠不成立，那就永遠回不去 FULL；
   * 所以 LIGHT 超過 max(60 秒, 2 倍 probe_wait) 且最後 10 秒 allDropped 沒增加時，就算不通暢也試回一次（probe_forced）。
   */
  enum class mode_e {
    full,  ///< 現況：影像與聲音在每條合格路徑各送一份
    light, ///< 非關鍵幀只走主載路徑，其他合格路徑只送關鍵幀；聲音照舊每條都送
  };

  /// LIGHT 進入門檻下限（µs）：每條路徑的門檻至少這麼高。
  /// 比自動碼率的嚴重膨脹門檻（多 200ms）早，又比一般抖動（幾 ms）大很多：
  /// 先減掉一份複本是可逆的輕手段，連一份都塞不下時，再由自動碼率看主載那條的排隊時間降碼率。
  constexpr std::int64_t LIGHT_QUEUEING_US = 25000;
  /// 門檻上限（µs）：RTT 很長的遠端線路抖動也跟著大，固定下限會把抖動誤判成塞車；
  /// 但門檻也不能無上限，否則真的塞住時反應太慢。逐路徑門檻見 queueing_threshold_us。
  constexpr std::int64_t LIGHT_QUEUEING_MAX_US = 60000;

  /// 一條路徑的 LIGHT 門檻（µs）：下限與 rtt_min 的四分之一取大、上限 60ms。
  /// 逐路徑比較：每條路都超過自己的門檻才算「一起塞」（只有一條超過不進 LIGHT）。
  [[nodiscard]] inline std::int64_t queueing_threshold_us(std::uint64_t rtt_min_us) {
    return std::max(LIGHT_QUEUEING_US,
                    (std::int64_t) std::min<std::uint64_t>(rtt_min_us / 4, (std::uint64_t) LIGHT_QUEUEING_MAX_US));
  }
  /// 持續超過門檻多久才進 LIGHT（約 1 秒；短暫尖峰不算）
  constexpr std::uint64_t LIGHT_SUSTAINED_US = 1000000;
  /// 只剩一條跟得上時，其他路徑持續落後多久才進 LIGHT；試回 FULL 期間縮短
  constexpr std::uint64_t LIGHT_LAGGING_US = 3000000;
  constexpr std::uint64_t LIGHT_LAGGING_PROBE_US = 500000;
  /// allDropped 加速條件的視窗與下限：2 秒內累計增加這麼多段「所有路徑都沒送出」才進 LIGHT。
  /// least_queueing_us 看的是 smoothed 與 rtt_min 的差；塞久了 rtt_min 跟著爬升會把排隊量低估，
  /// 這時 allDropped 比較不會騙人（而且只有每條有嘗試的路徑都失敗才會增加，單一條塞住不會觸發）。
  constexpr std::uint64_t LIGHT_ALL_DROPPED_WINDOW_US = 2000000;
  constexpr std::uint64_t LIGHT_ALL_DROPPED_MIN = 16;
  /// LIGHT 後至少待多久才試回 FULL；試回去後很快又塞，下次等待加倍、上限約 2 分鐘。
  constexpr std::uint64_t LIGHT_PROBE_MIN_US = 10000000;
  constexpr std::uint64_t LIGHT_PROBE_MAX_US = 300000000;
  /// 試回 FULL 時已經知道剛剛放不下，一塞就退回：不等滿 LIGHT_SUSTAINED_US，丟一段就算
  constexpr std::uint64_t LIGHT_PROBE_SUSTAINED_US = 200000;
  /// 剛進 LIGHT 這段時間先等線路排空，自動碼率不要跟著降（見 light_mode_t::shedding）
  constexpr std::uint64_t LIGHT_DRAIN_US = 1500000;
  /// LIGHT／standby 不載影像的路徑至少這麼久要有一個封包，否則對方會當成斷線，反覆斷開又接回
  constexpr std::uint64_t KEEP_WARM_US = 200000;
  /// 試回 FULL 之前先逐步加量：非主載路徑依序多收 1/4、2/4、3/4 的影像，每級這麼久；主載一排隊或丟段就停。
  /// 一口氣加倍的話，線路放不下時每試一次畫面就頓一下（實測最長 480 ms）
  constexpr std::uint64_t LIGHT_RAMP_STEP_US = 600000;
  constexpr unsigned LIGHT_RAMP_STEPS = 3;
  /// 試回 FULL 後這麼短時間內又進 LIGHT＝試失敗，下一次等待加倍；FULL 活滿 PROBE_OK 才把等待重置回下限。
  constexpr std::uint64_t LIGHT_PROBE_FAST_FAIL_US = 10000000;
  constexpr std::uint64_t LIGHT_PROBE_OK_US = 30000000;
  /// LIGHT→FULL 試探前，主載路徑要先通暢這麼久（排隊不超過門檻、且 allDropped 沒有再增加）。
  constexpr std::uint64_t LIGHT_CALM_US = 2000000;
  /// LIGHT 待太久的強制試回下限（µs）：通暢永遠不成立時，待超過 max(這個值, 2 倍 probe_wait) 就算不通暢也試回一次。
  constexpr std::uint64_t LIGHT_FORCED_MIN_US = 60000000;
  /// 強制試回前 allDropped 的穩定時間（µs）：最後這段時間都沒有「所有路徑都沒送出」增加，才試回。
  constexpr std::uint64_t LIGHT_FORCED_STABLE_US = 10000000;

  /// LIGHT 要待超過多久才強制試回 FULL（µs）：max(60 秒, 2 倍這次的 probe_wait)。
  [[nodiscard]] inline std::uint64_t forced_probe_after_us(std::uint64_t probe_wait_us) {
    const std::uint64_t doubled = probe_wait_us > std::numeric_limits<std::uint64_t>::max() / 2
                                      ? std::numeric_limits<std::uint64_t>::max()
                                      : probe_wait_us * 2;
    return std::max(LIGHT_FORCED_MIN_US, doubled);
  }
  /// 主載路徑消失／停住時的救援：立刻回 FULL 一小段，這段時間內不因塞車再進 LIGHT（斷線救援是 LIGHT 的本意）。
  constexpr std::uint64_t LIGHT_RESCUE_FULL_US = 5000000;
  /// 主載路徑停住判定的時間下限與上限（µs，見 primary_stall_us）。
  /// 舊的固定 2 秒在主載真的斷掉時畫面要停 2 秒以上才救援；新判定跟主載 smoothed_rtt 連動，
  /// 有資料在途中卻等不到送達進步時，超過這個時間就換人（且還要別條合格路徑在這段時間有進步、或沒有資料在途中）。
  constexpr std::uint64_t PRIMARY_STALL_MIN_US = 300000;
  constexpr std::uint64_t PRIMARY_STALL_MAX_US = 700000;

  /// 主載停住要等多久（µs）：max(300ms, smoothed_rtt 的 2 倍)，上限 700ms。
  [[nodiscard]] inline std::uint64_t primary_stall_us(std::uint64_t smoothed_rtt_us) {
    if (smoothed_rtt_us > PRIMARY_STALL_MAX_US / 2) {
      return PRIMARY_STALL_MAX_US;
    }
    return std::max(PRIMARY_STALL_MIN_US, smoothed_rtt_us * 2);
  }

  /// §Q-DUP-CUT 主路靜默下限（µs）：LIGHT 時主載有資料在途中、送達量超過門檻沒有任何進步、
  /// 而另一條這段期間有進步，就先把影像同時送到那條（見 light_mode_t 的 cutaway）。
  /// 下限 60ms 擋 ACK 合併的延遲（client 可能把 ACK 攢一批再送；每張約 16ms，60ms 是約 4 張），
  /// 高 RTT 時改看 3 倍 smoothed_rtt。
  constexpr std::uint64_t CUT_MIN_US = 60000;
  /// §Q-DUP-CUT 切到存活路徑時碼率上限的保守比例（%）：bandwidth_estimate 是估計值，留餘裕給聲音與標頭。
  constexpr std::int64_t CUT_CEILING_PCT = 85;

  /// 主載靜默（送達量沒有進步）超過多久算「沒有任何 ACK」（µs）：max(3×smoothed_rtt, CUT_MIN_US)；溢位時飽和。
  [[nodiscard]] inline std::uint64_t cut_threshold_us(std::uint64_t smoothed_rtt_us) {
    if (smoothed_rtt_us > std::numeric_limits<std::uint64_t>::max() / 3) {
      return std::numeric_limits<std::uint64_t>::max();
    }
    return std::max(3 * smoothed_rtt_us, CUT_MIN_US);
  }

  /// §Q-DUP-CUT 存活路徑能承受的碼率上限（kbps）：該路徑 bandwidth_estimate（bytes/sec）換 kbps 再打 CUT_CEILING_PCT。
  /// 量不到（0）回 0＝不夾，呼叫端不套用。
  [[nodiscard]] inline std::int64_t cut_ceiling_kbps(std::uint64_t bandwidth_bytes_per_sec) {
    if (bandwidth_bytes_per_sec == 0) {
      return 0;
    }
    if (bandwidth_bytes_per_sec > (std::uint64_t) std::numeric_limits<std::int64_t>::max() / 8) {
      return std::numeric_limits<std::int64_t>::max();
    }
    const std::uint64_t kbps = bandwidth_bytes_per_sec * 8 / 1000 * (std::uint64_t) CUT_CEILING_PCT / 100;
    return (std::int64_t) std::min<std::uint64_t>(kbps, (std::uint64_t) std::numeric_limits<std::int64_t>::max());
  }

  /// §Q-DUP-CUT 純判定：主載有資料在途中（有在送）、送達量自 quiet_since_us 起超過門檻沒有進步、
  /// 且另一條合格路徑在這段期間有進步（other_progressed_since）時回 true。
  /// quiet_since_us 是「主載上次進步或閒置重置的時刻」（由 light_mode_t 維護；bytes_in_transit=0 時
  /// 每次重置，所以靜止畫面／閒置沒東西送時不會誤判）。
  [[nodiscard]] inline bool primary_cut(std::uint64_t now_us, std::uint64_t quiet_since_us,
                                        std::uint64_t smoothed_rtt_us, bool has_in_transit,
                                        bool other_progressed_since) {
    return has_in_transit && other_progressed_since && quiet_since_us != 0 && now_us >= quiet_since_us &&
           now_us - quiet_since_us > cut_threshold_us(smoothed_rtt_us);
  }
  /// 主載路徑遲滯：換人至少隔這麼久（避免每張換），而且候選要比現主載好超過下一項才算更好。
  constexpr std::uint64_t PRIMARY_MIN_DWELL_US = 5000000;
  constexpr std::int64_t PRIMARY_HYST_US = 10000;
  constexpr std::int64_t PRIMARY_HYST_RTT_US = 5000;
  /// LIGHT 時非強制換主載的附加條件：現主載的排隊時間要超過自己那條的門檻（queueing_threshold_us）。
  /// LIGHT 後主載載著完整影像、其他路徑只載關鍵幀，排隊時間本來就比較高；
  /// 只看相對差會在「主載載重、別條閒置」之間來回換，沒有附加條件擋不住。

  /// 一條合格路徑在狀態機評估當下需要的欄位（由 quic_server.cpp 從 picoquic_path_t 抄過來）
  struct sample_t {
    std::uint64_t id = 0;              ///< unique_path_id
    std::int64_t queueing_us = -1;     ///< smoothed_rtt − rtt_min（負的＝不知道）；由呼叫端先夾成 ≥ 0 再傳入也可以
    std::uint64_t smoothed_rtt_us = 0;
    std::uint64_t rtt_min_us = 0;        ///< rtt_min（逐路徑門檻用）
    std::uint64_t bytes_in_transit = 0;  ///< bytes_in_transit（停住判定用：0＝沒有資料在途中）
    std::uint64_t progress_bytes = 0;  ///< 累計已送達位元組（path->delivered），停住判定用
    bool standby = false;              ///< §CELL-BIND：這條是對方標 backup 的計量路徑（主載只在沒有別條時才選它）
  };

  /// 狀態改變的原因（給 log 與測試）
  enum class reason_e {
    none,
    queueing,        ///< FULL→LIGHT：最小排隊時間持續超過門檻
    all_dropped,     ///< FULL→LIGHT：短時間內 allDropped 反覆增加
    probe_calm,      ///< LIGHT→FULL：通暢一段時間後試回去
    probe_forced,    ///< LIGHT→FULL：待太久且最後一段 allDropped 沒增加，就算不通暢也試回去
    primary_gone,    ///< LIGHT→FULL：主載路徑移出複製集（救援）
    primary_stalled, ///< LIGHT→FULL：主載路徑明顯停住（救援）
    copies_late,     ///< FULL→LIGHT：只有一條跟得上，其他路徑的複本持續落後
    rejoined,        ///< FULL→LIGHT：LIGHT 中只剩一條、另一條又回來，接著 LIGHT
    too_few_paths,   ///< LIGHT→FULL：合格路徑剩不到兩條（主載還在，沒有救援的必要）
  };

  [[nodiscard]] inline const char *reason_name(reason_e reason) {
    switch (reason) {
      case reason_e::queueing: return "queueing";
      case reason_e::all_dropped: return "all_dropped";
      case reason_e::probe_calm: return "probe_calm";
      case reason_e::probe_forced: return "probe_forced";
      case reason_e::primary_gone: return "primary_gone";
      case reason_e::primary_stalled: return "primary_stalled";
      case reason_e::copies_late: return "copies_late";
      case reason_e::rejoined: return "rejoined";
      case reason_e::too_few_paths: return "too_few_paths";
      case reason_e::none: return "none";
    }
    return "none";
  }

  /// 一次 update 的結果：changed 為真時呼叫端印一行狀態改變 log；其餘欄位是當下數字（進 log 與餵自動碼率用）
  struct transition_t {
    bool changed = false;
    unsigned ramp_stopped_at = 0;  ///< 這次停掉加量試探時加到四分之幾（0＝沒有停），呼叫端印一行
    mode_e to = mode_e::full;
    reason_e reason = reason_e::none;
    std::int64_t least_queueing_us = -1;    ///< 各合格路徑排隊時間的最小值（沒有合格路徑是 -1）
    std::int64_t primary_queueing_us = -1;  ///< 主載路徑的排隊時間；LIGHT 時自動碼率改看這條（見 light_mode_t）
    std::uint64_t all_dropped = 0;          ///< 呼叫端傳入的 allDropped 累計
    std::uint64_t primary_id = 0;           ///< 主載路徑 id；has_primary 為假時無意義
    bool has_primary = false;
    bool cut_active = false;              ///< §Q-DUP-CUT：主路靜默超過門檻、影像同時送到存活路徑（不換模式、不換主載）
    bool cut_changed = false;             ///< 這次 update cutaway 開／關或存活路徑換人（給 log 用，不算模式改變）
    std::uint64_t cut_survivor_id = 0;    ///< §Q-DUP-CUT 存活路徑 id；cut_active 為假時無意義
    std::int64_t cut_queueing_us = -1;    ///< §Q-DUP-CUT 存活路徑的排隊時間（cut 時自動碼率改看這條）
    std::uint64_t probe_wait_us = LIGHT_PROBE_MIN_US;  ///< 這段 LIGHT（或下次 LIGHT）試回去前的等待
  };

  /// LIGHT 時這一段影像該不該排上這條路徑。FULL、關鍵幀、或「同 FEC 群組含關鍵幀的 parity」一律每條都送；
  /// 其餘 LIGHT 的非關鍵幀只有主載路徑。聲音不走這個函式（照舊每條都送，由呼叫端直接排）。
  [[nodiscard]] inline bool video_on_path(mode_e mode, bool all_paths, std::uint64_t path_id, std::uint64_t primary_id) {
    return mode == mode_e::full || all_paths || path_id == primary_id;
  }

  /// §CELL-BIND：非關鍵幀在 standby（計量）路徑送不送。與 LIGHT 正交——FULL 時也一樣套用：
  /// standby 路徑只收關鍵幀（含關鍵幀群組的 parity，由呼叫端的 all_paths 先判）與聲音；
  /// 只剩 standby 路徑時照常全送（接手全部影像）。聲音不走這個函式（照舊每條合格路徑都送）。
  [[nodiscard]] inline bool video_on_path(mode_e mode, bool all_paths, std::uint64_t path_id, std::uint64_t primary_id,
                                          bool is_standby, bool only_standby) {
    return video_on_path(mode, all_paths, path_id, primary_id) && (!is_standby || only_standby || all_paths);
  }

  class light_mode_t {
  public:
    /// standby 代班交還：非 standby 連續送達這麼久，中間的空檔不超過 CARRY_GAP_US
    static constexpr std::uint64_t CARRY_RETURN_US = 2000000;
    static constexpr std::uint64_t CARRY_GAP_US = 500000;

    /// 塞車正由「少送一份」處理（FULL 正在累積條件，或剛進 LIGHT 還在排空）：自動碼率這時先不降，
    /// 否則同一次塞車降兩遍，畫質白白掉一半。FULL 的累積最多 LIGHT_SUSTAINED_US，不會一直擋著。
    [[nodiscard]] bool shedding(std::uint64_t now_us) const {
      if (_mode == mode_e::light) {
        if (_ramp_since_us != 0) {
          return true;  // 加量試探造成的排隊由試探自己收掉
        }
        return now_us >= _light_since_us && now_us - _light_since_us < LIGHT_DRAIN_US;
      }
      return _queue_since_us != 0;
    }

    /// §CELL-BIND：standby 是否正在代班（呼叫端這時要把全部影像也排給它）
    [[nodiscard]] bool standby_carry() const {
      return _standby_carry;
    }

    /// §Q-DUP-CUT：主路靜默時影像是否同時送到存活路徑（呼叫端以最近一次 update 的 transition 為準）
    [[nodiscard]] bool cutaway() const {
      return _cut_active;
    }
    [[nodiscard]] std::uint64_t cut_survivor_id() const {
      return _cut_active ? _cut_survivor_id : 0;
    }

    /// 試探加量中：非主載路徑這時要多收四分之幾的影像（0＝沒在試探）
    [[nodiscard]] unsigned ramp_quarters() const {
      if (_mode != mode_e::light || _ramp_since_us == 0 || _last_us < _ramp_since_us) {
        return 0;
      }
      return (unsigned) std::min<std::uint64_t>(LIGHT_RAMP_STEPS, 1 + (_last_us - _ramp_since_us) / LIGHT_RAMP_STEP_US);
    }

    /// 重置成剛開場的 FULL（dup 關掉時呼叫端在 drain 裡呼叫；場次之間不帶狀態）
    void reset() {
      *this = light_mode_t{};
    }

    [[nodiscard]] mode_e mode() const {
      return _mode;
    }
    [[nodiscard]] bool in_light() const {
      return _mode == mode_e::light;
    }
    [[nodiscard]] bool has_primary() const {
      return _has_primary;
    }
    [[nodiscard]] std::uint64_t primary_id() const {
      return _has_primary ? _primary_id : 0;
    }
    [[nodiscard]] std::uint64_t probe_wait_us() const {
      return _probe_wait_us;
    }

    /**
     * 評估一次。呼叫端在每批 drain 開頭（複製集與逐路徑 RTT 已數好）呼叫一次。
     * @param now_us 現在時刻（µs，單調；倒退時所有計時重新起算）
     * @param samples 合格路徑樣本（已篩選；少於兩條時不進 LIGHT，只做主載/救援的收尾）
     * @param all_dropped_total 「所有有嘗試的路徑都沒送出」的整場累計（只增不減，倒退時視窗重算）
     * @param opened_us 複製集第一次有路徑的時刻；0＝用第一次呼叫的時刻（開場 OPENING_US 內不判斷）
     */
    transition_t update(std::uint64_t now_us, std::span<const sample_t> samples,
                        std::uint64_t all_dropped_total, std::uint64_t opened_us) {
      transition_t tr;
      tr.all_dropped = all_dropped_total;

      if (_last_us != 0 && now_us < _last_us) {
        // 時鐘倒退：所有以時刻差判定的邏輯都假設單調，倒退就全部重新起算，不猜方向。
        _queue_since_us = 0;
        _lag_since_us = 0;
        _calm_since_us = 0;
        _drop_window_active = false;
        _full_since_us = now_us;
        _light_since_us = _mode == mode_e::light ? now_us : 0;
        _ramp_since_us = 0;
        _primary_since_us = now_us;
        _primary_progress_us = now_us;
        _last_progress_by_path.clear();
        _progress_changed_us.clear();
        _forced_stable_since_us = 0;
        _rescue_until_us = 0;
        _carry_ok_since_us = 0;
        _cut_active = false;  // §Q-DUP-CUT：時鐘倒退全部重算，cutaway 不留舊狀態
        _cut_survivor_id = 0;
        _cut_prev_active = false;
        _cut_prev_survivor_id = 0;
        _opened_us = now_us;
      }
      _last_us = now_us;
      if (_opened_us == 0) {
        _opened_us = opened_us != 0 ? opened_us : now_us;
      }
      const std::uint64_t opened = opened_us != 0 ? opened_us : _opened_us;
      const bool opening = now_us >= opened && now_us - opened < OPENING_US;

      // §CELL-BIND：least 只看非 standby 樣本（standby 只載關鍵幀與聲音，排隊本來就低，
      // 算進去會讓自動碼率以為線路沒塞；只剩 standby 時才看它們）。
      bool any_nonstandby = false;
      for (const auto &s : samples) {
        if (!s.standby) {
          any_nonstandby = true;
        }
      }
      std::int64_t least = -1;
      for (const auto &s : samples) {
        if (any_nonstandby && s.standby) {
          continue;
        }
        if (s.queueing_us >= 0) {
          least = least < 0 ? s.queueing_us : std::min(least, s.queueing_us);
        }
      }
      const sample_t *primary_before = _has_primary ? find(samples, _primary_id) : nullptr;
      const bool primary_missing = _has_primary && primary_before == nullptr;
      const bool was_light = _mode == mode_e::light;
      const std::uint64_t old_primary_id = _has_primary ? _primary_id : 0;
      // §CELL-BIND：主載還在樣本裡時以它的 standby 身份為準（同 id 的路徑可能中途被對方標成 standby）。
      const bool turned_standby = primary_before != nullptr && !_primary_standby && primary_before->standby;
      if (primary_before != nullptr) {
        _primary_standby = primary_before->standby;
      }
      // 主載消失前的身分要在選新主載之前記下：新主載選完 _primary_standby 就變了。
      const bool primary_was_nonstandby = _has_primary && !_primary_standby;
      const bool all_standby = !samples.empty() && std::all_of(samples.begin(), samples.end(),
                                                               [](const sample_t &s) { return s.standby; });

      const auto finish = [this, &tr, &samples, least](bool changed, mode_e to, reason_e reason) {
        tr.changed = changed;
        tr.to = to;
        tr.reason = reason;
        tr.least_queueing_us = least;
        const sample_t *p = _has_primary ? find(samples, _primary_id) : nullptr;
        tr.primary_queueing_us = p != nullptr ? p->queueing_us : -1;
        tr.has_primary = _has_primary;
        tr.primary_id = _has_primary ? _primary_id : 0;
        // §Q-DUP-CUT：cutaway 只在 LIGHT 存在（回 FULL 的這一拍就收掉）；cut_changed 與模式改變分開：
        // 誤判進出 cutaway 只多／少送一份複本，不可讓呼叫端當成換模式（也不要求 IDR）。
        if (_mode != mode_e::light) {
          _cut_active = false;
          _cut_survivor_id = 0;
        }
        tr.cut_active = _cut_active;
        tr.cut_survivor_id = _cut_active ? _cut_survivor_id : 0;
        const sample_t *surv = _cut_active ? find(samples, _cut_survivor_id) : nullptr;
        tr.cut_queueing_us = surv != nullptr ? surv->queueing_us : -1;
        tr.cut_changed = (_cut_active != _cut_prev_active) ||
                         (_cut_active && _cut_survivor_id != _cut_prev_survivor_id);
        _cut_prev_active = _cut_active;
        _cut_prev_survivor_id = _cut_active ? _cut_survivor_id : 0;
        tr.probe_wait_us = _probe_wait_us;
        return tr;
      };

      if (samples.size() < 2) {
        // 一條以下 LIGHT 沒有意義（只剩主載在送，跟 FULL 一樣）。主載是消失的那條、只剩別條時是救援：
        // 回 FULL 一小段（存活的那條在 LIGHT 時只收過關鍵幀，畫面補不回來，要靠這一小段把影像送齊）。
        // §CELL-BIND：主載（非 standby）消失、只剩一條 standby 也是救援——和 LIGHT 的 primary_gone
        // 走同一條路（回 FULL 並由呼叫端要一張 IDR）：FULL 時 standby 也只收關鍵幀與聲音，
        // 主載一斷，非關鍵幀就沒人送，接手路徑要一張 IDR 才補得回缺口。
        const bool rescue = (was_light && _has_primary && samples.size() == 1 && samples[0].id != old_primary_id) ||
                            (primary_was_nonstandby && samples.size() == 1 && samples[0].standby &&
                             samples[0].id != old_primary_id);
        _standby_carry = false;  // 只有一條時本來就全送
        _cut_active = false;     // §Q-DUP-CUT：樣本不到兩條沒有存活路徑可送，cutaway 收掉
        _cut_survivor_id = 0;
        _mode = mode_e::full;
        _full_was_probe = false;
        _full_since_us = now_us;
        _light_since_us = 0;
        _calm_since_us = 0;
        _queue_since_us = 0;
        _lag_since_us = 0;
        _drop_window_active = false;
        if (samples.size() == 1) {
          if (!_has_primary || _primary_id != samples[0].id) {
            select_primary(samples[0], now_us);
          }
        } else {
          _has_primary = false;
        }
        _resume_light = !rescue && (was_light || (_resume_light && samples.size() == 1));
        if (rescue) {
          _rescue_until_us = now_us + LIGHT_RESCUE_FULL_US;
          return finish(true, mode_e::full, reason_e::primary_gone);
        }
        return finish(was_light, mode_e::full, reason_e::too_few_paths);
      }

      // 逐路徑進步時刻：停住判定要知道「別的路徑在主載停住這段時間有沒有進步」。
      // 第一次看到的路徑先記當下（基準在那一刻，之後再改變才算這段時間有進步）；離開樣本的路徑不保留。
      {
        std::unordered_map<std::uint64_t, std::uint64_t> seen;
        std::unordered_map<std::uint64_t, std::uint64_t> changed;
        seen.reserve(samples.size() * 2);
        changed.reserve(samples.size() * 2);
        for (const auto &s : samples) {
          const auto prev = _last_progress_by_path.find(s.id);
          const auto prev_changed = _progress_changed_us.find(s.id);
          const std::uint64_t changed_at =
              (prev != _last_progress_by_path.end() && prev->second == s.progress_bytes &&
               prev_changed != _progress_changed_us.end())
                  ? prev_changed->second
                  : now_us;
          seen[s.id] = s.progress_bytes;
          changed[s.id] = changed_at;
        }
        _last_progress_by_path = std::move(seen);
        _progress_changed_us = std::move(changed);
      }

      // standby 代班中：非 standby 的路徑重新連續送達一段時間才交還（這段時間兩邊都全送，交還時沒有缺口）
      if (_standby_carry) {
        bool progressing = false;
        for (const auto &s : samples) {
          if (!s.standby && now_us - _progress_changed_us[s.id] < CARRY_GAP_US) {
            progressing = true;
          }
        }
        if (!progressing) {
          _carry_ok_since_us = 0;
        } else if (_carry_ok_since_us == 0) {
          _carry_ok_since_us = now_us;
        } else if (now_us - _carry_ok_since_us >= CARRY_RETURN_US) {
          _standby_carry = false;
          _carry_ok_since_us = 0;
          if (const sample_t *best = best_sample(samples, 0)) {
            select_primary(*best, now_us);
            primary_before = best;
          }
        }
      }

      // 主載選路：排隊最少、其次 RTT 最低；已有主載時要遲滯（駐留時間＋明顯比較好才換），消失才馬上換。
      // LIGHT 時非強制換主載還要現主載排隊超過自己那條的門檻（載重／閒置不對稱，見 queueing_threshold_us）。
      if (primary_before == nullptr) {
        if (const sample_t *best = best_sample(samples, 0)) {
          select_primary(*best, now_us);
        }
      } else {
        if (primary_before->progress_bytes != _primary_progress) {
          _primary_progress = primary_before->progress_bytes;
          _primary_progress_us = now_us;
        } else if (primary_before->bytes_in_transit == 0) {
          // 沒有資料在途中（靜止畫面、沒聲音時本來就不會進步）：停住計時重來，不可誤判停住。
          _primary_progress_us = now_us;
        }
        const sample_t *cand = best_sample(samples, 0);
        if (!_standby_carry && cand != nullptr && cand->id != _primary_id && primary_before->standby && !cand->standby) {
          select_primary(*cand, now_us);  // 有非 standby 可用就馬上交還，不等遲滯
        } else if (!_standby_carry && cand != nullptr && cand->id != _primary_id && now_us >= _primary_since_us &&
            now_us - _primary_since_us >= PRIMARY_MIN_DWELL_US && better(*cand, *primary_before) &&
            (_mode == mode_e::full || primary_before->queueing_us > queueing_threshold_us(primary_before->rtt_min_us))) {
          select_primary(*cand, now_us);
        }
      }

      // §Q-DUP-CUT：LIGHT 時主載有資料在途中但送達量超過門檻（max(3×RTT, 60ms)）沒有進步、
      // 另一條合格路徑這段期間有進步 → 影像同時送到那條（路由在 quic_server.cpp）。不換主載、
      // 不回 FULL、不要求 IDR；主載恢復進步的下一拍就不再成立（上面的進步計時已重置），
      // 照現有選路（遲滯＋駐留）決定主載歸屬，不另立一套切換規則。
      // primary_stalled 救援（換主載＋FULL＋IDR）仍在 primary_stall_us 到時照舊——RTT 4ms 時
      // cutaway 在約 60ms 先接上，救援的 300ms 不必先付（IDR 留給真的救援與 client 的既有要求）。
      _cut_active = false;
      _cut_survivor_id = 0;
      if (_mode == mode_e::light && !_standby_carry && !opening && primary_before != nullptr &&
          primary_before->id == _primary_id && !primary_before->standby) {
        if (const sample_t *surv = cut_survivor(samples, _primary_id, _primary_progress_us); surv != nullptr &&
            primary_cut(now_us, _primary_progress_us, primary_before->smoothed_rtt_us,
                        primary_before->bytes_in_transit > 0, true)) {
          _cut_active = true;
          _cut_survivor_id = surv->id;
        }
      }

      // 救援：LIGHT 時主載移出複製集，或主載明顯停住 → 馬上換到別條並且立刻回 FULL 一小段。
      // 停住的定義：主載有資料在途中（bytes_in_transit>0）而送達量連續 primary_stall_us(smoothed_rtt) 沒增加
      // （沒資料在途中時上面的計時會重來，靜止畫面沒聲音時不會誤判），且至少有一條別的合格路徑在這段時間
      // 有進步或沒有資料在途中。救援後的 IDR 走 FULL 全合格路徑（見 quic_server.cpp），不會只排在死路。
      // 這是斷線救援：存活路徑在 LIGHT 時只收過關鍵幀，繼續 LIGHT 只會讓缺口越拖越久。
      // §CELL-BIND：FULL 時主載若是唯一的非 standby，別條只有關鍵幀，停住也一樣要救（不等對方判它失效）。
      const bool sole_full = !_standby_carry && any_nonstandby && !_primary_standby && samples.size() ==
                             1 + (std::size_t) std::count_if(samples.begin(), samples.end(), [](const sample_t &s) { return s.standby; });
      const bool stalled = (was_light || sole_full) && primary_before != nullptr && primary_before->id == _primary_id &&
                           primary_before->bytes_in_transit > 0 && now_us >= _primary_progress_us &&
                           now_us - _primary_progress_us >= primary_stall_us(primary_before->smoothed_rtt_us) &&
                           other_path_active_or_idle(samples, _primary_id, _primary_progress_us);
      // §CELL-BIND：FULL 時主載消失、樣本只剩 standby 路徑也是救援（同 primary_gone，呼叫端照樣要 IDR）。
      const bool standby_takeover = all_standby && !_standby_carry && ((primary_missing && primary_was_nonstandby) || turned_standby);
      if ((was_light && primary_missing) || stalled || standby_takeover) {
        if (stalled) {
          if (const sample_t *best = best_sample(samples, _primary_id)) {
            select_primary(*best, now_us);
            _standby_carry = best->standby;  // 停住的那條還算合格：不標記的話 standby 仍只拿得到關鍵幀
            _carry_ok_since_us = 0;
          }
        }
        _mode = mode_e::full;
        _full_was_probe = false;
        _full_since_us = now_us;
        _light_since_us = 0;
        _rescue_until_us = now_us + LIGHT_RESCUE_FULL_US;
        _queue_since_us = 0;
        _calm_since_us = 0;
        _drop_window_active = false;
        return finish(true, mode_e::full, stalled ? reason_e::primary_stalled : reason_e::primary_gone);
      }

      if (_resume_light) {
        // 剛剛就放不下兩份，不因為那條斷了一下就重新塞一次
        _resume_light = false;
        _mode = mode_e::light;
        _light_since_us = now_us;
        _ramp_since_us = 0;
        _calm_since_us = 0;
        _forced_stable_since_us = now_us;
        _forced_stable_all_dropped = all_dropped_total;
        return finish(true, mode_e::light, reason_e::rejoined);
      }

      if (opening || now_us < _rescue_until_us) {
        // 開場（量測還不可信）與救援回 FULL 的這一小段都不判斷進 LIGHT；計時重新起算，不累積舊資料。
        _queue_since_us = 0;
        _lag_since_us = 0;
        _calm_since_us = 0;
        _drop_window_active = false;
        return finish(false, _mode, reason_e::none);
      }

      if (_mode == mode_e::full) {
        // 試回去之後活滿 PROBE_OK 且沒有再進 LIGHT：這次試探成功，等待重置回下限。
        if (_full_was_probe && _full_since_us != 0 && now_us >= _full_since_us &&
            now_us - _full_since_us >= LIGHT_PROBE_OK_US) {
          _probe_wait_us = LIGHT_PROBE_MIN_US;
          _full_was_probe = false;
        }
        const bool probing = _full_was_probe && now_us >= _full_since_us && now_us - _full_since_us < LIGHT_PROBE_FAST_FAIL_US;
        bool queue_cond = false;
        // 逐路徑比較：每條合格路徑的排隊時間都超過自己的門檻才算「一起塞」；不知道排隊時間的路徑不算。
        bool all_congested = false;
        {
          bool any_known = false;
          all_congested = true;
          for (const auto &s : samples) {
            // §CELL-BIND：standby 只載關鍵幀，排隊低不代表兩條都通暢；只看非 standby（和 least 同口徑）
            if (any_nonstandby && s.standby) {
              continue;
            }
            if (s.queueing_us < 0) {
              continue;
            }
            any_known = true;
            if (s.queueing_us <= queueing_threshold_us(s.rtt_min_us)) {
              all_congested = false;
            }
          }
          all_congested = all_congested && any_known;
        }
        if (all_congested) {
          if (_queue_since_us == 0) {
            _queue_since_us = now_us;
          }
          queue_cond = now_us - _queue_since_us >= (probing ? LIGHT_PROBE_SUSTAINED_US : LIGHT_SUSTAINED_US);
        } else {
          _queue_since_us = 0;
        }
        bool lag_cond = false;
        if (copies_lagging(samples)) {
          if (_lag_since_us == 0) {
            _lag_since_us = now_us;
          }
          lag_cond = now_us - _lag_since_us >= (probing ? LIGHT_LAGGING_PROBE_US : LIGHT_LAGGING_US);
        } else {
          _lag_since_us = 0;
        }
        bool drop_cond = false;
        if (!_drop_window_active) {
          _drop_window_active = true;
          _drop_window_start_us = now_us;
          _drop_window_base = all_dropped_total;
        } else if (all_dropped_total < _drop_window_base || now_us < _drop_window_start_us) {
          _drop_window_start_us = now_us;
          _drop_window_base = all_dropped_total;
        } else if (now_us - _drop_window_start_us >= LIGHT_ALL_DROPPED_WINDOW_US) {
          _drop_window_start_us = now_us;
          _drop_window_base = all_dropped_total;
        } else {
          drop_cond = all_dropped_total - _drop_window_base >= (probing ? 1 : LIGHT_ALL_DROPPED_MIN);
        }
        if (queue_cond || drop_cond || lag_cond) {
          // 試回去後很快又進 LIGHT：下一次等待加倍（本段 LIGHT 就用加倍後的等待）。
          if (_full_was_probe && _full_since_us != 0 && now_us >= _full_since_us &&
              now_us - _full_since_us < LIGHT_PROBE_FAST_FAIL_US) {
            back_off_probe();
          }
          _mode = mode_e::light;
          _full_was_probe = false;
          _light_since_us = now_us;
          _ramp_since_us = 0;
          _calm_since_us = 0;
          _forced_stable_since_us = now_us;
          _forced_stable_all_dropped = all_dropped_total;
          _queue_since_us = 0;
          _lag_since_us = 0;
          _drop_window_active = false;
          if (lag_cond && !queue_cond && !drop_cond) {
            // 影像只剩主載在送，主載一定要是跟得上的那條（遲滯可能還留著落後的那條）
            const sample_t *best = best_sample(samples, 0);
            if (best != nullptr && best->id != _primary_id) {
              select_primary(*best, now_us);
            }
            return finish(true, mode_e::light, reason_e::copies_late);
          }
          return finish(true, mode_e::light, queue_cond ? reason_e::queueing : reason_e::all_dropped);
        }
        return finish(false, mode_e::full, reason_e::none);
      }

      // LIGHT：主載通暢一段時間、且待滿這次的等待，才試回 FULL（通暢不代表放得下兩份，要靠試）；
      // 通暢永遠不成立時，待超過強制門檻且最後 10 秒 allDropped 沒增加也試回一次（失敗照樣走加倍等待）。
      const sample_t *prim = _has_primary ? find(samples, _primary_id) : nullptr;
      const std::int64_t prim_q = prim != nullptr ? prim->queueing_us : -1;
      if (_forced_stable_since_us == 0 || all_dropped_total != _forced_stable_all_dropped) {
        _forced_stable_since_us = now_us;
        _forced_stable_all_dropped = all_dropped_total;
      }
      if (prim != nullptr && prim_q >= 0 && prim_q <= queueing_threshold_us(prim->rtt_min_us)) {
        if (_calm_since_us == 0 || all_dropped_total != _calm_all_dropped) {
          _calm_since_us = now_us;
          _calm_all_dropped = all_dropped_total;
        }
      } else {
        _calm_since_us = 0;
      }
      if (_ramp_since_us != 0 && (_calm_since_us == 0 || _calm_since_us > _ramp_since_us || copies_lagging(samples))) {
        // 加量途中主載開始排隊或丟段，或加量的那條自己開始落後：放不下，停掉、重新等（等待加倍）
        tr.ramp_stopped_at = ramp_quarters();
        _ramp_since_us = 0;
        _light_since_us = now_us;
        _calm_since_us = 0;
        back_off_probe();
        return finish(false, mode_e::light, reason_e::none);
      }
      const bool calm_ready = _light_since_us != 0 && now_us >= _light_since_us &&
                              now_us - _light_since_us >= _probe_wait_us && _calm_since_us != 0 &&
                              now_us >= _calm_since_us && now_us - _calm_since_us >= LIGHT_CALM_US;
      const bool forced_ready = _light_since_us != 0 && now_us >= _light_since_us &&
                                now_us - _light_since_us >= forced_probe_after_us(_probe_wait_us) &&
                                _forced_stable_since_us != 0 && now_us >= _forced_stable_since_us &&
                                now_us - _forced_stable_since_us >= LIGHT_FORCED_STABLE_US;
      if (calm_ready && _ramp_since_us == 0) {
        _ramp_since_us = now_us;
      }
      const bool ramp_done = calm_ready && now_us - _ramp_since_us >= LIGHT_RAMP_STEPS * LIGHT_RAMP_STEP_US;
      if (ramp_done || (forced_ready && !calm_ready)) {
        _ramp_since_us = 0;
        _mode = mode_e::full;
        _full_was_probe = true;
        _full_since_us = now_us;
        _light_since_us = 0;
        _calm_since_us = 0;
        _queue_since_us = 0;
        _drop_window_active = false;
        return finish(true, mode_e::full, calm_ready ? reason_e::probe_calm : reason_e::probe_forced);
      }
      return finish(false, mode_e::light, reason_e::none);
    }

  private:
    /// 只有一條跟得上、其他都超過自己的排隊門檻。standby 與不知道排隊時間的路徑不看；還有兩條以上跟得上時互相補得了，不算
    static bool copies_lagging(std::span<const sample_t> samples) {
      std::size_t on_time = 0;
      std::size_t late = 0;
      for (const auto &s : samples) {
        if (s.standby || s.queueing_us < 0) {
          continue;
        }
        ++(s.queueing_us > queueing_threshold_us(s.rtt_min_us) ? late : on_time);
      }
      return on_time == 1 && late >= 1;
    }

    void back_off_probe() {
      _probe_wait_us = std::min(LIGHT_PROBE_MAX_US,
                                _probe_wait_us > LIGHT_PROBE_MAX_US / 2 ? LIGHT_PROBE_MAX_US : _probe_wait_us * 2);
    }

    static const sample_t *find(std::span<const sample_t> samples, std::uint64_t id) {
      for (const auto &s : samples) {
        if (s.id == id) {
          return &s;
        }
      }
      return nullptr;
    }

    /// §Q-DUP-CUT 存活路徑：在 quiet_since_us 之後有送達進步的非 standby 路徑裡，排隊最少、其次 RTT 最低、
    /// 再其次 id 最小（和 best_sample 同一排序，不隨陣列順序抖動）。找不到回 nullptr：
    /// 兩條都沒進步（整條連線可能都停了）或只剩 standby（計量路徑不可多送非關鍵影像）都不算存活路徑。
    const sample_t *cut_survivor(std::span<const sample_t> samples, std::uint64_t primary_id,
                                 std::uint64_t quiet_since_us) const {
      const sample_t *best = nullptr;
      for (const auto &s : samples) {
        if (s.id == primary_id || s.standby) {
          continue;
        }
        const auto it = _progress_changed_us.find(s.id);
        if (it == _progress_changed_us.end() || it->second <= quiet_since_us) {
          continue;
        }
        if (best == nullptr || queueing_or_huge(s.queueing_us) < queueing_or_huge(best->queueing_us) ||
            (queueing_or_huge(s.queueing_us) == queueing_or_huge(best->queueing_us) &&
             (s.smoothed_rtt_us < best->smoothed_rtt_us ||
              (s.smoothed_rtt_us == best->smoothed_rtt_us && s.id < best->id)))) {
          best = &s;
        }
      }
      return best;
    }

    /// 別的合格路徑是否「活著」：在 since_us 之後有送達進步，或現在沒有資料在途中（閒置但沒證據說它死了）。
    /// 全部別的路徑都有資料在途中又都沒進步時不算停住（整條連線可能都停了，換主載也救不了，先不誤判）。
    bool other_path_active_or_idle(std::span<const sample_t> samples, std::uint64_t primary_id,
                                   std::uint64_t since_us) const {
      for (const auto &s : samples) {
        if (s.id == primary_id) {
          continue;
        }
        if (s.bytes_in_transit == 0) {
          return true;
        }
        const auto it = _progress_changed_us.find(s.id);
        if (it != _progress_changed_us.end() && it->second > since_us) {
          return true;
        }
      }
      return false;
    }

    static std::int64_t queueing_or_huge(std::int64_t queueing_us) {
      return queueing_us < 0 ? std::numeric_limits<std::int64_t>::max() / 4 : queueing_us;
    }

    /// 排隊最少、其次 RTT 最低、再其次 id 最小（結果不隨陣列順序抖動）；exclude_id 不為 0 時跳過那條。
    /// §CELL-BIND：只要還有非 standby 樣本，主載永遠不選 standby（它只收精簡內容）；全是 standby
    /// 才從 standby 裡選（接手全部影像）。
    static const sample_t *best_sample(std::span<const sample_t> samples, std::uint64_t exclude_id) {
      const sample_t *best = nullptr;
      for (int pass = 0; pass < 2 && best == nullptr; ++pass) {
        for (const auto &s : samples) {
          if (exclude_id != 0 && s.id == exclude_id) {
            continue;
          }
          if (pass == 0 && s.standby) {
            continue;
          }
          if (best == nullptr || queueing_or_huge(s.queueing_us) < queueing_or_huge(best->queueing_us) ||
              (queueing_or_huge(s.queueing_us) == queueing_or_huge(best->queueing_us) &&
               (s.smoothed_rtt_us < best->smoothed_rtt_us ||
                (s.smoothed_rtt_us == best->smoothed_rtt_us && s.id < best->id)))) {
            best = &s;
          }
        }
      }
      return best;
    }

    /// 候選是否「明顯比現主載好」：排隊時間少超過遲滯，或排隊不差、RTT 明顯比較低。
    static bool better(const sample_t &cand, const sample_t &cur) {
      const std::int64_t cq = queueing_or_huge(cand.queueing_us);
      const std::int64_t uq = queueing_or_huge(cur.queueing_us);
      if (cq + PRIMARY_HYST_US < uq) {
        return true;
      }
      if (cand.queueing_us >= 0 && cur.queueing_us >= 0 && cand.queueing_us <= cur.queueing_us &&
          cand.smoothed_rtt_us < cur.smoothed_rtt_us &&
          cur.smoothed_rtt_us - cand.smoothed_rtt_us > (std::uint64_t) PRIMARY_HYST_RTT_US) {
        return true;
      }
      return false;
    }

    void select_primary(const sample_t &s, std::uint64_t now_us) {
      _has_primary = true;
      _primary_id = s.id;
      _primary_standby = s.standby;  // §CELL-BIND：接手的路徑若是 standby，下次消失判定要用
      _primary_since_us = now_us;
      _primary_progress = s.progress_bytes;
      _primary_progress_us = now_us;
    }

    mode_e _mode = mode_e::full;
    bool _has_primary = false;
    std::uint64_t _primary_id = 0;
    bool _resume_light = false;     ///< LIGHT 中只剩一條而回 FULL：另一條回來就接著 LIGHT
    bool _standby_carry = false;    ///< §CELL-BIND：非 standby 的主載停住，standby 正在代班全送
    std::uint64_t _carry_ok_since_us = 0;
    bool _primary_standby = false;  ///< §CELL-BIND：目前主載是不是 standby 路徑
    std::uint64_t _primary_since_us = 0;
    std::uint64_t _primary_progress = 0;
    std::uint64_t _primary_progress_us = 0;
    std::unordered_map<std::uint64_t, std::uint64_t> _last_progress_by_path;  // 逐路徑上次看到的送達量
    std::unordered_map<std::uint64_t, std::uint64_t> _progress_changed_us;    // 逐路徑送達量上次改變的時刻
    std::uint64_t _opened_us = 0;
    std::uint64_t _queue_since_us = 0;       // 逐路徑門檻全數超過的起點（0＝沒在累積）
    std::uint64_t _lag_since_us = 0;         // 只剩一條跟得上的起點（0＝沒在累積）
    std::uint64_t _drop_window_start_us = 0; // allDropped 視窗起點與基準
    std::uint64_t _drop_window_base = 0;
    bool _drop_window_active = false;
    std::uint64_t _light_since_us = 0;  // 進 LIGHT 的時刻
    std::uint64_t _ramp_since_us = 0;   // 試探加量的起點（0＝沒在試探）
    std::uint64_t _calm_since_us = 0;   // 主載通暢的起點（0＝沒在累積）
    std::uint64_t _calm_all_dropped = 0;
    std::uint64_t _forced_stable_since_us = 0;       // allDropped 上次增加的時刻（強制試回的穩定計時）
    std::uint64_t _forced_stable_all_dropped = 0;
    std::uint64_t _full_since_us = 0;   // 回 FULL 的時刻（試探成功/失敗的計時起點）
    bool _full_was_probe = false;       // 現在的 FULL 是「通暢後試回去」的，不是開場/救援
    std::uint64_t _rescue_until_us = 0; // 救援回 FULL 的這一小段結束時刻（0＝沒有）
    bool _cut_active = false;           ///< §Q-DUP-CUT：這次 update 後影像要同時送到存活路徑
    std::uint64_t _cut_survivor_id = 0; ///< §Q-DUP-CUT 存活路徑 id
    bool _cut_prev_active = false;      ///< §Q-DUP-CUT：上次 update 的 cutaway 狀態（cut_changed 判定用）
    std::uint64_t _cut_prev_survivor_id = 0;
    std::uint64_t _probe_wait_us = LIGHT_PROBE_MIN_US;
    std::uint64_t _last_us = 0;
  };
}  // namespace quic_dup_policy
