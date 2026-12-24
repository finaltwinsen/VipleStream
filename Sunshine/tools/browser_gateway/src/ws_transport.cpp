/**
 * @file ws_transport.cpp
 */
#include "ws_transport.h"

#include "rate_control.h"

#include <boost/asio.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <algorithm>

#ifndef _WIN32
  #include <netinet/tcp.h>
  #include <sys/socket.h>
#endif

namespace gw {
  namespace {
    namespace net = boost::asio;
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;

    constexpr size_t read_buffer_limit = ws_link_t::max_message + 4 * 1024;  ///< 比 max_message 大一點，超過時才會回正確的「訊息太大」

    template<class Next>
    class link_t final: public ws_link_t, public std::enable_shared_from_this<link_t<Next>> {
    public:
      link_t(Next stream, std::shared_ptr<void> connection_lease):
          ws {std::move(stream)},
          hard_close {ws.get_executor()},
          lease {std::move(connection_lease)},
          buffer {read_buffer_limit} {
      }

      void accept(ws_request_t request, std::function<void(std::shared_ptr<ws_link_t>)> ready) {
        auto &tcp = beast::get_lowest_layer(ws);
        tcp.expires_never();  // 之後改由 WebSocket 自己的逾時管
        beast::error_code ec;
        tcp.socket().set_option(net::ip::tcp::no_delay {true}, ec);
        // 先給夠用的初始值；知道目前碼率與來回時間後 set_video_window 會照 BDP 調整（太大時聲音排在影像後面，太小會限制長往返線路）
        tcp.socket().set_option(net::socket_base::send_buffer_size {256 * 1024}, ec);
#if defined(TCP_NOTSENT_LOWAT) && !defined(_WIN32)
        const int low = 32 * 1024;
        ::setsockopt(tcp.socket().native_handle(), IPPROTO_TCP, TCP_NOTSENT_LOWAT, &low, sizeof(low));
#endif
        ws.set_option(websocket::stream_base::timeout {std::chrono::seconds {10}, std::chrono::seconds {30}, true});
        ws.read_message_max(max_message);
        ws.auto_fragment(false);  // 一幀一個框，少一層分段標頭與多次加密
        ws.write_buffer_bytes(64 * 1024);

        auto req = std::make_shared<ws_request_t>(std::move(request));
        ws.async_accept(*req, [self = this->shared_from_this(), req, ready = std::move(ready)](beast::error_code err) {
          if (!err) {
            ready(self);
          }
        });
      }

      void start(ws_events_t e) override {
        events = std::move(e);
        read();
        pump();
      }

    private:
      void read() {
        ws.async_read(buffer, [self = this->shared_from_this()](beast::error_code ec, size_t) {
          if (ec) {
            self->finished();
            return;
          }
          const auto data = self->buffer.cdata();
          // 先讀下一筆會動到 buffer，所以處理完才繼續讀。處理中可能呼叫 close()，那之後 read 會自己失敗。
          if (self->events.text && self->ws.got_text()) {
            if (data.size() <= max_text) {
              self->events.text({static_cast<const char *>(data.data()), data.size()});
            }
          } else if (self->events.binary) {
            self->events.binary({static_cast<const uint8_t *>(data.data()), data.size()});
          }
          self->buffer.consume(self->buffer.size());
          self->read();
        });
      }

      void pump() override {
        if (writing || done || ended) {
          return;
        }
        auto item = next_item(now_ms());
        if (!item) {
          if (closing) {
            ended = true;
            ws.async_close(websocket::close_code::normal, [self = this->shared_from_this()](beast::error_code) {
              self->abort();
            });
          }
          return;
        }
        writing = true;
        current = std::move(*item);
        ws.text(!current.binary);
        const auto buf = current.binary ? net::buffer(*current.binary) : net::buffer(current.text);
        ws.async_write(buf, [self = this->shared_from_this()](beast::error_code ec, size_t) {
          self->writing = false;
          self->video_in_flight.reset();
          self->current = {};
          if (ec) {
            self->abort();  // 讀的那邊會因此收到錯誤，由它收尾
            return;
          }
          self->pump();
        });
      }

      void begin_close() override {
        hard_close.expires_after(std::chrono::seconds {3});
        hard_close.async_wait([self = this->shared_from_this()](beast::error_code ec) {
          if (!ec) {
            self->abort();
          }
        });
        pump();
      }

