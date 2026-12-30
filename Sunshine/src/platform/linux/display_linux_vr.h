/**
 * @file src/platform/linux/display_linux_vr.h
 * @brief Linux VR 擷取 display，接到 video.cpp 的 encode_run。
 *
 * captureSource=1（且不是 vrClip）走這裡。桌面擷取維持原本的 X11／KMS／Wayland。
 * 編碼是 NvencCuda（HEVC），不進 avcodec 的 hevc_nvenc。
 */
#pragma once

#include "src/video.h"

#include <optional>
#include <memory>

namespace platf::linux_vr {
  std::shared_ptr<display_t> make_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool is_linux_vr_display(const display_t &disp);

  // 不是 Linux VR display 時回 nullptr，呼叫端改走原本的編碼器。
  std::unique_ptr<encode_device_t> try_make_encode_device(display_t &disp, const video::config_t &config);

  // 認得出來才把 device 的所有權拿走。認不出來回 nullptr，device 維持原樣。
  std::unique_ptr<video::encode_session_t> adopt_session(std::unique_ptr<encode_device_t> &device);

  // 不是我們的 session 回 1。成功回 0，失敗回 -1。
  int encode_if_ours(
    int64_t frame_nr,
    video::encode_session_t &session,
    safe::mail_raw_t::queue_t<video::packet_t> &packets,
    void *channel_data,
    std::optional<std::chrono::steady_clock::time_point> frame_timestamp,
    const video::vr_frame_meta_t *vr_meta
  );

  // §REVIEW-1204 U002#2：場次中途改碼率（NvencCuda::reconfigure_bitrate，不插 IDR）。慣例同 encode_if_ours：
  // 不是我們的 session 回 1；驅動接受回 0；失敗回 -1（編碼器維持原本的碼率，呼叫端不可記成已套用）。
  // 只能在 encode_run 的編碼執行緒呼叫（跟 encode_if_ours 同一條，不加鎖）。
  int reconfigure_bitrate_if_ours(video::encode_session_t &session, int bitrate_kbps);

  bool encoder_supports_intra_refresh();

  /// §VR-DUAL-TILES（開發用）：測試開關檔 dual-test.conf 有 assume_dual_tiles = 1 時回 true＝協商時把 client 當成懂
  /// 這一場的分塊：一卡一眼＋分塊，或單卡分塊（§VR-SINGLE-TILES）。舊 client 與模擬頭盔畫不對，只用來在主機端驗證編碼與 log
  /// （同 force = 1 的用途）
  bool dual_test_assume_tiles();

  /// 開發用：測試開關檔 dual-test.conf 的 `layer_extra = KEY=VALUE;KEY=VALUE`，換成每行一筆、接在這一場下發給雙卡 layer 的
  /// 設定後面（後面的蓋過前面的）。用來在不重建 server 的情況下試一款新遊戲該用哪些設定；沒有這個檔或這一行回空字串
  std::string dual_test_layer_extra();

  /// §VR-ENC-OFFLOAD：dual-test.conf 的 `encode_offload`（1＝弱卡編右眼、0＝一卡一眼）。沒有這個檔或這個鍵回 nullopt。
  std::optional<bool> dual_test_encode_offload();

  /// §DUAL-RULES：一卡一眼場次的第二張卡開不起編碼器（重試用完）。串流不斷：兩個編碼器先都開在第一張卡，編排器看到這個
  /// 在遊戲接上之後（或還沒送出啟動時）改一張卡重開。有的話回 true、*why 放原因；旗標留著，到 reset（新的一場 start()）為止
  bool dual_encoder_failure(std::string *why);
  void reset_dual_encoder_failure();
}  // namespace platf::linux_vr
