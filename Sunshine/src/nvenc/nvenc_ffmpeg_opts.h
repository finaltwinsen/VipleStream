/**
 * @file src/nvenc/nvenc_ffmpeg_opts.h
 * @brief §NVENC-FFMPEG-AQ（2.1.189 起）：把 nvenc_config 的設定換成 FFmpeg *_nvenc 編碼器的選項。
 *
 * FFmpeg 的 h264_nvenc、hevc_nvenc、av1_nvenc 都有「spatial-aq」（7.1、8.0 與目前的開發版核對過；底線寫法 spatial_aq 只有
 * h264／hevc 的舊別名，新版已拿掉）。以前送的是「aq」：三個編碼器都沒有這個選項，avcodec_open2 不會報錯，設定就一直沒作用。
 *
 * 只有使用者真的寫了 nvenc_spatial_aq 才送：nvenc_config 的程式預設是「開」（Windows 原生 NVENC 用），網頁與說明寫的預設是「關」。
 * 照程式預設送的話，沒動過設定的人在這條路上會突然打開 AQ。Linux 的原生 NVENC（nvenc_cuda_tune.h）也是有寫才套。
 * 沒寫、或寫 disabled 時行為跟以前相同（FFmpeg 的預設是 0，不動 preset 帶的值）。
 *
 * 只依賴標準函式庫；測試 tests/unit/test_nvenc_ffmpeg_opts.cpp。
 */
#pragma once

#include <optional>
#include <string_view>

#include "nvenc_config.h"

namespace nvenc::ffmpeg {

  inline constexpr std::string_view k_spatial_aq_option = "spatial-aq";

  /// 要送給 FFmpeg 的 spatial-aq；nullopt＝不送
  inline std::optional<int> spatial_aq(const nvenc_config &config) {
    if (!config.adaptive_quantization_set) {
      return std::nullopt;
    }
    return config.adaptive_quantization ? 1 : 0;
  }

}  // namespace nvenc::ffmpeg
