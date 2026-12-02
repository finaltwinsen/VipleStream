/**
 * @file src/abr_signals.h
 * @brief §ABR-ADAPT：編碼端給碼率控制器的訊號（行程內全域，跨執行緒用 atomic）。
 *
 * 只有一路編碼在跑（VR 或桌面串流同時只有一個 session 在編碼），所以用全域值就夠；
 * 沒有資料時是 -1，讀的一方要當成「不知道」。
 */
#pragma once

#include <atomic>

namespace abr_signals {
  /// 非 IDR 幀平均 QP 的 EMA（× 100），AV1 已換成下面那把 HEVC 尺度；-1＝還沒有資料或編碼器不提供
  inline std::atomic<int> avg_qp_x100 {-1};
  /// AV1 未換算的 qindex EMA（× 100，已扣周邊 avgShift）。其他 codec 維持 -1。只給 10s log 的 raw=
  inline std::atomic<int> avg_qp_raw_x100 {-1};
  /// 目前編碼器的格式：0＝H.264、1＝HEVC、2＝AV1、-1＝未知
  inline std::atomic<int> codec {-1};
  /// 編碼器實際在用的目標碼率（kbps）：建立時的值，之後每次 reconfigure 成功更新；-1＝不知道（編碼器不回報）。
  /// 只給 log 用（[VIPLE-VR-ABR-FAST] 10s 的 enc=）：和控制器的 target 對不上＝決定沒有進編碼器
  inline std::atomic<int> enc_kbps {-1};

  /// AV1 的 frameAvgQP 是 qindex，不是 HEVC 的 0–51。畫質閘只認 HEVC 那把尺，所以在進 EMA 前換一次。
  /// 校準（Eleven Table Tennis、2880×1440 半速，AV1b）：扣完周邊後 qindex 約 55、線上約 90 Mbps，
  /// 對上 HEVC 約 75 Mbps、QP 約 7.5，兩邊 VMAF 都約 98。2/11 讓 55 落在飽和門檻 QP 10，不會一進場就 trim；
  /// 33 落在回收門檻 QP 6。qindex ≤ 0 原樣回傳（呼叫端會把它當成沒資料丟掉）。
  inline int av1_qindex_to_gate_qp(int qindex) {
    if (qindex <= 0) {
      return qindex;
    }
    const int mapped = (qindex * 2) / 11;
    if (mapped < 1) return 1;
    if (mapped > 51) return 51;
    return mapped;
  }

  /// 編碼器每出一幀呼叫（IDR 的 QP 和 P 幀不同，不算）。qp 是已扣周邊 avgShift 的值。
  inline void note_frame_qp(int qp, bool idr) {
    if (idr || qp <= 0) {
      return;
    }
    if (codec.load(std::memory_order_relaxed) == 2) {
      const int cur_raw = avg_qp_raw_x100.load(std::memory_order_relaxed);
      const int next_raw = cur_raw < 0 ? qp * 100 : cur_raw + (qp * 100 - cur_raw) / 10;  // α = 0.1
      avg_qp_raw_x100.store(next_raw, std::memory_order_relaxed);
      qp = av1_qindex_to_gate_qp(qp);
    }
    const int cur = avg_qp_x100.load(std::memory_order_relaxed);
    const int next = cur < 0 ? qp * 100 : cur + (qp * 100 - cur) / 10;  // α = 0.1
    avg_qp_x100.store(next, std::memory_order_relaxed);
  }

  /// 編碼器建立時呼叫，清掉上一個 session 的值。kbps＝控制器要求的目標碼率（不知道給 -1）。
  /// AV1 的編碼器 average 會再乘 1000/1090，這裡仍記要求值，10s log 的 enc 才跟 applied 對得起來。
  inline void reset(int codec_id, int kbps = -1) {
    avg_qp_x100.store(-1, std::memory_order_relaxed);
    avg_qp_raw_x100.store(-1, std::memory_order_relaxed);
    codec.store(codec_id, std::memory_order_relaxed);
    enc_kbps.store(kbps, std::memory_order_relaxed);
  }
}  // namespace abr_signals
