/**
 * @file src/platform/linux/nvenc_cuda_flat.h
 * @brief Linux 平面串流的原生 CUDA NVENC 裝置（外層仍由 video.cpp 的 nvenc_encode_session_t 驅動）。
 */
#pragma once

#if defined(__linux__) && !defined(__FreeBSD__)

// standard includes
#include <memory>

// local includes
#include "src/video.h"

namespace platf {
  struct encode_device_t;
  struct avcodec_encode_device_t;
}  // namespace platf

namespace platf::flat_nvenc {

  /// 符合條件時把 avcodec 編碼裝置換成原生 CUDA NVENC 包裝（保留原裝置給失敗時退回 FFmpeg）；不符合回原裝置。
  /// §FLAT-NVENC：hdr_metadata 是 HDR 場次從 display 取到的靜態中繼資料（沒有時 nullptr），開場時交給原生路徑寫進 IDR。
  std::unique_ptr<platf::encode_device_t> maybe_wrap(
    std::unique_ptr<platf::encode_device_t> legacy,
    const video::config_t &config,
    int display_width,
    int display_height,
    int offset_x,
    int offset_y,
    const SS_HDR_METADATA *hdr_metadata = nullptr
  );

  /// 這個裝置是我們的包裝（不是 FFmpeg 的 avcodec 裝置）。
  bool is_native(const platf::encode_device_t *device);

  /// 開場編碼失敗時取回原本的 avcodec 裝置（包裝會一併收掉）；不是原生包裝回 nullptr。
  std::unique_ptr<platf::avcodec_encode_device_t> take_fallback(platf::encode_device_t *device);

  /// 原生 NVENC 是否真的開了 RFI（探測宣告 capability 用）。
  bool native_rfi(const platf::encode_device_t *device);

  /// §FLAT-NVENC-444：原生編碼器是否真的回報 GPU 支援 4:4:4（NV_ENC_CAPS_SUPPORT_YUV444_ENCODE）。
  bool gpu_supports_yuv444(const platf::encode_device_t *device);

  /// 第一張真的編出來時印開場那行（同一場只印一次）。
  void log_native_path(platf::encode_device_t *device);

  /// 退回 FFmpeg 時印 [VIPLE-FLAT-NVENC] path=ffmpeg reason=...
  void log_ffmpeg_reason(const char *reason, bool enabled);

  /// §FLAT-NVENC-444：4:4:4 不走 FFmpeg 時印 [VIPLE-FLAT-NVENC] path=failed reason=...
  void log_failed_reason(const char *reason, bool enabled);

}  // namespace platf::flat_nvenc

#endif