      /// 叫作業系統不要先把太多影像收進送出緩衝；太大時聲音與輸入回應只能等前面的影像送完
      void set_send_buffer(size_t bytes) override {
        constexpr size_t low = 8 * 1024;
        constexpr size_t high = 4 * 1024 * 1024;
        const auto size = static_cast<int>(std::clamp<size_t>(bytes, low, high));
        boost::system::error_code ec;
        beast::get_lowest_layer(ws).socket().set_option(net::socket_base::send_buffer_size {size}, ec);
      }

      void abort() override {
        beast::get_lowest_layer(ws).close();
      }

      void finished() {
        if (done) {
          return;
        }
        done = true;
        hard_close.cancel();
        // §REVIEW-1223 R1-L6：讀的那邊結束就整條關掉，還沒完成的寫入跟著結束、名額馬上還
        abort();
        auto e = std::move(events);
        events = {};
        if (e.closed) {
          e.closed();
        }
      }

      websocket::stream<Next, false> ws;
      net::steady_timer hard_close;
      std::shared_ptr<void> lease;
      beast::flat_buffer buffer;
      ws_events_t events;
      item_t current;
      bool writing {};
      bool ended {};
      bool done {};
    };
  }  // namespace

  void ws_link_t::send_text(std::string message, control_e kind, int latest) {
    if (closing) {
      return;
    }
    control.push(std::move(message), kind, latest);
    pump();
  }

  bool ws_link_t::send_video(shared_bytes_t packet, bool key) {
    if (closing) {
      return false;
    }
    if (key) {
      video.clear();
      video_bytes = 0;
    }
    video_bytes += packet->size();
    video.push_back({{}, std::move(packet), now_ms()});
    // 寫入卡住時最舊的畫面已經過期，留著只會讓佇列長到吃光記憶體；丟最舊的，客戶端看到缺口會再要關鍵幀
    bool dropped = false;
    while (video.size() > 1 && video_bytes > max_video_bytes) {
      video_bytes -= video.front().binary->size();
      video.pop_front();
      dropped = true;
    }
    pump();
    return dropped;
  }

  void ws_link_t::send_audio(shared_bytes_t packet) {
    if (closing) {
      return;
    }
    // §REVIEW-1223 R1-L7：放進來時也丟過期的，佇列的長度不必靠寫入有沒有在動
    const auto now = now_ms();
    drop_old_audio(now);
    audio.push_back({{}, std::move(packet), now});
    pump();
  }

  void ws_link_t::drop_old_audio(uint64_t now) {
    while (!audio.empty() && now - audio.front().queued > audio_limit_ms) {
      audio.pop_front();
    }
  }

  int64_t ws_link_t::video_backlog_ms(uint64_t now) const {
    if (video_in_flight) {
      return static_cast<int64_t>(now - *video_in_flight);
    }
    return video.empty() ? 0 : static_cast<int64_t>(now - video.front().queued);
  }

  void ws_link_t::set_video_window(int kbps, int rtt_ms) {
    const auto window = ws_video_window_bytes(kbps, rtt_ms);
    if (video_kbps == kbps && video_window == window) {
      return;
    }
    video_kbps = kbps;
    video_window = window;
    set_send_buffer(window);
  }

  std::optional<ws_link_t::item_t> ws_link_t::next_item(uint64_t now) {
    const auto take = [](std::deque<item_t> &q) {
      auto item = std::move(q.front());
      q.pop_front();
      return item;
    };
    if (!control.empty()) {
      return item_t {control.pop(), nullptr, now};
    }
    if (closing) {
      return std::nullopt;
    }
    drop_old_audio(now);
    if (!audio.empty()) {
      return take(audio);
    }
    if (!video.empty()) {
      video_in_flight = video.front().queued;
      video_bytes -= video.front().binary->size();
      return take(video);
    }
    return std::nullopt;
  }

  void ws_link_t::close() {
    if (closing) {
      return;
    }
    closing = true;
    audio.clear();
    video.clear();
    video_bytes = 0;
    begin_close();
  }

  void accept_websocket(plain_stream_t stream, ws_request_t request, std::shared_ptr<void> lease, std::function<void(std::shared_ptr<ws_link_t>)> ready) {
    std::make_shared<link_t<plain_stream_t>>(std::move(stream), std::move(lease))->accept(std::move(request), std::move(ready));
  }

  void accept_websocket(tls_stream_t stream, ws_request_t request, std::shared_ptr<void> lease, std::function<void(std::shared_ptr<ws_link_t>)> ready) {
    std::make_shared<link_t<tls_stream_t>>(std::move(stream), std::move(lease))->accept(std::move(request), std::move(ready));
  }
}  // namespace gw
