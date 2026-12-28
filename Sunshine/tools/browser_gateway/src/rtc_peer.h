/**
 * @file rtc_peer.h
 * @brief 一次 WebRTC 連線（libdatachannel）：影像與聲音走 RTP、輸入走 DataChannel（docs/specs/browser_streaming.md §5.2、§6）。
 */
#pragma once

#include "codec_info.h"
#include "util.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gw {
  struct rtc_config_t {
    uint16_t udp_port {};
    std::string bind_address;  ///< 空＝所有介面
    std::vector<std::string> stun;  ///< `主機:埠`；空＝只用主機候選。只用第一個，見 rtc_peer_t
  };

  struct rtc_report_t {
    uint16_t highest_seq {};  ///< 收到的最高 RTP 序號
    int32_t cumulative_lost {};  ///< 累計掉了幾個封包；重傳補回來的已扣掉，所以可能變小
    uint32_t jitter {};  ///< 單位是 RTP 時鐘（90 kHz）
    std::optional<int> rtt_ms;
  };

  /// 開始到現在的累計
  struct rtc_counts_t {
    uint64_t sent {};  ///< 影像封包，不含補送的
    uint64_t nacks {};  ///< 瀏覽器要過幾次補送（一次可能要好幾個）
    uint64_t resent {};
  };

  /// 都從 libdatachannel 的執行緒呼叫，收的那一方自己轉到主執行緒
  struct rtc_events_t {
    std::function<void(std::string sdp)> offer;
    std::function<void(std::string candidate, std::string mid)> candidate;
    std::function<void()> path;  ///< 找到通的路了（還沒做完加密的握手）；可能不只一次
    std::function<void()> connected;
    std::function<void()> failed;  ///< 斷線或失敗；可能不只一次
    std::function<void(bytes_t)> input;
    std::function<void()> key_request;
    /// 瀏覽器的接收報告
    std::function<void(rtc_report_t)> report;
  };

  class rtc_peer_t {
  public:
    /// 建立並產生 offer。失敗丟例外。
    /// data_only＝瀏覽器的 WebRTC 不收這種影像：只開 DataChannel，不提影像與聲音的軌
    rtc_peer_t(const rtc_config_t &config, codec_e codec, rtc_events_t events, bool data_only = false);
    ~rtc_peer_t();
    rtc_peer_t(const rtc_peer_t &) = delete;
    rtc_peer_t &operator=(const rtc_peer_t &) = delete;

    /// SDP 不能用、或瀏覽器不收這個編碼時回 false。audio_only＝answer 的明確欄位 audioOnly：
    /// 沒有影像 H.264 也留著連線，只送 DataChannel 聲音（舊頁面不帶，照舊要求影像）
    bool answer(const std::string &sdp, bool audio_only = false);
    bool audio_only() const;  ///< 這次 answer 談成只有 DataChannel 沒有影像
    void candidate(const std::string &candidate, const std::string &mid);

    bool ready() const;  ///< 影像與聲音的通道都開了（audio_only 只看聲音的 DataChannel）
    rtc_counts_t counts() const;
    std::string path() const;  ///< 現在走哪一種候選：`自己的>瀏覽器的`，例如 `host4>srflx4`；不含位址
    /// 回傳這一幀最後一個封包的序號；沒送出去回 nullopt
    static uint32_t rtp_time(uint64_t pts_us) {
      return static_cast<uint32_t>(pts_us * 9 / 100);
    }

    std::optional<uint16_t> send_video(std::span<const uint8_t> bitstream, uint64_t pts_us);
    void send_audio(std::span<const uint8_t> packet);
    void audio_arrived();  ///< 瀏覽器說 RTP 的聲音收得到：DataChannel 那一份不用再送
    void send_motion(std::span<const uint8_t> packet);  ///< 動態向量，走 DataChannel；有東西在等就不送
    void set_rate(int stream_kbps);  ///< 影像現在的碼率；關鍵幀照它的幾倍分散送出

  private:
    void add_tracks(codec_e codec, const std::shared_ptr<rtc_events_t> &ev);
    void add_channels(const std::shared_ptr<rtc_events_t> &ev);
    void send_sound(std::span<const uint8_t> body);
    void send_data(std::span<const uint8_t> packet, size_t limit);

    struct impl_t;
    std::unique_ptr<impl_t> impl;
  };
}  // namespace gw
