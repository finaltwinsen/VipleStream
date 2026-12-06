/**
 * @file src/audio_remote_rate.h
 * @brief 外地場次的聲音碼率。純函式，給單元測試直接用。
 *
 * 高品質立體聲是 512 kbps。VR 場次每條連線各送一份聲音，連 FEC 合計約 1.5 Mbps；外地線路常常只有十幾 Mbps，
 * 這些頻寬留給影像比較划算。256 kbps 的立體聲 Opus 仍然聽不出差別。區網場次、一般品質、環繞聲都不動。
 *
 * 碼率在編碼器建立時決定、整場不變：聲音的 FEC 以四個封包為一組，同一組內封包長度不同時 client 會整場停用聲音的 FEC。
 * 所以只看場次開始時對方的位址（公網或 VPN），不看之後量到的往返時間。
 */
#pragma once

namespace audio_remote_rate {

  /// 外地場次高品質立體聲的碼率（bps）
  constexpr int k_stereo_bitrate = 256000;

  /**
   * @brief 這一場聲音編碼實際用的碼率（bps）。
   * @param high_stereo 這一場用的是高品質立體聲那一組設定。
   * @param configured_bitrate 那一組設定原本的碼率。
   * @param remote_link 對方在外地（audio::config_t::REMOTE_LINK）。
   */
  constexpr int bitrate(bool high_stereo, int configured_bitrate, bool remote_link) {
    if (remote_link && high_stereo && configured_bitrate > k_stereo_bitrate) {
      return k_stereo_bitrate;
    }
    return configured_bitrate;
  }

}  // namespace audio_remote_rate
