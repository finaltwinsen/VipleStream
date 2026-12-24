/**
 * @file src/vr/vr_av1_policy.h
 * @brief §VR-AV1-DEFAULT／§VR-AV1-LOSS：VR 場次用不用 AV1、AV1 丟幀後怎麼恢復的判斷（純函式，方便單元測試）。
 *
 * 現況（2026-12-17，2.1.28）：一張卡的 VR 預設用 AV1（vr_av1 = auto），條件見 av1_allowed()。雙顯卡與 Linux 主機照舊 HEVC。
 * 要改回 HEVC 有三個地方：client 的「影像編碼」選 HEVC、主機網頁的「AV1 Support」選停用、設定檔寫 vr_av1 = disabled。
 *
 * 背景：頭盔的 AV1 硬體解碼器在 VR 場次丟一張之後畫面一路花到結束（2026-12-03 配戴），2.0.417 因此不再宣告 VR 的 AV1。
 * 之後 client 補了「丟幀後停送到關鍵幀」與「核對解碼輸出」（2.1.1），主機補了關鍵幀的最小間隔與 VBV（2.1.27），
 * 12-14 配戴 16 分鐘丟包造成的停頓最長 45 ms。沒有那兩件事的舊 client（2.0.417）認得的是 VIPLE_VR_SERVER_CAP_VR_AV1，
 * 所以預設只宣告 VIPLE_VR_SERVER_CAP_VR_AV1_HOLD，舊 client 照舊走 HEVC。
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// lib includes
// config.h 也 include 這個檔，而有幾個目標（logging.cpp 等）沒有 moonlight-common-c 的路徑：只用得到列舉時不需要 VipleVr.h
#if __has_include(<moonlight-common-c/src/VipleVr.h>)
  #include <moonlight-common-c/src/VipleVr.h>
  #define VIPLE_AV1_POLICY_HAS_WIRE 1
#endif

namespace vr {
  /**
   * @brief 設定鍵 vr_av1。automatic 與 enabled 都接受 AV1 的 VR 場次，差別只在宣告哪些能力位元（av1_server_caps）。
   */
  enum class av1_mode_e {
    automatic,  ///< 只讓丟幀後會停送的 client（2.1.28 起）用 AV1
    enabled,  ///< 另外宣告舊位元：2.0.417～2.1.27 的 client 也會用 AV1（2.0.417 丟一張之後畫面可能一路花）
    disabled,  ///< VR 一律 HEVC（或 H.264）
  };

  /// 設定鍵沒寫或寫錯時用的值
  constexpr av1_mode_e av1_mode_default = av1_mode_e::automatic;

  constexpr const char *av1_mode_name(av1_mode_e mode) {
    switch (mode) {
      case av1_mode_e::automatic:
        return "auto";
      case av1_mode_e::enabled:
        return "enabled";
      case av1_mode_e::disabled:
        return "disabled";
    }
    return "auto";
  }

  /**
   * @brief 設定檔的字串換成 av1_mode_e；不認得回 nullopt（呼叫端警告並用預設值）。
   *
   * 2.1.27 以前這個鍵是開／關兩態，收得下 true／yes／on／1 等寫法、不分大小寫、也收整個值加引號（config.cpp 的 bool_strict_f）。
   * 那些寫法照舊認得，既有的設定檔不必改。
   */
  inline std::optional<av1_mode_e> av1_mode_from_string(std::string_view raw) {
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
      raw = raw.substr(1, raw.size() - 2);
    }
    std::string val {raw};
    for (char &ch : val) {
      if (ch >= 'A' && ch <= 'Z') {
        ch = (char) (ch - 'A' + 'a');
      }
    }
    if (val == "auto") {
      return av1_mode_e::automatic;
    }
    for (const char *on : {"enabled", "enable", "true", "yes", "on", "1"}) {
      if (val == on) {
        return av1_mode_e::enabled;
      }
    }
    for (const char *off : {"disabled", "disable", "false", "no", "off", "0"}) {
      if (val == off) {
        return av1_mode_e::disabled;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief AV1 的 VR 場次丟幀後的恢復方式（設定鍵 vr_av1_recovery，只影響 AV1 的 VR 場次）。
   */
  enum class av1_recovery_e {
    idr_wait,  ///< 協商成 recovery=idr：client 丟幀後不再把後面的幀送進解碼器，等 IDR
    idr_feed,  ///< 協商成 recovery=intra，但 LOSS 一律送 IDR；client 等 IDR 的期間照常送幀（2.0.417 的行為）
    idr_hold,  ///< 同 idr_feed，另在協商回應加 lossHold=1：懂的 client 照樣回報 LOSS，但 IDR 到之前不把幀送進解碼器
    /// §VR-AV1-RFI：同 idr_hold，但 client 也認得作廢參考的恢復幀（VIPLE_VR_CLIENT_CAP_HOLD_RFI）時，丟幀後不送 IDR、
    /// 改讓下一張只參考丟幀之前那張（NVENC reference frame invalidation，跟 HEVC 的 §VR-RFI 同一條路）。做不到就照舊送 IDR
    rfi_hold,
    wave,  ///< 協商成 recovery=intra，LOSS 用 intra refresh 波（2.0.414 以前的行為；頭盔 AV1 已知會壞，只當對照）
  };

  /// 設定鍵沒寫或寫錯時用的值。idr_feed 在等 IDR 的期間照常送幀，缺參考解出來的壞畫面會留在解碼器裡。
  /// 2026-12-24 從 idr_hold 改成 rfi_hold：真頭盔經外網、每分鐘丟約 100 次的同一條線，兩種各跑兩場，
  /// idr_hold 每分鐘有 11～17 秒停住（一成的停頓約 285 ms，撞上連發時的 IDR 間隔）、約 106 fps；
  /// rfi_hold 停 4.2～4.6 秒（一成約 50 ms）、128 fps 以上。
  /// NVENC 的 AV1 只留得住最近約 4 張參考（實測，跟 maxNumRefFramesInDPB 無關）：作廢 1～3 張時下一張是 P，更多時它自己
  /// 改成 IDR，client 兩種都認。真的 P 幀恢復點在頭盔的硬體解碼器上跳過 1～4 張後，265 張與軟體解碼完全相同。
  constexpr av1_recovery_e av1_recovery_default = av1_recovery_e::rfi_hold;

  constexpr const char *av1_recovery_name(av1_recovery_e policy) {
    switch (policy) {
      case av1_recovery_e::idr_wait:
        return "idr_wait";
      case av1_recovery_e::idr_feed:
        return "idr_feed";
      case av1_recovery_e::idr_hold:
        return "idr_hold";
      case av1_recovery_e::rfi_hold:
        return "rfi_hold";
      case av1_recovery_e::wave:
        return "wave";
    }
    return "rfi_hold";
  }

  /**
   * @brief 這個平台的 VR 擷取收不收 AV1。Linux 的 VR 擷取只收 H.264 與 HEVC
   *        （platform/linux/display_linux_vr.cpp 的 is_codec_supported），宣告了 client 會協商成 AV1、然後擷取失敗。
   */
#ifdef _WIN32
  constexpr bool av1_capture_supported = true;
#else
  constexpr bool av1_capture_supported = false;
#endif

  /**
   * @brief VR 能不能用 AV1。/serverinfo 的能力位元與協商共用這一個條件，兩邊不會說不一樣的話。
   * @param mode 設定鍵 vr_av1。
   * @param active_av1_mode 這次編碼器探測的結果（>= 2 才是可用；主機網頁的 AV1 Support 選停用時是 1）。
   * @param encoder_is_nvenc 探測選到的編碼器是 NVENC（呼叫端傳 video::active_encoder_is_nvenc()）。AV1 的 CBR 校準、VBV、
   *        QP 訊號與隨選 intra refresh 都只在 NVENC 那條路徑；AMD／Intel 的 AV1 在 VR 沒驗過，照舊 HEVC，明寫 enabled 也一樣。
   * @param capture_supports_av1 這個平台的 VR 擷取收不收 AV1（呼叫端傳 av1_capture_supported）。
   */
  constexpr bool av1_allowed(av1_mode_e mode, int active_av1_mode, bool encoder_is_nvenc, bool capture_supports_av1) {
    return mode != av1_mode_e::disabled && capture_supports_av1 && encoder_is_nvenc && active_av1_mode >= 2;
  }

#ifdef VIPLE_AV1_POLICY_HAS_WIRE
  /**
   * @brief /serverinfo 要宣告的 VR AV1 能力位元（VIPLE_VR_SERVER_CAP_VR_AV1*；0＝不宣告）。
   * @param allowed av1_allowed() 的結果。
   *
   * 舊位元（0x2000）只在使用者明寫 enabled 時宣告：2.0.417 的頭盔認得它，卻沒有「丟幀後停送到關鍵幀」，
   * 主機自動更新、頭盔沒更新時會回到「丟一張之後畫面一路花」。
   */
  constexpr uint32_t av1_server_caps(av1_mode_e mode, bool allowed) {
    if (!allowed) {
      return 0;
    }
    return VIPLE_VR_SERVER_CAP_VR_AV1_HOLD | (mode == av1_mode_e::enabled ? VIPLE_VR_SERVER_CAP_VR_AV1 : 0);
  }
#endif

  /**
   * @brief 這一場要不要用 intra refresh 波恢復（false＝LOSS 走 IDR，client 也照 recovery=idr 的規則停送）。
   * @param is_av1 協商出來的格式是 AV1。
   * @param is_pyrowave 協商出來的格式是 PyroWave（每幀都是 intra，沒有波可做）。
   * @param client_intra client 宣告支援 intra 恢復。
   * @param server_intra 這次探測的編碼器支援 VR 的 intra refresh。
   */
  constexpr bool recovery_intra_for(bool is_av1, bool is_pyrowave, bool client_intra, bool server_intra, av1_recovery_e av1_policy) {
    if (is_pyrowave) {
      return false;
    }
    if (is_av1 && av1_policy == av1_recovery_e::idr_wait) {
      return false;
    }
    return client_intra && server_intra;
  }

  /**
   * @brief recovery=intra 的場次裡，LOSS 觸發的波要不要直接換成一張 IDR。AV1 除了對照用的 wave 政策以外都要。
   */
  constexpr bool loss_wave_needs_idr(bool is_av1, av1_recovery_e av1_policy) {
    return is_av1 && av1_policy != av1_recovery_e::wave;
  }

  /**
   * @brief 協商回應要不要帶 lossHold=1。帶了之後，懂的 client 丟幀時照樣走 LOSS 協定（每條連線各送一份、server 調高 FEC），
   *        但在 IDR 到達之前不把幀送進解碼器——AV1 缺參考的幀解出來是壞的，還會留在解碼器的參考裡。
   *        和 idr_wait 的差別：idr_wait 協商成 recovery=idr，整個 LOSS 協定都不用。
   * @param recovery_intra 這一場協商出來的恢復方式（recovery_intra_for 的結果）。
   */
  constexpr bool loss_hold_for(bool is_av1, bool recovery_intra, av1_recovery_e av1_policy) {
    return is_av1 && recovery_intra && (av1_policy == av1_recovery_e::idr_hold || av1_policy == av1_recovery_e::rfi_hold);
  }

  /**
   * @brief §VR-AV1-RFI：這一場的 AV1 能不能用作廢參考恢復（呼叫端另外看平台與編碼器，條件跟 HEVC 的 §VR-RFI 相同）。
   * @param loss_hold loss_hold_for() 的結果：client 沒有停送的話，中間缺參考的幀會進解碼器，作廢參考沒有意義。
   * @param client_hold_rfi client 宣告了 VIPLE_VR_CLIENT_CAP_HOLD_RFI；沒宣告的 client 停送到 IDR 為止，看不懂恢復幀。
   */
  constexpr bool hold_rfi_for(bool loss_hold, bool client_hold_rfi, av1_recovery_e av1_policy) {
    return loss_hold && client_hold_rfi && av1_policy == av1_recovery_e::rfi_hold;
  }
}  // namespace vr
