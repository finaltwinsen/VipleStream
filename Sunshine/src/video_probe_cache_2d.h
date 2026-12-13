/**
 * @file src/video_probe_cache_2d.h
 * @brief §PROBE-CACHE-2D（2026-12-14）：2D（桌面）編碼器探測結果的行程內快取，只留判斷規則（純函式）。
 *
 * 2D 的 /launch 原本只靠 platf::needs_encoder_reenumeration()（DXGI IsCurrent）決定要不要重探：
 * configure_display 改了解析度／更新率、或服務啟動後的第一場，它就回 true，整套探測（H.264、HEVC、AV1、
 * 10-bit、4:4:4 各建一次編碼器）重跑一次，host 實測 0.96～1.6 秒。
 *
 * 探測用的編碼設定全是寫死的 1920x1080@60，結果與桌面的解析度、更新率無關；會影響結果的是：
 * - 擷取的輸出落在哪一張卡（host 有兩張能力不同的卡：一張有 AV1、一張沒有），以及那張卡的驅動版本；
 * - 編碼相關設定（encoder、hevc_mode、av1_mode、adapter_name、output_name）；
 * - 輸出是不是 HDR（DYNAMIC_RANGE 的驗證會依 is_hdr() 走不同的轉換 shader；保守起見放進鍵）。
 *
 * 安全原則（快取錯了也不可以讓 client 拿到錯的編碼能力）：
 * - 卡的身分一律取自「真的建出來的 display」（完整探測與複驗用的同一個），不另外列舉去猜；說不出身分就不快取。
 * - 命中後仍在目前的輸出上建 display、確認卡的身分相同，並用「宣稱的最高規格」真的編一張；失敗就丟掉、完整探測。
 * - 服務剛開機就啟動時（驅動可能還沒就緒）的那次啟動探測不種快取：複驗只能確認「宣稱的還在」，
 *   看不出「當時少探到 HEVC／AV1」，降級的結果會被凍住。
 *
 * 這個標頭不含平台標頭，單元測試在 tests/unit/test_video_probe_cache_2d.cpp。
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace video::probe_cache_2d {

  /// 系統開機多久之後的啟動探測才可以種快取（開機初期驅動與顯示器列舉可能還在跑）
  inline constexpr int64_t k_min_uptime_for_startup_seed_s = 300;

  /// 快取鍵：完整探測時記下、命中前比對。不含解析度與更新率（探測結果與它們無關）。
  struct key_t {
    std::string adapter;  ///< 擷取輸出所在的卡：LUID＋vendor:device:subsys:rev＋UMD 驅動版本（display 給的）
    bool hdr = false;  ///< 探測當下那個輸出是不是 HDR
    std::string encoder;  ///< config::video.encoder
    int hevc_mode = 0;  ///< config::video.hevc_mode
    int av1_mode = 0;  ///< config::video.av1_mode
    std::string adapter_name;  ///< config::video.adapter_name
    std::string output_name;  ///< config::video.output_name（原始設定字串）

    bool operator==(const key_t &) const = default;
  };

  enum class verdict_e {
    hit,  ///< 可以沿用（呼叫端還要真的編一張確認）
    no_entry,  ///< 沒有存過
    config_changed,  ///< 編碼相關設定改了
    adapter_unknown,  ///< 這次的 display 說不出自己在哪張卡
    adapter_changed,  ///< 這次的輸出在另一張卡，或驅動版本變了
    hdr_changed,  ///< 輸出的 HDR 狀態和探測時不同
  };

  inline std::string_view verdict_name(verdict_e v) {
    switch (v) {
      case verdict_e::hit:
        return "hit";
      case verdict_e::no_entry:
        return "not cached";
      case verdict_e::config_changed:
        return "encoder settings changed";
      case verdict_e::adapter_unknown:
        return "display did not report its adapter";
      case verdict_e::adapter_changed:
        return "capture output is on another adapter or the driver changed";
      case verdict_e::hdr_changed:
        return "output HDR state changed";
    }
    return "?";
  }

  /**
   * @brief 第一段：只看設定（還沒建 display 前就能判斷，不中就不必建 display）
   * @param stored 存下來的鍵；nullopt＝沒有存過
   * @param now 目前的設定（adapter／hdr 欄位不看）
   */
  inline verdict_e check_config(const std::optional<key_t> &stored, const key_t &now) {
    if (!stored) {
      return verdict_e::no_entry;
    }
    if (stored->adapter.empty()) {
      return verdict_e::adapter_unknown;  // 存的時候就不該存；防呆
    }
    if (stored->encoder != now.encoder || stored->hevc_mode != now.hevc_mode || stored->av1_mode != now.av1_mode ||
        stored->adapter_name != now.adapter_name || stored->output_name != now.output_name) {
      return verdict_e::config_changed;
    }
    return verdict_e::hit;
  }

  /**
   * @brief 第二段：在目前的輸出上建出 display 之後，比對它實際所在的卡與 HDR 狀態
   * @param adapter_now 這次 display 給的卡身分；空字串＝說不出來
   */
  inline verdict_e check_display(const key_t &stored, std::string_view adapter_now, bool hdr_now) {
    if (adapter_now.empty()) {
      return verdict_e::adapter_unknown;
    }
    if (stored.adapter != adapter_now) {
      return verdict_e::adapter_changed;
    }
    if (stored.hdr != hdr_now) {
      return verdict_e::hdr_changed;
    }
    return verdict_e::hit;
  }

  /**
   * @brief 完整探測的結果能不能存
   * @param adapter 探測用的 display 給的卡身分
   * @param always_reprobe 選到的是「每次都要重探」的編碼器（軟體編碼）
   * @param startup 這次是服務啟動時的探測（不是 /launch）
   * @param uptime_s 系統開機多久（秒）；負數＝不知道
   */
  inline bool may_store(std::string_view adapter, bool always_reprobe, bool startup, int64_t uptime_s) {
    if (adapter.empty() || always_reprobe) {
      return false;
    }
    if (startup && (uptime_s < 0 || uptime_s < k_min_uptime_for_startup_seed_s)) {
      return false;
    }
    return true;
  }

  /**
   * @brief 複驗要編哪一種：宣稱的最高規格（AV1 ＞ HEVC ＞ H.264；宣稱 10-bit 就用 10-bit）
   * @return {videoFormat（0=H.264 1=HEVC 2=AV1）, dynamicRange（0/1）}
   */
  struct revalidate_pick_t {
    int video_format = 0;
    int dynamic_range = 0;

    bool operator==(const revalidate_pick_t &) const = default;
  };

  inline revalidate_pick_t revalidate_pick(bool hevc_passed, bool hevc_10bit, bool av1_passed, bool av1_10bit) {
    if (av1_passed) {
      return {2, av1_10bit ? 1 : 0};
    }
    if (hevc_passed) {
      return {1, hevc_10bit ? 1 : 0};
    }
    return {0, 0};
  }

}  // namespace video::probe_cache_2d
