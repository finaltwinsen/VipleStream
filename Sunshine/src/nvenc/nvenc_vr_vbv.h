/**
 * @file src/nvenc/nvenc_vr_vbv.h
 * @brief §VR-AV1-IDR-QUALITY（2026-12-14）：VR＋AV1 的 VBV 大小（nvenc_base 建立與中途改幀率共用同一條式子）。
 *
 * 12-14 頭盔單卡 AV1：丟包後的恢復 IDR 只有 41～52 KB，跟一般 P 幀差不多大，每約 5 秒一張糊的恢復幀。
 * 原因是 §VR-AV1-CBR 把 VBV 設成剛好一幀：CBR＋單幀 VBV 時 I 幀能拿的位元只有一幀的預算。NVENC 的
 * lowDelayKeyFrameScale（I 幀可以比 P 幀大幾倍）在 HEVC 有效，AV1 實測不理（host 的 5060 Ti，1～4 輸出位元組完全相同）。
 *
 * host 上離線量測（ffmpeg av1_nvenc，P1＋ULL＋CBR＋quarter-res two-pass，跟 server 同設定；4320x2160 VR 片段、
 * 每秒一張 IDR、要求 67.5 Mbps；PSNR 掉幅＝IDR 對前 6 張的平均）：
 *   VBV 1 幀：IDR 46 KB、PSNR 掉 8.3 dB；P p99 51 KB、max 69 KB
 *   VBV 1.5 ：IDR 72 KB、掉 5.4 dB；P max 78 KB
 *   VBV 2 幀：IDR 96 KB、掉 3.5 dB（下一張再少 1.9 dB）；P p99 52 KB、max 95 KB
 *   VBV 3 幀：IDR 126 KB（max 150 KB）、掉 1.8 dB；P max 95 KB
 * 取 2 幀：恢復 IDR 發生在正在丟包的時候，張越大越容易自己又被丟，3 幀的 IDR 已經是一般幀的 3 倍。
 * 平均碼率不變（AV1 9% 校準不受影響），P 幀的 p99 也不變；只有少數 P 幀（場景大變）上限跟著變大。
 */
#pragma once

#include <cstdint>

namespace nvenc {

  /// VR＋AV1 的 VBV＝這麼多幀（建立時的式子是 average／fps × (100 + 百分比)／100）
  inline constexpr int kVrAv1VbvFrames = 2;

  /// 建立與中途改幀率共用：VR＋AV1 固定 (kVrAv1VbvFrames−1)×100%，其他照設定檔的 nvenc_vbv_increase
  inline int vbv_percentage_increase_for(bool vr_av1_cbr, int configured_pct) {
    return vr_av1_cbr ? (kVrAv1VbvFrames - 1) * 100 : configured_pct;
  }

  /// VBV 大小（bits）：average／fps，再加上百分比
  inline uint32_t vbv_bits(uint32_t average_bps, int framerate, int pct_increase) {
    const uint32_t fps = static_cast<uint32_t>(framerate > 0 ? framerate : 1);
    uint32_t vbv = static_cast<uint32_t>(static_cast<uint64_t>(average_bps) / fps);
    if (pct_increase > 0) {
      vbv += static_cast<uint32_t>(static_cast<uint64_t>(vbv) * static_cast<uint32_t>(pct_increase) / 100u);
    }
    return vbv;
  }

}  // namespace nvenc
