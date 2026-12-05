/**
 * @file src/tailscale_relay_rate.h
 * @brief §TS-RELAY-RATE：client 經 Tailscale 中繼（DERP）連進來時的碼率規則（純計算，不碰 session）。
 *
 * 為什麼要有：2026-12-05 使用者在外地，路徑掉到中繼的那幾分鐘每一場都在 6～15 秒內斷線——VR 從 20 Mbps 起步
 * （平面從設定的碼率起步），中繼只吞得下幾 Mbps，往返時間衝到 1.4～1.9 秒，控制連線跟著逾時。
 * 中繼只是過渡（兩端同時在打洞，見 tailscale_path.cpp），這段時間要的是「連線活著」，不是畫質：
 *   - 知道是中繼的那一刻（開場、或串流中途從直連掉下來）就把碼率壓到很低；
 *   - VR 在中繼期間另外設上限，不讓控制器往上探把中繼再塞爆；平面沿用既有 AIMD（有塞車點記憶），不另設上限；
 *   - 轉成直連後上限拿掉，照既有的規則回升（VR：on_path_upgraded；平面：零丟包回升）；
 *     沒開自動碼率的場次沒有東西會把它拉回來，由呼叫端在轉直連時還原。
 *   - 沒開自動碼率的場次最多壓 k_fixed_hold_ms：有些網路永遠打不回直連（兩端都在對稱式 NAT 後面），
 *     使用者指定的固定碼率不可以因此整場停在 2 Mbps。過了這段時間就還原成原本的碼率（＝這個功能之前的行為）。
 */
#pragma once

#include <algorithm>

namespace ts_relay_rate {

  constexpr int k_vr_start_kbps = 2500;  ///< VR 在中繼上的起始碼率
  constexpr int k_vr_cap_kbps = 5000;  ///< VR 在中繼期間的上限（DERP 實測可用的只有 2～3 Mbps 到幾 Mbps）
  constexpr int k_flat_start_kbps = 2000;  ///< 平面在中繼上的起始碼率（不低於既有 ABR 的下限）
  constexpr long long k_fixed_hold_ms = 60000;  ///< 沒開自動碼率的場次最多壓低這麼久（打洞最密的前 30 秒加一倍）

  /// 知道是中繼時要壓到的碼率。configured＝這一場的上限（編碼器建立時的碼率），floor＝既有 ABR 的下限（≤ configured）。
  /// 回傳值一定在 [min(floor, configured), configured] 之間
  inline int start_kbps(bool vr, int configured_kbps, int floor_kbps) {
    if (configured_kbps <= 0) {
      return 0;
    }
    const int floor = std::clamp(floor_kbps, 0, configured_kbps);
    const int want = vr ? k_vr_start_kbps : k_flat_start_kbps;
    return std::clamp(want, floor, configured_kbps);
  }

  /// 這一輪 ABR 用的上限。只有 VR、而且目前在中繼上時才壓；其他情況原樣傳回
  inline int cap_kbps(bool vr, bool on_relay, int max_kbps, int floor_kbps) {
    if (!vr || !on_relay || max_kbps <= 0) {
      return max_kbps;
    }
    return std::min(max_kbps, std::max(k_vr_cap_kbps, std::min(floor_kbps, max_kbps)));
  }

  /// 這一輪要做什麼
  enum class action_e {
    none,
    lower,    ///< 剛知道在中繼上：壓到 start_kbps（只往下，已經更低就不動）
    restore,  ///< 之前壓過、現在是直連，而且沒有別人會把它拉回來：還原成 held_from_kbps（做完呼叫 restored()）
    expire,   ///< 沒開自動碼率、壓了 k_fixed_hold_ms 還沒回直連：一樣還原成 held_from_kbps（做完呼叫 restored()）
  };

  /// 每一場各一份。entries／upgrades 是 tailscale_path 的兩個只增不減的計數器
  struct tracker_t {
    unsigned long long entries_seen = 0;
    unsigned long long upgrades_seen = 0;
    int held_from_kbps = 0;  ///< 壓低之前的碼率，之後可能要還原；0＝沒有
    bool held_at_open = false;  ///< held_from_kbps 是開場憑「最近看到的狀態」壓的，這一場的監看還沒確認
    long long held_since_ms = 0;  ///< 記下 held_from_kbps 的時刻（單調時鐘，毫秒）

    /// 場次開始時呼叫一次（在開始監看之前讀計數器）
    void begin(unsigned long long entries, unsigned long long upgrades) {
      entries_seen = entries;
      upgrades_seen = upgrades;
      held_from_kbps = 0;
      held_at_open = false;
      held_since_ms = 0;
    }

    /// 開場憑最近看到的狀態壓低了（from_kbps＝壓之前的碼率）
    void lowered_at_open(int from_kbps, long long now_ms) {
      held_from_kbps = from_kbps;
      held_at_open = true;
      held_since_ms = now_ms;
    }

    /// 串流中途壓低了。沒開自動碼率才記（開著的話回升交給 ABR）；已經記著更早的值就不蓋掉
    void lowered(int from_kbps, bool auto_adjust, long long now_ms) {
      if (!auto_adjust && held_from_kbps == 0) {
        held_from_kbps = from_kbps;
        held_since_ms = now_ms;
      }
    }

    /// 還原做完了
    void restored() {
      held_from_kbps = 0;
      held_at_open = false;
      held_since_ms = 0;
    }

    /// 每一輪 ABR 呼叫。on_relay／on_direct＝這一場的監看目前看到的（還沒讀到狀態時兩個都是 false）；
    /// now_ms＝單調時鐘（和 lowered()／lowered_at_open() 同一個）
    action_e step(unsigned long long entries, unsigned long long upgrades, bool on_relay, bool on_direct, bool auto_adjust, long long now_ms) {
      action_e act = action_e::none;
      if (held_at_open) {
        if (on_relay) {
          // 開場的判斷對了。開著自動碼率的話之後回升交給 ABR，不必還原
          held_at_open = false;
          if (auto_adjust) {
            held_from_kbps = 0;
          }
        } else if (on_direct) {
          // 開場以為是中繼，其實已經打回直連了（開場檢查的打洞剛成功）：把起始碼率還回去
          held_at_open = false;
          act = action_e::restore;
        }
      }
      if (entries != entries_seen) {
        entries_seen = entries;
        if (on_relay) {
          act = action_e::lower;
        }
      }
      if (upgrades != upgrades_seen) {
        upgrades_seen = upgrades;
        if (!on_relay && held_from_kbps > 0 && act == action_e::none) {
          act = action_e::restore;
        }
      }
      // 沒開自動碼率：壓太久就還原（這一段中繼之後不再壓；下一次重新進入中繼才會再壓）。
      // 開場憑提示壓的、監看一直讀不到狀態（held_at_open 還在）也走這裡
      if (act == action_e::none && !auto_adjust && held_from_kbps > 0 && now_ms - held_since_ms >= k_fixed_hold_ms) {
        act = action_e::expire;
      }
      return act;
    }
  };

}  // namespace ts_relay_rate
