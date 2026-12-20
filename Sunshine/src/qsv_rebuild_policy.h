/**
 * @file src/qsv_rebuild_policy.h
 * @brief §QSV-ABR／§ABR-REBUILD：不能就地改碼率的 FFmpeg 編碼器重建時機與判定（純函式，方便單元測試）。
 *
 * 不只 QuickSync：FFmpeg 裡只有 *_nvenc 與 libx264 會在編碼中套用 bit_rate／rc_max_rate／rc_buffer_size；
 * *_qsv、*_amf、*_vaapi、*_mf、*_vulkan、*_videotoolbox、libx265、libsvtav1 只在開編碼器時讀一次，之後改了
 * 不生效，只能用新碼率重建。QuickSync 實測每次重建都是一張關鍵幀加上約 0.2 秒沒有新畫面（其他編碼器尚未實測）。
 * 2026-12-16 實測（Intel UHD、1080p60 桌面、經 VPN 連回）：一次丟包讓碼率從 17 Mbps 砍到 1.5 Mbps，之後回升每 1.5 秒
 * 一步、每一步都重建，一分鐘內重建 25 次。所以回升改成「夠大一步才重建」：
 *   - 調降：同一個編碼器用滿 2 秒就重建（壅塞時要盡快降下來）。
 *   - 回升：待套用的碼率到目前的 2 倍才重建；不到 2 倍的，等這個編碼器用滿 10 秒再套用。
 * 從 1.5 Mbps 回到 17 Mbps 約 4 次重建（原本約 18 次）。
 */
#pragma once

#include <algorithm>
#include <string_view>

namespace video::qsv_rebuild {
  constexpr long kMinAgeMs = 2000;  ///< 同一個編碼器至少用這麼久才重建
  constexpr long kRampSettleMs = 10000;  ///< 回升幅度不到 kRampFactor 倍時，等這麼久再套用
  constexpr int kRampFactor = 2;

  /// §ABR-REBUILD：FFmpeg 編碼器改 avctx->bit_rate 後是否會在下一張生效。
  /// 只有 *_nvenc 與 libx264 會就地重設；其他（含未知編碼器）一律回 false，改走重建以免假裝生效。
  constexpr bool takes_bitrate_in_place(std::string_view codec_name) {
    return codec_name == "libx264" || codec_name.find("nvenc") != std::string_view::npos;
  }

  /// @param current_kbps 目前這個編碼器建立時的碼率
  /// @param pending_kbps 待套用的碼率（0＝沒有）
  /// @param age_ms 目前這個編碼器已經用了多久
  constexpr bool due(int current_kbps, int pending_kbps, long age_ms) {
    if (pending_kbps <= 0 || age_ms < kMinAgeMs) {
      return false;
    }
    if (pending_kbps < current_kbps) {
      return true;
    }
    if ((long long) pending_kbps >= (long long) current_kbps * kRampFactor) {
      return true;
    }
    return age_ms >= kRampSettleMs;
  }

  /// 這次的碼率變動要把編碼器重建成多少 kbps；0＝差不到一成，維持目前的編碼器（當作已套用）。
  /// 建立編碼器時碼率會被主機的 max_bitrate 夾過，所以目標也要先用同一把尺夾過再比：不夾的話，目標高過上限時
  /// 每次調整都算「差超過一成」，重建出碼率一模一樣的編碼器，白送一張關鍵幀。
  /// @param enc_kbps 這次要套用的編碼器設定值
  /// @param host_max_kbps 主機設定的碼率上限（0＝沒有）
  /// @param current_kbps 目前這個編碼器實際的碼率（已經夾過）
  constexpr int rebuild_target_kbps(int enc_kbps, int host_max_kbps, long long current_kbps) {
    const int want = host_max_kbps > 0 ? std::min(enc_kbps, host_max_kbps) : enc_kbps;
    const long long diff = want > current_kbps ? want - current_kbps : current_kbps - want;
    return diff * 10 < current_kbps ? 0 : want;
  }

  /// 控制端（編碼器還沒開、拿不到實際的 codec 名稱時）用的同一個判斷：照選到的編碼器與影像格式猜「改碼率要不要重建」。
  /// 要跟 takes_bitrate_in_place() 對得上：軟體編碼的 H.264 是 libx264（就地改），HEVC 是 libx265、AV1 是 libsvtav1（要重建）。
  /// @param encoder_name video.cpp 的 encoder_t::name
  /// @param video_format 0＝H.264、1＝HEVC、2＝AV1
  constexpr bool encoder_rebuilds_for_bitrate(std::string_view encoder_name, int video_format) {
    if (encoder_name == "software") {
      return video_format == 1 || video_format == 2;
    }
    return encoder_name == "quicksync" || encoder_name == "amdvce" || encoder_name == "mediafoundation" ||
           encoder_name == "vaapi" || encoder_name == "vulkan" || encoder_name == "videotoolbox";
  }
}  // namespace video::qsv_rebuild
