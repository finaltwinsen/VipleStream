// WebSocket 傳輸：讀的那邊結束時要整條收掉、寫入卡住時聲音不會一直堆。只用 127.0.0.1
#include "check.h"
#include "ws_transport.h"

#include <atomic>
#include <boost/asio.hpp>
#include <boost/beast/websocket.hpp>
#include <thread>

using namespace gw;
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using asio::ip::tcp;

namespace {
  /// 寫入永遠不會完成的連線：只看佇列
  struct stuck_link_t: ws_link_t {
    // clang-format off
    void start(ws_events_t) override {}
    void pump() override {}
    void begin_close() override {}
    void abort() override {}
    // clang-format on
    using ws_link_t::next_item;
  };

  shared_bytes_t packet(size_t size = 100) {
    return std::make_shared<shared_bytes_t::element_type>(size);
  }

  struct pair_t {
    asio::io_context io;
    tcp::acceptor acceptor {io, tcp::endpoint {asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    std::shared_ptr<ws_link_t> link;
    std::weak_ptr<void> lease;
    bool closed {};
    size_t received {};

    void run_until(const std::function<bool()> &done, int ms) {
      const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds {ms};
      while (!done() && std::chrono::steady_clock::now() < end) {
        io.run_for(std::chrono::milliseconds {10});
        io.restart();
      }
    }

    void open() {
      client.connect(acceptor.local_endpoint());
      auto server = acceptor.accept();
      ws_request_t req {http::verb::get, "/api/ws", 11};
      req.set(http::field::host, "localhost");
      req.set(http::field::connection, "Upgrade");
      req.set(http::field::upgrade, "websocket");
      req.set(http::field::sec_websocket_key, "dGhlIHNhbXBsZSBub25jZQ==");
      req.set(http::field::sec_websocket_version, "13");
      auto held = std::make_shared<int>(0);
      lease = held;
      accept_websocket(plain_stream_t {std::move(server)}, std::move(req), std::move(held), [this](std::shared_ptr<ws_link_t> l) {
        link = std::move(l);
        ws_events_t e;
        e.text = [this](std::string_view s) {
          received += s.size();
        };
        e.closed = [this] {
          closed = true;
        };
        link->start(std::move(e));
      });
      run_until([this] {
        return link != nullptr;
      }, 2000);
      std::string answer;
      asio::read_until(client, asio::dynamic_buffer(answer), "\r\n\r\n");
    }

    /// 瀏覽器那一端送的框一定要遮罩；金鑰全是 0 就等於原文
    void send_text(size_t size, bool all = true) {
      std::string f {static_cast<char>(0x81), static_cast<char>(0x80 | 127)};
      for (int i = 7; i >= 0; --i) {
        f += static_cast<char>(static_cast<uint64_t>(size) >> (8 * i));
      }
      f += std::string(4, '\0') + std::string(all ? size : 0, 'a');
      // 一次寫不完時要等對方讀，而對方跑在 run_until 裡：放到另一條執行緒，送完才回來
      std::atomic<bool> sent {false};
      std::thread writer {[&] {
        boost::system::error_code ec;
        asio::write(client, asio::buffer(f), ec);
        sent = true;
      }};
      run_until([&] {
        return sent.load();
      }, 5000);
      if (!sent) {
        link->close();  // 3 秒後硬關，寫入那邊會收到錯誤
        run_until([&] {
          return sent.load();
        }, 5000);
      }
      writer.join();
    }
  };
}  // namespace

int main() {
  {  // 寫入卡住：過期的聲音在放進來時就丟
    stuck_link_t link;
    auto first = packet();
    const std::weak_ptr<const void> old = first;
    link.send_audio(std::move(first));
    link.send_audio(packet());
    CHECK(!old.expired());
    std::this_thread::sleep_for(std::chrono::milliseconds {ws_link_t::audio_limit_ms + 60});
    link.send_audio(packet());
    CHECK(old.expired());
    CHECK(link.next_item(now_ms()).has_value() && !link.next_item(now_ms()).has_value());
  }
  {  // 寫入卡住：影像佇列有位元組上限，留下最新的，超過時要回報有丟畫面
    stuck_link_t link;
    constexpr size_t each = 256 * 1024;
    bool reported = false;
    for (int i = 0; i < 64; ++i) {
      const bool dropped = link.send_video(packet(each), false);
      if (i < 16) {
        CHECK(!dropped);
      } else {
        CHECK(dropped);
        reported = true;
      }
    }
    CHECK(reported);
    size_t total = 0;
    int count = 0;
    for (auto item = link.next_item(now_ms()); item; item = link.next_item(now_ms())) {
      total += item->binary->size();
      ++count;
    }
    CHECK(total <= ws_link_t::max_video_bytes);
    CHECK(total >= ws_link_t::max_video_bytes - each);
    CHECK(count > 0);
    // 關鍵幀清掉舊佇列是正常覆蓋，不算因上限掉畫面
    stuck_link_t keyed;
    for (int i = 0; i < 20; ++i) keyed.send_video(packet(each), false);
    CHECK(!keyed.send_video(packet(each), true));
    CHECK(!keyed.send_video(packet(each), false));
  }
  {  // 讀的那邊先結束、還有寫入沒完成：連線與名額照樣要還
    pair_t p;
    p.open();
    CHECK(p.link != nullptr);
    if (p.link) {
      for (int i = 0; i < 32; ++i) {
        p.link->send_video(packet(1024 * 1024), false);
      }
      p.run_until([] {
        return false;
      }, 200);
      CHECK(!p.closed);
      p.client.shutdown(tcp::socket::shutdown_send);
      p.run_until([&] {
        return p.closed;
      }, 2000);
      CHECK(p.closed);
      p.link.reset();
      p.run_until([&] {
        return p.lease.expired();
      }, 2000);
      CHECK(p.lease.expired());
    }
  }
  {  // 訊息的上限：剛好在上限內的收得到（文字太長只是不處理），更大的直接關
    pair_t p;
    p.open();
    if (p.link) {
      p.send_text(ws_link_t::max_message);
      p.send_text(ws_link_t::max_text);
      p.run_until([&] {
        return p.received != 0;
      }, 2000);
      CHECK(p.received == ws_link_t::max_text && !p.closed);
      p.send_text(ws_link_t::max_message + 1, false);
      p.run_until([&] {
        return p.client.available() >= 4;
      }, 2000);
      unsigned char f[4] {};
      if (p.client.available() >= 4) {
        asio::read(p.client, asio::buffer(f));
      }
      CHECK(f[0] == 0x88 && (f[2] << 8 | f[3]) == 1009);  // 關閉框，原因是訊息太大
      p.client.close();
      p.run_until([&] {
        return p.closed;
      }, 2000);
      CHECK(p.closed && p.received == ws_link_t::max_text);
    }
  }
  return report("ws");
}
