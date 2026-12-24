/**
 * @file ws_transport.h
 * @brief 一條 WebSocket：讀訊息、照優先順序送（控制 > 聲音 > 影像）、量本機佇列有多舊。只在主執行緒上用。
 */
#pragma once

#include "control_queue.h"
#include "util.h"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace gw {
  struct ws_events_t {
    std::function<void(std::string_view)> text;
    std::function<void(std::span<const uint8_t>)> binary;
    std::function<void()> closed;  ///< 剛好一次
  };

  class ws_link_t {
  public:
    static constexpr size_t max_message = 256 * 1024;
    static constexpr size_t max_text = 64 * 1024;
    static constexpr uint64_t audio_limit_ms = 200;
    /// 一位觀看者還沒送出的影像最多留這麼多：對方不收時不可以一直堆在閘道記憶體
    static constexpr size_t max_video_bytes = 4 * 1024 * 1024;

    virtual ~ws_link_t() = default;
    virtual void start(ws_events_t events) = 0;

    /// latest 不是 0 時，還沒送出的同一種只留最新的
    void send_text(std::string message, control_e kind = control_e::normal, int latest = 0);
    /// 關鍵幀會把還沒送出去的舊影像清掉：之後的畫面不靠它們，送了只是更慢。回傳這次有沒有因上限丟掉佇列裡的畫面
    bool send_video(shared_bytes_t packet, bool key);
    void send_audio(shared_bytes_t packet);
    /// 還沒交給系統的影像裡最舊的一筆有多老
    int64_t video_backlog_ms(uint64_t now) const;
    /// 設定目前的影像碼率與往返時間，據此調整系統送出緩衝大小，讓聲音與輸入回應不必排在大量影像後面
    void set_video_window(int kbps, int rtt_ms);
    /// 送完控制訊息就關；對方不收也不會卡住（3 秒後硬關）
    void close();

  protected:
    struct item_t {
      std::string text;
      shared_bytes_t binary;
      uint64_t queued {};
    };

    std::optional<item_t> next_item(uint64_t now);
    virtual void pump() = 0;
    virtual void begin_close() = 0;
    virtual void abort() = 0;
    /// 把系統 TCP 送出緩衝調成這個大小（位元組）
    virtual void set_send_buffer(size_t) {}

    bool closing {};
    std::optional<uint64_t> video_in_flight;  ///< 正在寫的那一筆影像是什麼時候排進來的

  private:
    void drop_old_audio(uint64_t now);

    control_queue_t control;
    std::deque<item_t> audio;
    std::deque<item_t> video;
    size_t video_bytes {};
    int video_kbps {-1};  ///< -1＝還沒設定
    size_t video_window {};
  };

  using plain_stream_t = boost::beast::tcp_stream;
  using tls_stream_t = boost::asio::ssl::stream<boost::beast::tcp_stream>;
  using ws_request_t = boost::beast::http::request<boost::beast::http::string_body>;

  /// 完成交握後呼叫 ready（失敗就不呼叫）。lease 跟連線同生共死，給連線計數用。
  void accept_websocket(plain_stream_t stream, ws_request_t request, std::shared_ptr<void> lease, std::function<void(std::shared_ptr<ws_link_t>)> ready);
  void accept_websocket(tls_stream_t stream, ws_request_t request, std::shared_ptr<void> lease, std::function<void(std::shared_ptr<ws_link_t>)> ready);
}  // namespace gw
