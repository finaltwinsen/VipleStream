/**
 * @file src/vr/vr_mv_late.h
 * @brief §PALVR-LATE-MV：直接提交（captureSource = 2）色幀已經送出、MV 仍是 seq_pending 時的補送。
 *
 * 色幀不等 MV。廣播端在影像封包送完後登記（幀號、engine_frame_seq、門檻）。
 * 背景執行緒再 snapshot，序號對上就用原本的 T_MV 格式送出（幀號是那張色幀的幀號）。
 * 超過約兩個串流幀就放棄。captureSource 0／1 不會登記。
 *
 * 非 Windows 是空實作，stream.cpp 不必包 #ifdef。
 */
#pragma once

#include <cstdint>
#include <memory>

namespace vr::mv_late {

  /// 補送一幀壓縮流。回傳送出的資料報數；0＝這次沒送成（呼叫端留著再試）。
  /// ctx 是登記時 keep 住的物件（Windows 上是 multilink hub）。
  using send_fn = int (*)(void *ctx, uint32_t video_frame_index, uint8_t frame_step, uint16_t gain_q10, const uint8_t *data, size_t len);

#if defined(_WIN32)
  /**
   * @brief 登記一張已送出、MV 還在 seq_pending 的色幀。
   * @param budget_us 從現在起最多再等多久（兩個串流幀的時間）。太小會被抬到 2 ms，太大封頂 200 ms。
   * @param keep 送出期間抓住的物件（hub 的 shared_ptr 轉成 void 即可，解構子仍會毀掉原本的型別）。
   */
  void enqueue(uint32_t video_frame_index, uint64_t engine_frame_seq, uint16_t gain_q10, int64_t budget_us, const std::shared_ptr<void> &keep, send_fn send);

  /// 取走這一窗的補送成功／逾時放棄次數（10 秒 log 用，取走後歸零）。
  void take_window(uint64_t &sent, uint64_t &drop) noexcept;
#else
  inline void enqueue(uint32_t, uint64_t, uint16_t, int64_t, const std::shared_ptr<void> &, send_fn) {}
  inline void take_window(uint64_t &sent, uint64_t &drop) noexcept {
    sent = 0;
    drop = 0;
  }
#endif

}  // namespace vr::mv_late
