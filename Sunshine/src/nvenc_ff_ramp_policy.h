/**
 * @file src/nvenc_ff_ramp_policy.h
 * @brief §NVENC-FF-RAMP：改碼率會強制 IDR 的編碼器（Linux 的 FFmpeg *_nvenc），平面場次的回升在控制端合併成較少次（純函式，方便單元測試）。
 *
 * FFmpeg 的 *_nvenc 只要碼率有變就重設編碼器並強制一張 IDR（nvenc.c 寫死，Linux 連結預編譯的 FFmpeg 改不了），升、降各一張。
 * 回升原本每 1.5～2.5 秒送一步（stream.cpp 的 run_abr_aimd），等於爬回上限的路上每一步都是一張大幀。
 * 規則（只管「回升」，也就是 target > applied）：
 *   - 距上一次送出碼率事件不到 2 秒：不送（緊急降碼之後也不會馬上又升）。
 *   - target 到 applied 的 1.5 倍：送。
 *   - 不到 1.5 倍：距上一次送出滿 5 秒才送。
 *   - target 已經頂到上限（最後一步）：立刻送，不留一截永遠套不上去。
 * 調降、不變一律不擋——壅塞時要盡快降。
 * 合併期間遇到「有丟包但不降」的一輪（零星的隨機掉包）：還沒送的 target 留著，不收回 applied（loss_hold_target）。
 * 不這樣做的話，每幾秒掉一個包的線路上 target 永遠累積不到門檻，碼率會卡在降碼後的值回不去。
 *
 * 為什麼放在控制端、不在編碼端留值：控制端的 applied（adaptiveBitrateKbps）必須是「真的送出過的值」。降碼基準是
 * min(target, applied)、塞車點記的也是 applied；在編碼端留值的話控制端以為已經套用，壅塞時會從一個編碼器沒有在用的高值往下降。
 * 這裡只決定「這一輪送不送」：沒送就不動 applied，target 照原本的規則繼續累積。
 *
 * 旗標為假（Windows 原生 NVENC、其他編碼器、多場次時讀不到）或 VR 場次：永遠不擋，行為和沒有這個檔時相同。
 */
#pragma once

#include <chrono>
#include <string_view>

namespace nvenc_ff_ramp {
  constexpr long long k_min_gap_ms = 2000;  ///< 距上一次送出碼率事件至少這麼久才送回升
  constexpr long long k_settle_ms = 5000;  ///< 回升不到 k_big_step 倍時，距上一次送出滿這麼久才送
  constexpr int k_big_step_num = 3;  ///< 回升到 applied 的 3/2 倍就送
  constexpr int k_big_step_den = 2;
  constexpr long long k_held_log_gap_ms = 5000;  ///< 「這一輪沒送」的 log 最多這麼久一行
  constexpr long long k_never = -1;  ///< since_ms 的特殊值：這一場還沒送過（或還沒印過）

  /**
   * @brief 編碼端：這個編碼器改碼率會不會強制 IDR。
   * @param avcodec_session 走 FFmpeg（avcodec）的編碼 session；原生 NVENC（Windows、Linux VR 的 CUDA 路徑）是 false
   * @param codec_name FFmpeg 的編碼器名稱（h264_nvenc／hevc_nvenc／av1_nvenc …）
   * @param vr VR 場次（VR 的碼率由自己的控制器決定，不走這裡的合併）
   */
  constexpr bool encoder_forces_idr(bool avcodec_session, std::string_view codec_name, bool vr) {
    return avcodec_session && !vr && codec_name.ends_with("_nvenc");
  }

  /// last 到 now 的毫秒數；last 是預設值（沒發生過）回 k_never。時鐘不會倒退，now 比 last 早時當成 0
  inline long long since_ms(std::chrono::steady_clock::time_point last, std::chrono::steady_clock::time_point now) {
    if (last == std::chrono::steady_clock::time_point {}) {
      return k_never;
    }
    if (now <= last) {
      return 0;
    }
    return (long long) std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
  }

  /**
   * @brief 回升（target > applied）現在該不該送。
   * @param applied_kbps 真的送出過的碼率
   * @param target_kbps 控制器累積的目標
   * @param since_send_ms 距上一次送出碼率事件（不論誰送的、升或降）的毫秒數；k_never＝這一場還沒送過，不擋
   */
  constexpr bool due(int applied_kbps, int target_kbps, long long since_send_ms) {
    if (since_send_ms < 0) {
      return true;
    }
    if (since_send_ms < k_min_gap_ms) {
      return false;
    }
    if ((long long) target_kbps * k_big_step_den >= (long long) applied_kbps * k_big_step_num) {
      return true;
    }
    return since_send_ms >= k_settle_ms;
  }

  /**
   * @brief run_abr_aimd 用：既有規則已經決定要送的這一輪，要不要先壓住不送。true＝不送（applied 不動，target 留著）。
   * @param forces_idr abr_signals 的旗標（多場次時讀到的是 false）
   * @param vr VR 場次
   * @param ceiling_kbps 這一輪的碼率上限（run_abr_aimd 的 maxBr）
   */
  constexpr bool hold_ramp(bool forces_idr, bool vr, int applied_kbps, int target_kbps, int ceiling_kbps, long long since_send_ms) {
    if (!forces_idr || vr) {
      return false;
    }
    if (target_kbps <= applied_kbps) {
      return false;  // 調降（或不變）：不擋
    }
    if (target_kbps >= ceiling_kbps) {
      return false;  // 頂到上限的最後一步：立刻送
    }
    return !due(applied_kbps, target_kbps, since_send_ms);
  }

  /**
   * @brief run_abr_aimd 的丟包分支用：這一輪有丟包但不降碼時，target 要停在哪裡。
   * 沒有合併（旗標為假或 VR）：min(target, applied)，和原本的規則相同——回升每一步早就送出了，收回的只是不到 10% 的尾巴。
   * 合併中而且有還沒送的回升（target > applied）：留著 target。這一輪不往上加（呼叫端照舊把零丟包計數歸零），只是不丟掉。
   */
  constexpr int loss_hold_target(bool forces_idr, bool vr, int applied_kbps, int target_kbps) {
    if (forces_idr && !vr && target_kbps > applied_kbps) {
      return target_kbps;
    }
    return target_kbps < applied_kbps ? target_kbps : applied_kbps;
  }

  /// 「這一輪沒送」的 log 要不要印。since_log_ms＝距上一次印的毫秒數（k_never＝還沒印過）
  constexpr bool held_log_due(long long since_log_ms) {
    return since_log_ms < 0 || since_log_ms >= k_held_log_gap_ms;
  }
}  // namespace nvenc_ff_ramp
