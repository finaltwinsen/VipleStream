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

  /// 這條路徑現在還收不收下一份複本（深度未達上限）
  [[nodiscard]] inline bool accept_at_depth(std::int64_t depth, std::int64_t cap) {
    return depth < cap;
  }

  /// 「真的丟」：同一段在所有合格路徑都沒排進去才算。只要有一條排進去就算送達，不算掉。
  [[nodiscard]] inline bool all_dropped(int eligible_count, int queued_ok) {
    return eligible_count > 0 && queued_ok == 0;
  }

  /// dup 時的送達量口徑：兩條路徑的 delivered 相加會變兩倍，取送達最好的那條（各路徑累計值都只增不減，取大者仍單調）
  [[nodiscard]] inline std::uint64_t best_delivered(const std::uint64_t *values, std::size_t count) {
    std::uint64_t best = 0;
    for (std::size_t i = 0; i < count; ++i) {
      best = std::max(best, values[i]);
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
