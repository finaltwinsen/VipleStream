/**
 * @file src/qsv_rebuild_policy.h
 * @brief §QSV-ABR：QuickSync 因碼率變動而重建編碼器的時機（純函式，方便單元測試）。
 *
 * QuickSync 不能就地改碼率，只能用新碼率重建；每次重建都是一張關鍵幀加上約 0.2 秒沒有新畫面。
 * 2026-12-16 實測（Intel UHD、1080p60 桌面、經 VPN 連回）：一次丟包讓碼率從 17 Mbps 砍到 1.5 Mbps，之後回升每 1.5 秒
 * 一步、每一步都重建，一分鐘內重建 25 次。所以回升改成「夠大一步才重建」：
 *   - 調降：同一個編碼器用滿 2 秒就重建（壅塞時要盡快降下來）。
 *   - 回升：待套用的碼率到目前的 2 倍才重建；不到 2 倍的，等這個編碼器用滿 10 秒再套用。
 * 從 1.5 Mbps 回到 17 Mbps 約 4 次重建（原本約 18 次）。
 */
#pragma once

namespace video::qsv_rebuild {
  constexpr long kMinAgeMs = 2000;  ///< 同一個編碼器至少用這麼久才重建
  constexpr long kRampSettleMs = 10000;  ///< 回升幅度不到 kRampFactor 倍時，等這麼久再套用
  constexpr int kRampFactor = 2;

  /// @param current_kbps 目前這個編碼器建立時的碼率
  /// @param pending_kbps 待套用的碼率（0＝沒有）
  /// @param age_ms 目前這個編碼器已經用了多久
  constexpr bool due(int current_kbps, int pending_kbps, long age_ms) {
    if (pending_kbps <= 0 || age_ms < kMinAgeMs) {
      return false;
    }
    if (pending_kbps < current_kbps) {
      return true;
    }
    if ((long long) pending_kbps >= (long long) current_kbps * kRampFactor) {
      return true;
    }
    return age_ms >= kRampSettleMs;
  }
}  // namespace video::qsv_rebuild
