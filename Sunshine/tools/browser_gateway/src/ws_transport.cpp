/**
 * @file ws_transport.cpp
 */
#include "ws_transport.h"

#include <boost/asio.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#ifndef _WIN32
  #include <netinet/tcp.h>
  #include <sys/socket.h>
#endif

namespace gw {
  namespace {
    namespace net = boost::asio;
    namespace beast = boost::beast;
    namespace websocket = beast::websocket;

    constexpr size_t max_control_items = 256;

    template<class Next>
    class link_t final: public ws_link_t, public std::enable_shared_from_this<link_t<Next>> {
    public:
      link_t(Next stream, std::shared_ptr<void> connection_lease):
          ws {std::move(stream)},
          hard_close {ws.get_executor()},
          lease {std::move(connection_lease)} {
      }

      void accept(ws_request_t request, std::function<void(std::shared_ptr<ws_link_t>)> ready) {
        auto &tcp = beast::get_lowest_layer(ws);
        tcp.expires_never();  // 之後改由 WebSocket 自己的逾時管
        beast::error_code ec;
        tcp.socket().set_option(net::ip::tcp::no_delay {true}, ec);
        // 系統的送出緩衝太大時，塞住的資料藏在裡面看不到；太小又會限制來回時間長的線路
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

      void abort() override {
        beast::get_lowest_layer(ws).close();
      }

      void finished() {
        if (done) {
          return;
        }
        done = true;
        hard_close.cancel();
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

  void ws_link_t::send_text(std::string message) {
    if (closing || control.size() >= max_control_items) {
      return;  // 對方完全不收：影像與聲音自己會停，控制訊息也不能無限堆
    }
    control.push_back({std::move(message), nullptr, now_ms()});
    pump();
  }

  void ws_link_t::send_video(shared_bytes_t packet, bool key) {
    if (closing) {
      return;
    }
    if (key) {
      video.clear();
    }
    video.push_back({{}, std::move(packet), now_ms()});
    pump();
  }

  void ws_link_t::send_audio(shared_bytes_t packet) {
    if (closing) {
      return;
    }
    audio.push_back({{}, std::move(packet), now_ms()});
    pump();
  }

  int64_t ws_link_t::video_backlog_ms(uint64_t now) const {
    if (video_in_flight) {
      return static_cast<int64_t>(now - *video_in_flight);
    }
    return video.empty() ? 0 : static_cast<int64_t>(now - video.front().queued);
  }

  std::optional<ws_link_t::item_t> ws_link_t::next_item(uint64_t now) {
    const auto take = [](std::deque<item_t> &q) {
      auto item = std::move(q.front());
      q.pop_front();
      return item;
    };
    if (!control.empty()) {
      return take(control);
    }
    if (closing) {
      return std::nullopt;
    }
    while (!audio.empty() && now - audio.front().queued > audio_limit_ms) {
      audio.pop_front();
    }
    if (!audio.empty()) {
      return take(audio);
    }
    if (!video.empty()) {
      video_in_flight = video.front().queued;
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
    begin_close();
  }

  void accept_websocket(plain_stream_t stream, ws_request_t request, std::shared_ptr<void> lease, std::function<void(std::shared_ptr<ws_link_t>)> ready) {
    std::make_shared<link_t<plain_stream_t>>(std::move(stream), std::move(lease))->accept(std::move(request), std::move(ready));
  }

  void accept_websocket(tls_stream_t stream, ws_request_t request, std::shared_ptr<void> lease, std::function<void(std::shared_ptr<ws_link_t>)> ready) {
    std::make_shared<link_t<tls_stream_t>>(std::move(stream), std::move(lease))->accept(std::move(request), std::move(ready));
  }
}  // namespace gw
