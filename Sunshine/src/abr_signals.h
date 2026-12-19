/**
 * @file src/abr_signals.h
 * @brief §ABR-ADAPT：編碼端給碼率控制器的訊號（行程內全域，跨執行緒用 atomic）。
 *
 * 只有一路編碼在跑（VR 或桌面串流同時只有一個 session 在編碼）時用全域值就夠；
 * 沒有資料時是 -1，讀的一方要當成「不知道」。
 * 同時有兩場以上時分不出值是哪一場的編碼器寫的：讀的一方一律經 read()，它在多場時全部回「不知道」。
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
  /// §NVENC-FF-RAMP：目前這個編碼器改碼率會不會強制一張 IDR（Linux 的 FFmpeg *_nvenc；判斷在 nvenc_ff_ramp_policy.h）。
  /// 編碼迴圈每次開始（含編碼器重建）時寫；false＝不會或不知道。平面場次的碼率控制器用它把回升合併成較少次
  inline std::atomic<bool> rate_change_forces_idr {false};

  /// AV1 的 frameAvgQP 是 qindex，不是 HEVC 的 0–51。畫質閘只認 HEVC 那把尺，所以在進 EMA 前換一次。
  /// 校準（Eleven Table Tennis、2880×1440 半速，2.0.395 預設場）：HEVC 停在閘門 QP 7.8、約 73 Mbps。
  /// AV1 在約 83 Mbps 時 raw qindex 約 62，VMAF 已經不低於那個 HEVC 點；2/11 會把 62 換成 QP 11，
  /// 高於飽和門檻 10，於是繼續爬到 qindex 約 47（QP 8）才停，實際約 115 Mbps，MTP 多約 3 ms。
  /// 4/31 讓 62 落在 QP 8（跟 HEVC 同一段維持帶），47 落在回收門檻 QP 6。qindex ≤ 0 原樣回傳。
  inline int av1_qindex_to_gate_qp(int qindex) {
    if (qindex <= 0) {
      return qindex;
    }
    const int mapped = (qindex * 4) / 31;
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

  /// §VR-LINUX-QP（2026-12-07）：一卡一眼兩台編碼器各回報一個平均 QP，交給 note_frame_qp 的是較大（較差）的那一個：
  /// 兩眼都夠好才算畫質飽和。一邊沒有（≤ 0）時用另一邊；兩邊都沒有＝-1（note_frame_qp 會略過）
  inline int dual_frame_qp(int left, int right) {
    if (left <= 0) {
      return right > 0 ? right : -1;
    }
    if (right <= 0) {
      return left;
    }
    return left > right ? left : right;
  }

  /// 編碼器建立時呼叫，清掉上一個 session 的值。kbps＝控制器要求的目標碼率（不知道給 -1）。
  /// AV1 的編碼器 average 會再乘 1000/1090，這裡仍記要求值，10s log 的 enc 才跟 applied 對得起來。
  inline void reset(int codec_id, int kbps = -1) {
    avg_qp_x100.store(-1, std::memory_order_relaxed);
    avg_qp_raw_x100.store(-1, std::memory_order_relaxed);
    codec.store(codec_id, std::memory_order_relaxed);
    enc_kbps.store(kbps, std::memory_order_relaxed);
    rate_change_forces_idr.store(false, std::memory_order_relaxed);  // 編碼迴圈在 reset() 之後自己發布
  }

  /// 讀的一方拿到的一組值；欄位意義同上面的全域值，-1＝不知道
  struct snapshot_t {
    int avg_qp_x100 = -1;
    int avg_qp_raw_x100 = -1;
    int codec = -1;
    int enc_kbps = -1;
    bool rate_change_forces_idr = false;  ///< false＝不會或不知道
  };

  /// 碼率控制器與 10 秒 log 一律從這裡讀。running_sessions＝行程內正在跑的場次數（2D 與 VR 都算）：
  /// 兩場以上時這些值可能是別場的編碼器寫的，全部當成「不知道」，不拿別場的畫質來決定這一場的碼率。
  inline snapshot_t read(unsigned running_sessions) {
    snapshot_t s;
    if (running_sessions > 1) {
      return s;
    }
    s.avg_qp_x100 = avg_qp_x100.load(std::memory_order_relaxed);
    s.avg_qp_raw_x100 = avg_qp_raw_x100.load(std::memory_order_relaxed);
    s.codec = codec.load(std::memory_order_relaxed);
    s.enc_kbps = enc_kbps.load(std::memory_order_relaxed);
    s.rate_change_forces_idr = rate_change_forces_idr.load(std::memory_order_relaxed);
    return s;
  }
}  // namespace abr_signals
