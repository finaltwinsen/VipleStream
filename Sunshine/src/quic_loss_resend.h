/**
 * @file src/quic_loss_resend.h
 * @brief §Q-RESEND：QUIC 影像 datagram 被判遺失後要不要再送一次的純邏輯（單元測試在 tests/unit/test_quic_loss_resend.cpp）。
 *
 * datagram 不重傳，掉了只靠 FEC；一次掉的量超過 FEC 就整張畫面作廢，再等一張完整畫面，看起來卡約 100 毫秒。
 * 複製模式的 client 本來就會等缺的那一份（等另一條路徑送到），往返時間短時，再送一次也趕得上。
 *
 * 只有 IO 執行緒會用，不加鎖。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace quic_loss_resend {
  /// 第一次送出後超過這麼久才發現掉了就不補：client 的等待有上限，晚到的那份用不到
  constexpr std::uint64_t MAX_AGE_US = 80000;
  /// 最多補幾次。干擾常持續幾十毫秒，第一次補的那份約三成又掉在同一段裡
  constexpr std::uint8_t MAX_RESENDS = 2;
  /// 這段時間內同一個序號算同一份。要短於序號繞一圈（65536 個）的時間
  constexpr std::uint32_t SAME_MS = 2000;
  /// 補送量的上限：平均不超過影像的十分之一，短時間最多這麼多個。線路塞滿時補送只會更塞
  constexpr std::int64_t EARN_PER_TOKEN = 10;
  constexpr std::int64_t BURST = 128;

  enum class verdict_e {
    resend,  ///< 再送一次
    acked,  ///< 另一條路徑的那一份已經送到
    late,  ///< 來不及
    repeated,  ///< 補滿次數了
    budget,  ///< 補送額度用完
  };

  class policy_t {
  public:
    /// 排進一個影像 datagram（賺補送額度）
    void on_queued() {
      _credit = std::min(_credit + 1, BURST * EARN_PER_TOKEN);
    }

    /// 這個序號有一份送到了
    void on_acked(std::uint16_t seq, std::uint64_t now_us) {
      _acked_ms[seq] = stamp(now_us);
    }

    /// 這個序號有一份被判遺失；sent_us 是那一份送出的時刻
    [[nodiscard]] verdict_e on_lost(std::uint16_t seq, std::uint64_t sent_us, std::uint64_t now_us) {
      const std::uint32_t now_ms = stamp(now_us);
      auto &e = _entries[seq];
      // 時刻一律看第一次送出的那份。差值用無號減法，時間戳繞回也對
      if (e.first_ms == 0 || now_ms - e.first_ms >= SAME_MS) {
        e = {stamp(std::min(sent_us, now_us)), 0};
      }
      const std::uint32_t age_ms = now_ms - e.first_ms;
      // 送出之後才有的 ACK 才算這一輪序號的
      if (_acked_ms[seq] != 0 && now_ms - _acked_ms[seq] <= age_ms) {
        return verdict_e::acked;
      }
      if (age_ms > MAX_AGE_US / 1000) {
        return verdict_e::late;
      }
      if (e.resends >= MAX_RESENDS) {
        return verdict_e::repeated;
      }
      if (_credit < EARN_PER_TOKEN) {
        return verdict_e::budget;
      }
      _credit -= EARN_PER_TOKEN;
      e.resends++;
      return verdict_e::resend;
    }

  private:
    /// 0 留給「沒有紀錄」
    static std::uint32_t stamp(std::uint64_t us) {
      const auto ms = static_cast<std::uint32_t>(us / 1000);
      return ms == 0 ? 1 : ms;
    }

    std::vector<std::uint32_t> _acked_ms = std::vector<std::uint32_t>(65536, 0);

    struct entry_t {
      std::uint32_t first_ms = 0;
      std::uint8_t resends = 0;
    };

    std::vector<entry_t> _entries = std::vector<entry_t>(65536);
    std::int64_t _credit = BURST * EARN_PER_TOKEN / 2;
  };

  /// 補送走哪一條：送得動（擁塞窗還有空間）的裡面往返最短的；計量的備援只在沒有別條時用
  struct path_t {
    int index = -1;
    std::uint64_t rtt_us = 0;
    bool has_room = false;
    bool standby = false;
  };

  template<class Paths>
  [[nodiscard]] int pick_path(const Paths &paths) {
    const path_t *best = nullptr;
    for (const path_t &p : paths) {
      if (!p.has_room) {
        continue;
      }
      if (best == nullptr || (best->standby && !p.standby) || (best->standby == p.standby && p.rtt_us < best->rtt_us)) {
        best = &p;
      }
    }
    return best == nullptr ? -1 : best->index;
  }
}  // namespace quic_loss_resend
