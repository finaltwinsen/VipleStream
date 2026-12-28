/**
 * @file src/platform/windows/qsv_session.h
 * @brief §QSV-OLD-DRIVER：讓舊的 Intel 驅動也能用硬體編碼。
 *
 * FFmpeg 從 D3D11 裝置衍生 Quick Sync 時，要求執行元件回報的 DeviceID、LUID 與顯示卡完全一致。舊驅動的 Media SDK 執行元件
 * 對不上（回報 MFX -9「找不到」），整台主機就退回處理器編碼——同一台用不比對的方式開，硬體編碼是好的。
 * 所以 FFmpeg 開不成時自己開一次，條件一步一步放寬。
 */
#pragma once

struct AVBufferRef;

namespace platf::qsv {
  /**
   * @brief 從 D3D11VA 裝置衍生出 QSV 裝置。先照 FFmpeg 的方式；失敗才自己開工作階段。
   * @param out 成功時是新的 AV_HWDEVICE_TYPE_QSV 裝置，呼叫端負責釋放
   * @param d3d11 AV_HWDEVICE_TYPE_D3D11VA 裝置，已經設成可多執行緒使用
   * @return 0＝成功；其他＝FFmpeg 的錯誤碼
   */
  int derive_device(AVBufferRef **out, AVBufferRef *d3d11);
}  // namespace platf::qsv
