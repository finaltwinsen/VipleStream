/**
 * @file src/vr/vr_loss_idr_gate.h
 * @brief §VR-AV1-IDR-FAST：VR 場次「LOSS 只能用 IDR 恢復」時兩張 IDR 之間的最短間隔（純邏輯，方便單元測試）。
 *
 * 背景（2026-12-14 頭盔單卡 AV1 場次）：AV1 協商成 lossHold，client 丟一張就停送到下一張 IDR。第二次丟包落在
 * 上一張 IDR 之後 28～110 ms 時，請求撞上 VR 的 300 ms 冷卻（video.cpp 的 kVrIdrCooldownMs）被延後，畫面定格
 * 271～318 ms；同樣丟包程度的 HEVC 雙卡（作廢參考）0 次定格。三筆實例裡第二次丟的幀都晚於上一張 IDR
 * （2327 對 2324、IDR 5691 本身丟了、10141 對 10136），也就是真的需要一張新的 IDR，延後只是白等。
 *
 * 300 ms 冷卻的原意（v1.5.276 §VR M1a、docs/vr_architecture.md 第 47 行）：VR 本來靠 intra refresh 波恢復，IDR 只在
 * 起播、decoder reset 之類的時候送；冷卻是桌面 §S.19 的縮小版，防的是丟包時成串的請求讓「比一般幀大 5～15 倍」的
 * IDR 疊在已經塞住的連線上。VR 的編碼器 VBV 只有一幀（log：vbv … (1 frame)），實測 IDR 41～55 KB，不比同碼率的
 * 一般幀（75 Mbps／144 fps 約 65 KB）大，位元組的風暴在這種場次不存在，代價只剩全 intra 的畫質與編碼負擔。
 * 所以上限仍然要有，只是不必是 300 ms：
 *   平常：最短間隔 kFastGapMs（50 ms）。Wi-Fi 的丟包一陣常有幾十毫秒，一陣裡的第二次回報（含那張 IDR 本身被丟）
 *         合併成一張；client 判定一張幀丟了要等 NACK 補包 20～40 ms，所以 50 ms 內幾乎不會是另一陣新的丟包。
 *   連發：最近 kBurstMax 張（只算走這條規則送出的）都在 kBurstWindowMs 內 → 隔 kBurstGapMs（100 ms）。
 *         2026-12-24 以前是回到 300 ms：真頭盔經外網、每秒丟 1～2 次的線路幾乎一直在連發，每分鐘停住 11～17 秒。
 *         同一條線上不受這個間隔限制的 rfi_hold（NVENC 自己改送 IDR）兩場都沒有更塞，丟的次數還比較少。
 *         持續壞的連線每秒最多約 11 張；ABR 也會在這時降碼。
 * 落在間隔內的請求一律延後到期補送（video.cpp 的 vr_idr_retry_pending），不丟。
 * idr_events 那條路（client 的 IDR 要求、起播）不走這裡，仍是 300 ms、落在冷卻內丟掉。
 */
#pragma once

#include <array>
#include <cstdint>

namespace vr::loss_idr {
  constexpr int kFastGapMs = 50;
  constexpr int kBurstWindowMs = 1000;
  constexpr int kBurstMax = 3;
  constexpr int kBurstGapMs = 100;

  /**
   * @brief 最近幾張「LOSS 換來的 IDR」送出時間（毫秒，任意單調時鐘）。只在編碼執行緒存取。
   */
  class pacer_t {
  public:
    /**
     * @brief 下一張 LOSS IDR 距離上一張 IDR 至少要隔多久。
     * @param now_ms 現在。
     * @param cooldown_ms VR 原本的冷卻（kVrIdrCooldownMs）。
     */
    int gap_ms(int64_t now_ms, int cooldown_ms) const {
      const int gap = burst(now_ms) ? kBurstGapMs : kFastGapMs;
      return gap < cooldown_ms ? gap : cooldown_ms;
    }

    /// 最近 kBurstMax 張都在視窗內（還沒送滿 kBurstMax 張不算）。
    bool burst(int64_t now_ms) const {
      if (count_ < kBurstMax) {
        return false;
      }
      return now_ms - oldest() < kBurstWindowMs;
    }

    /// 記下一張送出的 LOSS IDR。
    void note(int64_t now_ms) {
      recent_[next_] = now_ms;
      next_ = (next_ + 1) % kBurstMax;
      if (count_ < kBurstMax) {
        ++count_;
      }
    }

  private:
    int64_t oldest() const {
      // 滿了之後 next_ 指的正是最舊的那一格
      return recent_[next_];
    }

    std::array<int64_t, kBurstMax> recent_ {};
    int next_ = 0;
    int count_ = 0;
  };

  /**
   * @brief 這一刻能不能送：距離上一張 IDR（任何來源）已經過了 gap_ms。
   * @param since_last_idr_ms 距離上一張 IDR 的時間（毫秒）。
   */
  constexpr bool may_emit(int64_t since_last_idr_ms, int gap_ms) {
    return since_last_idr_ms >= gap_ms;
  }
}  // namespace vr::loss_idr
