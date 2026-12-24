/**
 * @file src/cap_verdict.h
 * @brief §SRV-LIMIT（2026-12-13）：2D 擷取／編碼 10 秒統計的判定（header-only，純邏輯）。
 * @details 匿名 log 的 `cause=SERVER_LIMITED` 只有 client 端的數字：低收、丟包≈0。client 分不出
 *          「主機上的新畫面就只有這麼多」（遊戲或桌面更新慢；Linux portal 這種事件驅動的擷取不補重複幀，
 *          畫面不動就不送）與「主機擷取／編碼跟不上」。這裡用 server 自己的 [VIPLE-CAP] 統計判定，
 *          再經 0x5511 告訴 client，讓 client 的摘要把兩者分開。
 *
 *          輸入都是同一個統計視窗的數字：
 *          - copied：pop 到新影像的次數（新畫面）
 *          - dup：等滿一個幀間隔沒有新畫面、重編上一張的次數（非事件驅動的擷取才會有）
 *          - encoded：實際編出去的張數
 *          - busy_p95_ms：convert＋encode 的 p95（單張花在編碼執行緒的時間）
 *
 *          判定順序（送出跟得上就不算主機的問題，再看是不是編碼執行緒本身滿了）：
 *          1. 送出 ≥ 目標 90％：新畫面也夠 → ok；新畫面不夠、靠重複幀補滿 → ok_dup（client 照樣收滿，不會低收）
 *          2. 單張 convert＋encode p95 ≥ 幀間隔 90％，而且編碼執行緒在這個視窗裡真的忙滿（張數×p95 ≥ 視窗 50％）
 *             → encode_slow（主機編碼跟不上）
 *             §SRV-CAP-PORTAL（2026-12-13）：後一個條件是 CachyOS 實測補上的。事件驅動的擷取在畫面靜止後恢復時，
 *             頭幾張的 convert 要 12–15 ms（重新匯入緩衝區），一個視窗只有十幾張時 p95 就是那幾張，
 *             整場第一個視窗與每次「靜止→有動畫」都被判成 encode_slow（主機的錯），其實編碼執行緒 10 秒只忙了 0.4 秒。
 *          3. （以下都是送出不足）非事件驅動、又沒有重複幀 → host_stall（編碼迴圈被別的東西卡住：擷取執行緒、IDR 等待等）
 *          4. 其餘 → content_slow（新畫面不足：遊戲或桌面本身更新慢，或合成器沒交出新畫面；編碼有餘裕）
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace cap_verdict {

  enum class verdict_e : std::uint8_t {
    unknown = 0,  ///< 視窗太短或目標幀率無效，不下結論
    ok = 1,  ///< 新畫面與送出都跟得上
    ok_dup = 2,  ///< 新畫面不足，但重複幀補滿了送出幀率（client 不會低收）
    content_slow = 3,  ///< 新畫面不足（遊戲／桌面更新慢或合成器沒交畫面），編碼有餘裕
    encode_slow = 4,  ///< 單張 convert＋encode 太久，編碼跟不上
    host_stall = 5,  ///< 編碼快、也沒補重複幀，送出卻不足（編碼迴圈被卡住）
  };

  struct input_t {
    double window_s = 0;  ///< 統計視窗長度（秒）
    int target_fps = 0;  ///< 串流幀率
    std::uint32_t copied = 0;
    std::uint32_t dup = 0;
    std::uint32_t encoded = 0;
    double busy_p95_ms = 0;  ///< convert p95 ＋ encode p95（毫秒）
    bool event_driven = false;  ///< 擷取是事件驅動（畫面不動就不送、不補重複幀）
  };

  /// 一個視窗的結果（encode 執行緒 → control 執行緒，經 mail::capture_status；0x5511 的內容）
  struct status_t {
    std::uint8_t verdict = 0;  ///< verdict_e
    std::uint8_t flags = 0;  ///< bit0＝事件驅動的擷取
    std::uint16_t target_fps = 0;
    std::uint16_t new_fps_x10 = 0;  ///< 新畫面每秒張數 ×10
    std::uint16_t sent_fps_x10 = 0;  ///< 實際編出去的每秒張數 ×10
    std::uint16_t busy_p95_x10 = 0;  ///< convert＋encode p95，毫秒 ×10
  };

  constexpr std::uint8_t flag_event_driven = 0x01;

  constexpr double keep_up_ratio = 0.9;  ///< 「跟得上」的門檻：目標幀率的 90％
  constexpr double min_window_s = 2.0;  ///< 視窗短於這個不判定
  constexpr double busy_saturated_ratio = 0.5;  ///< §SRV-CAP-PORTAL：張數×單張 p95 至少占視窗這麼多，才算編碼執行緒忙滿

  constexpr verdict_e classify(const input_t &in) {
    if (in.target_fps <= 0 || in.window_s < min_window_s) {
      return verdict_e::unknown;
    }
    const double need = keep_up_ratio * static_cast<double>(in.target_fps) * in.window_s;
    const double period_ms = 1000.0 / static_cast<double>(in.target_fps);
    const bool sent_ok = static_cast<double>(in.encoded) >= need;
    const bool new_ok = static_cast<double>(in.copied) >= need;
    if (sent_ok) {
      return new_ok ? verdict_e::ok : verdict_e::ok_dup;
    }
    // §SRV-CAP-PORTAL：張數很少時 p95 只反映零星幾張慢的（靜止後第一張），編碼執行緒其實大多閒著，不能算主機編碼慢
    const bool busy_saturated = static_cast<double>(in.encoded) * in.busy_p95_ms >= busy_saturated_ratio * in.window_s * 1000.0;
    if (in.busy_p95_ms >= keep_up_ratio * period_ms && busy_saturated) {
      return verdict_e::encode_slow;
    }
    if (!in.event_driven && in.dup == 0) {
      return verdict_e::host_stall;
    }
    return verdict_e::content_slow;
  }

  constexpr double log_merge_s = 25.0;  ///< 累計滿這麼久就印（三個 10 秒視窗；視窗實際略長於 10 秒）

  /**
   * §LOG-TRIM：這個視窗算完之後 [VIPLE-CAP] 要不要馬上印。
   * 第一個視窗、判定變了、主機自己的問題（encode_slow／host_stall）每個視窗都印；其餘併到滿三個視窗。
   * @param last_printed 上一次印出去的判定（還沒印過是 unknown）。
   * @param accumulated_s 還沒印的累計秒數（含這個視窗）。
   */
  constexpr bool log_now(verdict_e last_printed, verdict_e current, double accumulated_s) {
    if (current != last_printed || current == verdict_e::encode_slow || current == verdict_e::host_stall || current == verdict_e::unknown) {
      return true;
    }
    return accumulated_s >= log_merge_s;
  }

  constexpr double stall_ms = 4.0;  ///< 單張多花超過這麼久算停頓（跟 vr/vr_gpu_prio_auto.h 同一個數）

  struct stall_t {
    std::uint32_t count = 0;
    double max_ms = 0;  ///< 沒有停頓時是 0
  };

  /**
   * §REVIEW-1224 P4v-1：偶發的停頓。p95 看不出每一兩百張才來一次的 5～20 ms，那正是 NVIDIA 的 REALTIME 排程等級造成的樣子。
   * @param sorted 這段時間每一張的毫秒數，由小到大。
   * @param over_ms 超過這個才算。
   * @param skip 裡面不算的那幾張（關鍵幀本來就比較久），由小到大，值要跟 sorted 裡的一樣。
   */
  constexpr stall_t stalls(std::span<const double> sorted, double over_ms, std::span<const double> skip = {}) {
    stall_t out;
    std::size_t k = skip.size();
    for (std::size_t i = sorted.size(); i > 0 && sorted[i - 1] > over_ms; --i) {
      while (k > 0 && skip[k - 1] > sorted[i - 1]) {
        --k;
      }
      if (k > 0 && skip[k - 1] == sorted[i - 1]) {
        --k;
        continue;
      }
      out.max_ms = std::max(out.max_ms, sorted[i - 1]);
      ++out.count;
    }
    return out;
  }

  constexpr const char *name(verdict_e v) {
    switch (v) {
      case verdict_e::ok:
        return "ok";
      case verdict_e::ok_dup:
        return "ok_dup";
      case verdict_e::content_slow:
        return "content_slow";
      case verdict_e::encode_slow:
        return "encode_slow";
      case verdict_e::host_stall:
        return "host_stall";
      default:
        return "unknown";
    }
  }

  /// 每秒張數 ×10，夾在 u16（0x5511 的欄位）
  constexpr std::uint16_t fps_x10(std::uint32_t frames, double window_s) {
    if (window_s <= 0) {
      return 0;
    }
    const double v = static_cast<double>(frames) * 10.0 / window_s + 0.5;
    return v >= 65535.0 ? std::uint16_t {65535} : static_cast<std::uint16_t>(v);
  }

  /// 毫秒 ×10，夾在 u16
  constexpr std::uint16_t ms_x10(double ms) {
    if (ms <= 0) {
      return 0;
    }
    const double v = ms * 10.0 + 0.5;
    return v >= 65535.0 ? std::uint16_t {65535} : static_cast<std::uint16_t>(v);
  }

}  // namespace cap_verdict
