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
    bool backup = false;         ///< path_is_backup
    std::uint64_t cwin = 0;
  };

  /// 合格路徑：已驗證、沒有 demoted、沒有 backup、cwin 不是 0。
  /// index 0 是握手路徑，雙向已證明，不看 challenge_verified（和既有選路的 pathVerified 同一條規則）。
  [[nodiscard]] inline bool eligible(const path_t &p) {
    return (p.index == 0 || p.verified) && !p.demoted && !p.backup && p.cwin > 0;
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

  /// 「真的丟」：同一段在所有合格路徑都沒排進去才算。只要有一條排進去就算送達，不算掉。
  [[nodiscard]] inline bool all_dropped(int eligible_count, int queued_ok) {
    return eligible_count > 0 && queued_ok == 0;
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
}  // namespace quic_dup_policy
