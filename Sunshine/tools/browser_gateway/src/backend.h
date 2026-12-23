/**
 * @file backend.h
 * @brief 串流來源的介面。正式的是 moonlight_session（moonlight-common-c）；測試用假的，才能不靠主機驗整條路。
 */
#pragma once

#include "codec_info.h"
#include "input.h"
#include "util.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gw {
  constexpr size_t video_header_size = 16;
  constexpr size_t motion_header_size = 12;  ///< WebRTC 時另外送的動態向量，見規格 §5.2
  constexpr size_t audio_header_size = 8;
  constexpr uint8_t audio_clock_flag = 1;  ///< 標頭第 1 個位元組：後面 4 個位元組是這一包從主機到這裡的時間（毫秒）

  struct video_frame_t {
    /// 前 video_header_size 個位元組留給 §5.2 的標頭，後面是位元流：WebSocket 可以整塊送，不必再複製一次
    std::shared_ptr<bytes_t> packet;
    uint32_t number {};
    uint64_t pts_us {};  ///< 標頭只放低 32 位元；RTP 的時間要用完整的算，否則 71 分鐘繞回時會跳
    bool key {};
  };

  struct stream_request_t {
    int app {};
    int width {};
    int height {};
    int fps {};
    int limit_kbps {};  ///< 使用者要的上限；server 之後只能在這以下調
    int start_kbps {};
    bool motion {};  ///< 瀏覽器要自己補幀：請 server 把動態向量附在每張影像後面
    std::vector<codec_e> codecs;  ///< 照瀏覽器的偏好排
    bool takeover {};
  };

  struct stream_end_t {
    std::string code;  ///< §5.1 end 的 code
    std::string message;
    std::string owner;
  };

  /// 主機的游標有沒有被程式藏起來；不知道時頁面照沒有這個訊號的規則決定要不要鎖住滑鼠
  enum class cursor_e {
    unknown,
    shown,
    hidden
  };

  /// 都可能從任何執行緒呼叫，收的那一方自己轉到主執行緒
  struct stream_events_t {
    std::function<void(const char *)> stage;
    std::function<void(codec_e, int width, int height, int fps)> format;
    std::function<void(video_frame_t)> video;
    std::function<void(shared_bytes_t)> audio;  ///< 已含 §5.2 的聲音標頭
    std::function<void(uint8_t slot, uint16_t low, uint16_t high)> rumble;
    std::function<void(cursor_e)> cursor;  ///< 改變時才有；舊的主機一直沒有
    std::function<void(int applied_kbps, int max_kbps, int fps)> bitrate;  ///< set_bitrate 之後 host 實際怎麼做；0＝沒說，applied 是負數＝這次沒有成功
    std::function<void(stream_end_t)> ended;  ///< 一場剛好一次，而且一定是最後一個；之後才可以再 start
  };

  class stream_backend_t: public input_sink_t {
  public:
    virtual void start(stream_request_t request, stream_events_t events) = 0;
    /// 不等待；結束後會有 ended。quit_app 為 true 時連應用程式一起關
    virtual void stop(bool quit_app) = 0;
    virtual void request_idr() = 0;
    /// fps＝每秒送幾張（開場的張數，或它的一半、四分之一），舊的主機不認得、照舊
    virtual void set_bitrate(int kbps, int fps) = 0;
  };
}  // namespace gw
