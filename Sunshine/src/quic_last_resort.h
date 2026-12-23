/**
 * @file src/quic_last_resort.h
 * @brief §Q-SEVERE-ESCAPE（2026-12-23）：影像路徑爛到不能用時，改走沒有量過的備援路徑。
 *
 * §Q-STICKY-ESCAPE 平常要求候選「量得到、而且確實比較好」，但備援路徑沒有流量、永遠量不到，所以那條規則實際上換不過去。
 * client 端的 §Q-LOSS-DEMOTE 看的是它自己送出的封包，只有下行壞掉時也看不出來。實測（MP-QUIC、家用 Wi-Fi 下行丟 80%、
 * 熱點那條好好的）：35 秒都留在壞的那條，每 10 秒只剩 17 張完整畫面。
 *
 * 這裡只管「已經糟到換哪條都不會更差」的情況：連續 6 個視窗（3 秒）都有遺失，而且合計遺失（位元組）≥ k_severe_permille。
 * 換過去之後如果新的那條也一樣糟，駐留時間（呼叫端的 10 秒）過後再換下一條；剛離開的路徑 k_avoid_us 內不選，不會來回跳。
 *
 * 純邏輯：沒有 I/O、沒有 log。單元測試 tests/unit/test_quic_last_resort.cpp。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace quic_last_resort {
  constexpr int k_windows = 6;
  constexpr int k_severe_permille = 400;
  constexpr uint64_t k_avoid_us = 60'000'000;

  /// 目前的影像路徑是不是糟到要用最後手段。lossy＝近 6 個視窗裡有遺失的數目；loss_permille＝同一段的合計遺失（−1＝不知道）
  constexpr bool severe(int lossy, int loss_permille) {
    return lossy >= k_windows && loss_permille >= k_severe_permille;
  }

  /// 幾個視窗合計的遺失率（千分比，照位元組算；送的太少回 −1）。不用封包數：呼叫端的封包數是「位元組 ÷ MTU」估的，
  /// 影像少、音訊小封包多時分母會少算，實際掉兩成就會被看成四成
  constexpr int lost_permille(std::span<const uint64_t> sent_bytes, std::span<const uint64_t> lost_bytes) {
    uint64_t sent = 0;
    uint64_t lost = 0;
    for (const auto v : sent_bytes) {
      sent += v;
    }
    for (const auto v : lost_bytes) {
      lost += v;
    }
    if (sent < 100'000) {
      return -1;
    }
    return lost >= sent ? 1000 : (int) (lost * 1000 / sent);
  }

  struct path_t {
    int index = -1;
    bool current = false;
    bool usable = false;  ///< 已驗證、沒有被 picoquic 降級、沒有連續逾時
    bool overlay = false;  ///< 走 VPN（多半和壞掉的那條共用同一張網卡）
    uint64_t left_bad_us = 0;  ///< 上次因為太糟而離開它的時刻（0＝沒有）
    uint64_t rtt_us = 0;
  };

  /// 選一條備援：不走 VPN 的優先，再比往返時間。回傳 index；沒有可用的回 −1（留在原路，爛路徑也比沒路徑好）
  constexpr int pick(std::span<const path_t> paths, uint64_t now_us) {
    const path_t *best = nullptr;
    for (const auto &p : paths) {
      if (p.current || !p.usable || (p.left_bad_us != 0 && now_us - p.left_bad_us < k_avoid_us)) {
        continue;
      }
      if (!best || (p.overlay != best->overlay ? !p.overlay : p.rtt_us < best->rtt_us)) {
        best = &p;
      }
    }
    return best ? best->index : -1;
  }
}  // namespace quic_last_resort
