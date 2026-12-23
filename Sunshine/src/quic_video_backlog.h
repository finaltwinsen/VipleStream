/**
 * @file src/quic_video_backlog.h
 * @brief §Q-STALE-RATE：QUIC 影像佇列要堆多深才算「過時、該丟」（純邏輯，單元測試在 tests/unit/test_quic_video_backlog.cpp）。
 */
#pragma once

#include <algorithm>
#include <cstdint>

namespace quic_video_backlog {
  /// 線路塞住（cwnd 滿）時，低碼率場次的下限：約 4 張 × 14 個 datagram
  constexpr std::int64_t BLOCKED_FLOOR = 60;
  /// 不看 cwnd、單憑佇列深度就丟的下限
  constexpr std::int64_t STARVED_FLOOR = 240;
  /// 上面兩個換成時間：佇列裡超過這麼久份量的影像才丟
  constexpr std::int64_t BLOCKED_MS = 100;
  constexpr std::int64_t STARVED_MS = 200;
  constexpr std::uint64_t WINDOW_US = 200000;

  /**
   * 影像 datagram 的產出速率，換算成丟棄門檻。
   *
   * 原本的門檻是固定個數（60／240），照每張約 14 個 datagram 定的。40 Mbps、60 fps 加上 4+2 的補償之後一張就有 80～90 個，
   * 於是 cwnd 一滿，連正在送的那一張都放不下：手機背景掃描 Wi-Fi 時無線電離開 0.1 秒，同樣的線路純 UDP 一張都沒掉，
   * QUIC 卻把每張切掉一截、剩 40 fps（2026-12-23 實測）。產出速率與線路無關，線路停住時編碼照常，所以量得準。
   *
   * 只有 IO 執行緒會碰，不加鎖。
   */
  class limits_t {
  public:
    /// 這一輪要送的影像 datagram 個數（含補償），丟棄之前的
    void on_batch(std::int64_t video_datagrams, std::uint64_t now_us) {
      if (_window_start_us == 0 || now_us < _window_start_us) {
        _window_start_us = now_us;
        _count = 0;
      }
      const std::uint64_t elapsed = now_us - _window_start_us;
      if (elapsed >= WINDOW_US) {
        const auto rate = static_cast<std::int64_t>(static_cast<std::uint64_t>(_count) * 1000000 / elapsed);
        // 變快馬上跟，變慢慢慢降：畫面剛靜下來時佇列裡還是先前的大張
        _per_second = rate >= _per_second ? rate : (_per_second * 3 + rate) / 4;
        _window_start_us = now_us;
        _count = 0;
      }
      _count += video_datagrams;
    }

    [[nodiscard]] std::int64_t blocked() const {
      return std::max(BLOCKED_FLOOR, _per_second * BLOCKED_MS / 1000);
    }

    [[nodiscard]] std::int64_t starved() const {
      return std::max(STARVED_FLOOR, _per_second * STARVED_MS / 1000);
    }

  private:
    std::uint64_t _window_start_us = 0;
    std::int64_t _count = 0;
    std::int64_t _per_second = 0;
  };
}  // namespace quic_video_backlog
