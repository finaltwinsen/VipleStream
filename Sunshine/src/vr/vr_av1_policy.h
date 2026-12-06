/**
 * @file src/vr/vr_av1_policy.h
 * @brief §VR-AV1-LOSS：VR 場次用不用 AV1、AV1 丟幀後怎麼恢復的判斷（純函式，方便單元測試）。
 *
 * 背景：頭盔的 AV1 硬體解碼器在 VR 場次丟一張之後畫面一路花到結束（2026-12-03 配戴），2.0.417 因此不再宣告
 * VR 的 AV1。要重新開放，得先在真頭盔上比較幾種恢復方式；這裡的開關只給那個對照實驗用，預設關閉時
 * 行為和 2.0.417 對新版 client 完全相同，對硬送 AV1 的舊開發版 client 則改走 HEVC（比 2.0.417 更保守）。
 */
#pragma once

namespace vr {
  /**
   * @brief AV1 的 VR 場次丟幀後的恢復方式（設定鍵 vr_av1_recovery，只在 vr_av1 = enabled 時有意義）。
   */
  enum class av1_recovery_e {
    idr_wait,  ///< 協商成 recovery=idr：client 丟幀後不再把後面的幀送進解碼器，等 IDR
    idr_feed,  ///< 協商成 recovery=intra，但 LOSS 一律送 IDR；client 等 IDR 的期間照常送幀（2.0.417 的行為）
    idr_hold,  ///< 同 idr_feed，另在協商回應加 lossHold=1：懂的 client 照樣回報 LOSS，但 IDR 到之前不把幀送進解碼器
    wave,  ///< 協商成 recovery=intra，LOSS 用 intra refresh 波（2.0.414 以前的行為；頭盔 AV1 已知會壞，只當對照）
  };

  /// 設定鍵沒寫或寫錯時用的值。無人場次 7 次丟幀全部恢復、頭盔解碼器 0 張被吞的是 idr_hold（2026-12-04）；
  /// idr_feed 在等 IDR 的期間照常送幀，缺參考解出來的壞畫面會留在解碼器裡。VR 的 AV1 本身仍由 vr_av1 關著
  constexpr av1_recovery_e av1_recovery_default = av1_recovery_e::idr_hold;

  constexpr const char *av1_recovery_name(av1_recovery_e policy) {
    switch (policy) {
      case av1_recovery_e::idr_wait:
        return "idr_wait";
      case av1_recovery_e::idr_feed:
        return "idr_feed";
      case av1_recovery_e::idr_hold:
        return "idr_hold";
      case av1_recovery_e::wave:
        return "wave";
    }
    return "idr_hold";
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
   * @param config_enabled 設定鍵 vr_av1。
   * @param active_av1_mode 這次編碼器探測的結果（>= 2 才是可用）。
   * @param capture_supports_av1 這個平台的 VR 擷取收不收 AV1（呼叫端傳 av1_capture_supported）。
   */
  constexpr bool av1_allowed(bool config_enabled, int active_av1_mode, bool capture_supports_av1) {
    return config_enabled && capture_supports_av1 && active_av1_mode >= 2;
  }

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
    return is_av1 && recovery_intra && av1_policy == av1_recovery_e::idr_hold;
  }
}  // namespace vr
