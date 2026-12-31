/**
 * @file src/rtsp.cpp
 * @brief Definitions for RTSP streaming.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

extern "C" {
#include <moonlight-common-c/src/Limelight-internal.h>
#include <moonlight-common-c/src/Rtsp.h>
}

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>  // §VR-DUAL-TILES：std::abs
#include <format>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>  // §M01-D clear_for_client

// lib includes
#include <boost/asio.hpp>
#include <boost/bind.hpp>
#include <openssl/hmac.h>  // §Q-SESSION-TOKEN
#include <openssl/rand.h>  // §Q-SESSION-TOKEN

// local includes
#include "audio_remote_rate.h"
#include "browser_policy.h"
#include "busy_slot.h"  // §SHUTDOWN-BUSY
#include "config.h"
#include "exclusive_listener.h"
#include "fruc_srv_auto_off.h"  // §FRUC-SRV-FULL-RATE：開場幀率的算法
#include "globals.h"
#include "input.h"
#include "launch_origin.h"
#include "logging.h"
#include "network.h"
#include "nvenc/nvenc_rfi_range.h"  // §VR-RFI：vr_num_ref_frames（只依賴標準函式庫，各平台都能含入）
#include "nvhttp.h"
#include "process.h"  // §M.1.f — proc::proc.clear_owner_uuid() on session count drop to 0
#include "quic_cert_pin.h"  // §Q-SESSION-TOKEN v2：認出自己這條 TLS 連線的 QUIC 憑證
#include "rtsp.h"
#include "session_rules.h"
#include "src/utf_utils.h"
#include "stream.h"
#include "sync.h"
#include "utility.h"
#include "video.h"
#include "pyrowave_encode.h"
#include "vr/vr_orchestrator.h"
#include "vr/vr_session.h"
#include "vr/vr_shortcuts.h"
#ifdef _WIN32
  #include "platform/windows/palvr_bridge_win.h"
#endif

namespace asio = boost::asio;

using asio::ip::tcp;
using asio::ip::udp;

using namespace std::literals;

namespace rtsp_stream {
  void free_msg(PRTSP_MESSAGE msg) {
    freeMessage(msg);

    delete msg;
  }

#pragma pack(push, 1)

  struct encrypted_rtsp_header_t {
    // We set the MSB in encrypted RTSP messages to allow format-agnostic
    // parsing code to be able to tell encrypted from plaintext messages.
    static constexpr std::uint32_t ENCRYPTED_MESSAGE_TYPE_BIT = 0x80000000;

    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    std::uint32_t payload_length() {
      return util::endian::big<std::uint32_t>(typeAndLength) & ~ENCRYPTED_MESSAGE_TYPE_BIT;
    }

    bool is_encrypted() {
      return !!(util::endian::big<std::uint32_t>(typeAndLength) & ENCRYPTED_MESSAGE_TYPE_BIT);
    }

    // This field is the length of the payload + ENCRYPTED_MESSAGE_TYPE_BIT in big-endian
    std::uint32_t typeAndLength;

    // This field is the number used to initialize the bottom 4 bytes of the AES IV in big-endian
    std::uint32_t sequenceNumber;

    // This field is the AES GCM authentication tag
    std::uint8_t tag[16];
  };

#pragma pack(pop)

  class rtsp_server_t;

  using msg_t = util::safe_ptr<RTSP_MESSAGE, free_msg>;
  using cmd_func_t = std::function<void(rtsp_server_t *server, tcp::socket &, launch_session_t &, msg_t &&)>;

  void print_msg(PRTSP_MESSAGE msg);
  void cmd_not_found(tcp::socket &sock, launch_session_t &, msg_t &&req);
  void respond(tcp::socket &sock, launch_session_t &session, POPTION_ITEM options, int statuscode, const char *status_msg, int seqn, const std::string_view &payload);

  class socket_t: public std::enable_shared_from_this<socket_t> {
  public:
    socket_t(boost::asio::io_context &io_context, std::function<void(tcp::socket &sock, launch_session_t &, msg_t &&)> &&handle_data_fn):
        handle_data_fn {std::move(handle_data_fn)},
        sock {io_context} {
    }

    /**
     * @brief Queue an asynchronous read to begin the next message.
     */
    void read() {
      if (begin == msg_buf.data() + msg_buf.size() || (session->rtsp_cipher && begin + sizeof(encrypted_rtsp_header_t) >= msg_buf.data() + msg_buf.size())) {
        BOOST_LOG(error) << "RTSP: read(): Exceeded maximum rtsp packet size: "sv << msg_buf.size();

        respond(sock, *session, nullptr, 400, "BAD REQUEST", 0, {});

        boost::system::error_code ec;
        sock.close(ec);

        return;
      }

      if (session->rtsp_cipher) {
        // For encrypted RTSP, we will read the the entire header first
        boost::asio::async_read(sock, boost::asio::buffer(begin, sizeof(encrypted_rtsp_header_t)), boost::bind(&socket_t::handle_read_encrypted_header, shared_from_this(), boost::asio::placeholders::error, boost::asio::placeholders::bytes_transferred));
      } else {
        sock.async_read_some(
          boost::asio::buffer(begin, (std::size_t) (msg_buf.data() + msg_buf.size() - begin)),
          boost::bind(
            &socket_t::handle_read_plaintext,
            shared_from_this(),
            boost::asio::placeholders::error,
            boost::asio::placeholders::bytes_transferred
          )
        );
      }
    }

    /**
     * @brief Handle the initial read of the header of an encrypted message.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_read_encrypted_header(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_read_encrypted_header(): Handle read of size: "sv << bytes << " bytes"sv;

      auto sock_close = util::fail_guard([&socket]() {
        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Couldn't close tcp socket: "sv << util::error_message_utf8(ec);
        }
      });

      if (ec || bytes < sizeof(encrypted_rtsp_header_t)) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Couldn't read from tcp socket: "sv << util::error_message_utf8(ec);

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      auto header = (encrypted_rtsp_header_t *) socket->begin;
      if (!header->is_encrypted()) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Rejecting unencrypted RTSP message"sv;

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      auto payload_length = header->payload_length();

      // Check if we have enough space to read this message
      if (socket->begin + sizeof(*header) + payload_length >= socket->msg_buf.data() + socket->msg_buf.size()) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted_header(): Exceeded maximum rtsp packet size: "sv << socket->msg_buf.size();

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();

      // Read the remainder of the header and full encrypted payload
      boost::asio::async_read(socket->sock, boost::asio::buffer(socket->begin + bytes, payload_length), boost::bind(&socket_t::handle_read_encrypted_message, socket->shared_from_this(), boost::asio::placeholders::error, boost::asio::placeholders::bytes_transferred));
    }

    /**
     * @brief Handle the final read of the content of an encrypted message.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_read_encrypted_message(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_read_encrypted(): Handle read of size: "sv << bytes << " bytes"sv;

      auto sock_close = util::fail_guard([&socket]() {
        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_read_encrypted_message(): Couldn't close tcp socket: "sv << util::error_message_utf8(ec);
        }
      });

      auto header = (encrypted_rtsp_header_t *) socket->begin;
      auto payload_length = header->payload_length();
      auto seq = util::endian::big<std::uint32_t>(header->sequenceNumber);

      if (ec || bytes < payload_length) {
        BOOST_LOG(error) << "RTSP: handle_read_encrypted(): Couldn't read from tcp socket: "sv << util::error_message_utf8(ec);

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'RC' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 RTSP messages to be
      // received from each client before the IV repeats.
      crypto::aes_t iv(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'C';  // Client originated
      iv[11] = 'R';  // RTSP

      std::vector<uint8_t> plaintext;
      if (socket->session->rtsp_cipher->decrypt(std::string_view {(const char *) header->tag, sizeof(header->tag) + bytes}, plaintext, &iv)) {
        BOOST_LOG(error) << "Failed to verify RTSP message tag"sv;

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      msg_t req {new msg_t::element_type {}};
      if (auto status = parseRtspMessage(req.get(), (char *) plaintext.data(), (int) plaintext.size())) {
        BOOST_LOG(error) << "Malformed RTSP message: ["sv << status << ']';

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();

      print_msg(req.get());

      socket->handle_data(std::move(req));
    }

    /**
     * @brief Queue an asynchronous read of the payload portion of a plaintext message.
     */
    void read_plaintext_payload() {
      if (begin == msg_buf.data() + msg_buf.size()) {
        BOOST_LOG(error) << "RTSP: read_plaintext_payload(): Exceeded maximum rtsp packet size: "sv << msg_buf.size();

        respond(sock, *session, nullptr, 400, "BAD REQUEST", 0, {});

        boost::system::error_code ec;
        sock.close(ec);

        return;
      }

      sock.async_read_some(
        boost::asio::buffer(begin, (std::size_t) (msg_buf.data() + msg_buf.size() - begin)),
        boost::bind(
          &socket_t::handle_plaintext_payload,
          shared_from_this(),
          boost::asio::placeholders::error,
          boost::asio::placeholders::bytes_transferred
        )
      );
    }

    /**
     * @brief Handle the read of the payload portion of a plaintext message.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_plaintext_payload(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_plaintext_payload(): Handle read of size: "sv << bytes << " bytes"sv;

      auto sock_close = util::fail_guard([&socket]() {
        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_plaintext_payload(): Couldn't close tcp socket: "sv << util::error_message_utf8(ec);
        }
      });

      if (ec) {
        BOOST_LOG(error) << "RTSP: handle_plaintext_payload(): Couldn't read from tcp socket: "sv << util::error_message_utf8(ec);

        return;
      }

      auto end = socket->begin + bytes;
      msg_t req {new msg_t::element_type {}};
      if (auto status = parseRtspMessage(req.get(), socket->msg_buf.data(), (int) (end - socket->msg_buf.data()))) {
        BOOST_LOG(error) << "Malformed RTSP message: ["sv << status << ']';

        respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
        return;
      }

      sock_close.disable();

      auto fg = util::fail_guard([&socket]() {
        socket->read_plaintext_payload();
      });

      std::int64_t content_length = 0;
      for (auto option = req->options; option != nullptr; option = option->next) {
        if ("Content-length"sv == option->option) {
          BOOST_LOG(debug) << "Found Content-Length: "sv << option->content << " bytes"sv;

          // If content_length > bytes read, then we need to store current data read,
          // to be appended by the next read.
          std::string_view content {option->content ? option->content : ""};
          // §REVIEW-1213 U083#8：char 是有號的，≥0x80 的位元組直接丟進 std::isdigit 是未定義行為（CRT 用負值查表）
          auto begin_it = std::find_if(content.begin(), content.end(), [](char ch) {
            return ch >= '0' && ch <= '9';
          });
          auto begin_ptr = content.data() + std::distance(content.begin(), begin_it);

          // §REVIEW-1215 R021：原本直接窄化成 int，>INT_MAX 會變負值而提前通過長度檢查；先用 int64 檢查範圍
          // （util::from_chars 溢位會回 0，這裡直接用 std::from_chars 才分得出壞值）
          std::int64_t parsed_length = 0;
          const auto [length_ptr, length_ec] = std::from_chars(begin_ptr, content.data() + content.size(), parsed_length);
          bool trailing_ok = true;
          for (auto p = length_ptr; p != content.data() + content.size(); ++p) {
            if (*p != ' ' && *p != '\t') {
              trailing_ok = false;
              break;
            }
          }
          if (length_ec != std::errc {} || !trailing_ok || parsed_length < 0 ||
              parsed_length > (std::int64_t) socket->msg_buf.size()) {
            BOOST_LOG(warning) << "RTSP: invalid Content-length: "sv << content;
            fg.disable();
            respond(socket->sock, *socket->session, nullptr, 400, "BAD REQUEST", 0, {});
            boost::system::error_code close_ec;
            socket->sock.close(close_ec);
            return;
          }
          content_length = parsed_length;
          break;
        }
      }

      if (end - socket->crlf >= content_length) {
        if (end - socket->crlf > content_length) {
          BOOST_LOG(warning) << "(end - socket->crlf) > content_length -- "sv << (std::size_t) (end - socket->crlf) << " > "sv << content_length;
        }

        fg.disable();
        print_msg(req.get());

        socket->handle_data(std::move(req));
      }

      socket->begin = end;
    }

    /**
     * @brief Handle the read of the header portion of a plaintext message.
     * @param socket The socket the message was received on.
     * @param ec The error code of the read operation.
     * @param bytes The number of bytes read.
     */
    static void handle_read_plaintext(std::shared_ptr<socket_t> &socket, const boost::system::error_code &ec, std::size_t bytes) {
      BOOST_LOG(debug) << "handle_read_plaintext(): Handle read of size: "sv << bytes << " bytes"sv;

      if (ec) {
        BOOST_LOG(error) << "RTSP: handle_read_plaintext(): Couldn't read from tcp socket: "sv << util::error_message_utf8(ec);

        boost::system::error_code ec;
        socket->sock.close(ec);

        if (ec) {
          BOOST_LOG(error) << "RTSP: handle_read_plaintext(): Couldn't close tcp socket: "sv << util::error_message_utf8(ec);
        }

        return;
      }

      auto fg = util::fail_guard([&socket]() {
        socket->read();
      });

      auto search_start = (socket->begin - socket->msg_buf.data() >= 3) ? socket->begin - 3 : socket->msg_buf.data();
      auto end = socket->begin + bytes;


      constexpr auto needle = "\r\n\r\n"sv;

      auto it = std::search(search_start, end, std::begin(needle), std::end(needle));
      if (it == end) {
        socket->begin = end;

        return;
      }

      // Emulate read completion for payload data
      socket->begin = it + needle.size();
      socket->crlf = socket->begin;
      auto buf_size = (std::size_t) (end - socket->begin);

      fg.disable();
      handle_plaintext_payload(socket, ec, buf_size);
    }

    void handle_data(msg_t &&req) {
      handle_data_fn(sock, *session, std::move(req));
    }

    std::function<void(tcp::socket &sock, launch_session_t &, msg_t &&)> handle_data_fn;

    tcp::socket sock;

    std::array<char, 2048> msg_buf;

    char *crlf;
    char *begin = msg_buf.data();

    std::shared_ptr<launch_session_t> session;
  };

  class rtsp_server_t {
  public:
    ~rtsp_server_t() {
      clear();
    }

    template<class Stop>
    int bind(net::af_e af, std::uint16_t port, const Stop &stopping, boost::system::error_code &ec) {
      af = net::get_effective_address_family(af);
      auto bind_addr_str = net::get_bind_address(af);
      const auto bind_addr = boost::asio::ip::make_address(bind_addr_str, ec);
      if (ec) {
        BOOST_LOG(error) << "Invalid bind address: "sv << bind_addr_str << " - " << util::error_message_utf8(ec);
        return -1;
      }

      net::bind_listener(acceptor, tcp::endpoint(bind_addr, port), stopping, ec);
      if (ec) {
        return -1;
      }

      acceptor.listen(4096, ec);
      if (ec) {
        return -1;
      }

      queue_accept();

      return 0;
    }

    // 排下一個連入連線（bind、處理完一個連線、接受失敗後重試共用）
    void queue_accept() {
      next_socket = std::make_shared<socket_t>(io_context, [this](tcp::socket &sock, launch_session_t &session, msg_t &&msg) {
        handle_msg(sock, session, std::move(msg));
      });
      acceptor.async_accept(next_socket->sock, [this](const auto &ec) {
        handle_accept(ec);
      });
    }

    void handle_msg(tcp::socket &sock, launch_session_t &session, msg_t &&req) {
      if (!req) {
        boost::system::error_code ec;
        sock.shutdown(boost::asio::socket_base::shutdown_type::shutdown_both, ec);
        return;
      }
      // §RTSP-TYPE：message 是 request／response 共用的 union，只有 TYPE_REQUEST 的訊息才能讀 request 的欄位
      // （client 送來的一定是請求；回應格式的訊息一律當成找不到的命令）
      if (req->type != TYPE_REQUEST || !req->message.request.command) {
        cmd_not_found(sock, session, std::move(req));
        boost::system::error_code ec;
        sock.shutdown(boost::asio::socket_base::shutdown_type::shutdown_both, ec);
        return;
      }
      auto func = _map_cmd_cb.find(req->message.request.command);
      if (func != std::end(_map_cmd_cb)) {
        const busy_slot::scope_t busy {busy_slot::rtsp, func->first.data()};  // §SHUTDOWN-BUSY（LD-018）：鍵是 map() 傳進來的字串常值
        func->second(this, sock, session, std::move(req));
      } else {
        cmd_not_found(sock, session, std::move(req));
      }

      boost::system::error_code ec;
      sock.shutdown(boost::asio::socket_base::shutdown_type::shutdown_both, ec);
    }

    void handle_accept(const boost::system::error_code &ec) {
      if (ec == boost::asio::error::operation_aborted) {
        return;  // stop() 關掉 acceptor，收尾由 stop() 做
      }
      if (ec) {
        // §REVIEW-1204 U083#3：原本任何錯誤都切斷全部串流、也不再接受新連線。Linux 的檔案描述元用完時（未配對的裝置就能做到）
        // accept 會一直立刻失敗，隔一下再試；已經在串流的場次不受影響。
        BOOST_LOG(error) << "Couldn't accept an incoming RTSP connection, retrying: "sv << util::error_message_utf8(ec);
        accept_retry_timer.expires_after(500ms);
        accept_retry_timer.async_wait([this](const boost::system::error_code &retry_ec) {
          if (!retry_ec) {
            queue_accept();
          }
        });
        return;
      }

      auto socket = std::move(next_socket);
      // 先排下一個連線再處理這一個：下面任何一步丟例外，也不會讓這個埠從此不再接受連線（§REVIEW-1204）
      queue_accept();

      // VipleStream: Wait up to 5 seconds for pending session (relay tunnel may arrive slightly early)
      assign_session(std::move(socket), std::chrono::steady_clock::now() + 5s);
    }

    /**
     * @brief 把連進來的連線配給等待中的串流場次；還沒有場次就過一下再看，最多到 deadline。
     *
     * §REVIEW-1204：原本在這條（唯一的）執行緒上同步等 5 秒，沒配對的裝置一直開連線，真正的 client 就要排在後面、握不了手。
     * 改用計時器輪詢；等待的連線互不影響。
     */
    void assign_session(std::shared_ptr<socket_t> socket, std::chrono::steady_clock::time_point deadline) {
      // 先 peek：MinGW 的 wait_for(0) 也會睡滿一個計時週期（約 16 ms），等待的連線一多就會把這條執行緒睡死
      std::shared_ptr<launch_session_t> launch_session;
      if (launch_event.peek()) {
        launch_session = launch_event.view(0s);
      }
      if (!launch_session && std::chrono::steady_clock::now() < deadline) {
        auto retry = std::make_shared<boost::asio::steady_timer>(io_context, 20ms);
        retry->async_wait([this, socket = std::move(socket), deadline, retry](const boost::system::error_code &ec) mutable {
          if (!ec) {
            assign_session(std::move(socket), deadline);
          }
        });
        return;
      }

      // §REVIEW-1213 M2：重用快取的 launch 原本沒有任何限制（任何來源、次數、時間都行）。這條路只給 relay 隧道用
      // （隧道的 RTSP 連線一律從本機 loopback 進來；host 的 sunshine.log 歷來沒有出現過區網直連走到重用），
      // 所以限定：快取那一筆當初是配給 loopback 連線、這一條也是 loopback、在 ping_timeout 內、最多 kMaxTunnelReuse 次。
      boost::system::error_code addr_ec;
      const auto remote = socket->sock.remote_endpoint(addr_ec);
      const bool from_loopback = !addr_ec && net::normalize_address(remote.address()).is_loopback();

      // 等待中的場次只給開場的那一端（規則與例外見 launch_origin.h）
      if (launch_session && !origin_accepted(*launch_session, addr_ec ? asio::ip::address {} : remote.address())) {
        boost::system::error_code close_ec;
        socket->sock.close(close_ec);
        return;
      }

      if (launch_session) {
        // Associate the current RTSP session with this socket and start reading
        BOOST_LOG(info) << "RTSP session assigned to incoming connection";
        socket->session = launch_session;
        if (last_session.lock() != launch_session) {
          last_session = launch_session;  // Cache for tunnel reconnects
          last_session_loopback = from_loopback;
          last_session_assigned_at = std::chrono::steady_clock::now();
          last_session_reuses = 0;
        }
        socket->read();
      } else if (auto cached = last_session.lock();
                 cached && from_loopback && last_session_loopback &&
                 std::chrono::steady_clock::now() - last_session_assigned_at < std::max<std::chrono::milliseconds>(config::stream.ping_timeout, 10s) &&
                 last_session_reuses < kMaxTunnelReuse) {  // §S.5a weak_ptr::lock()
        // VipleStream: Relay tunnel splits RTSP into multiple TCP connections.
        // After the first /launch session is consumed, subsequent SETUP requests
        // arrive as new TCP accepts. Reuse the cached session for these.
        ++last_session_reuses;
        BOOST_LOG(info) << "RTSP session reused from tunnel (no new launch event, reuse #" << last_session_reuses << ')';
        socket->session = cached;
        socket->read();
      } else {
        if (last_session.lock()) {
          BOOST_LOG(warning) << "[VIPLE-RTSP-REUSE] refused to reuse the cached launch (loopback=" << from_loopback
                             << " cached_loopback=" << last_session_loopback << " reuses=" << last_session_reuses << ')';
        }
        // 掃描埠或反覆重試的來源會讓這一行洗版：10 秒最多一行，附上這之間略過幾次
        const auto refused_now = std::chrono::steady_clock::now();
        if (refused_log_at == std::chrono::steady_clock::time_point {} || refused_now - refused_log_at >= 10s) {
          BOOST_LOG(info) << "No pending session for incoming RTSP connection (closed)"
                          << (refused_suppressed ? " (+" + std::to_string(refused_suppressed) + " since the previous line)" : std::string {});
          refused_log_at = refused_now;
          refused_suppressed = 0;
        } else {
          ++refused_suppressed;
        }

        // If there is no session pending, close the connection immediately
        boost::system::error_code ec;
        socket->sock.close(ec);
      }
    }

    /**
     * @brief 這一條連線是不是開場的那一端連來的；不是就記一行（同一筆開場只記第一次與之後 10 秒最多一次）。
     */
    bool origin_accepted(const launch_session_t &launch_session, const asio::ip::address &remote) {
      boost::system::error_code parse_ec;
      const auto endpoint = [](asio::ip::address address) {
        address = net::normalize_address(address);
        const bool lan = net::from_address(address.to_string()) != net::WAN;
        return launch_origin::endpoint_t {std::move(address), lan};
      };
      // 解析不了（空字串）就是 0.0.0.0，check() 當成沒記到
      const auto opener = endpoint(asio::ip::make_address(launch_session.opener_address, parse_ec));
      const auto peer = endpoint(remote);
      const auto verdict = launch_origin::check(opener, peer, launch_session.rtsp_cipher.has_value());
      if (verdict == launch_origin::verdict_e::same || verdict == launch_origin::verdict_e::local) {
        return true;
      }

      const auto now = std::chrono::steady_clock::now();
      if (origin_logged_id != launch_session.id || now - origin_logged_at >= 10s) {
        origin_logged_id = launch_session.id;
        origin_logged_at = now;
        const auto kind = [](const launch_origin::endpoint_t &e) {
          return std::format("{}/{}", e.address.is_loopback() ? "loopback" : e.lan ? "lan" : "wan", e.address.is_v4() ? "v4" : "v6");
        };
        const auto what = std::format("from a different address than the /launch (rule={} launch={} rtsp={} encrypted={})",
                                      launch_origin::name(verdict), kind(opener), kind(peer), launch_session.rtsp_cipher.has_value());
        if (launch_origin::accepted(verdict)) {
          BOOST_LOG(info) << "[VIPLE-RTSP-ORIGIN] accepted a connection "sv << what;
        } else {
          BOOST_LOG(warning) << "[VIPLE-RTSP-ORIGIN] refused a connection "sv << what;
        }
      }
      return launch_origin::accepted(verdict);
    }

    void map(const std::string_view &type, cmd_func_t cb) {
      _map_cmd_cb.emplace(type, std::move(cb));
    }

    // §REVIEW-1215 R021：重新設定 pending launch 的逾時計時器（只在 RTSP io_context 執行緒上呼叫）
    void arm_raised_timer(std::uint32_t raised_id) {
      // Arm the timer to expire this launch session if the client times out
      raised_timer.expires_after(config::stream.ping_timeout);
      // §REVIEW-1213 M16（同類）：已到期、排在佇列裡的舊逾時不會被 expires_after 取消；只作廢自己那一筆（比對 id）
      raised_timer.async_wait([this, raised_id](const boost::system::error_code &ec) {
        if (!ec) {
          if (auto cur = launch_event.view(0s); !cur || cur->id != raised_id) {
            return;
          }
          auto discarded = launch_event.pop(0s);
          if (discarded) {
            BOOST_LOG(debug) << "Event timeout: "sv << discarded->unique_id;
            // §REVIEW-1111：逾時作廢的 launch 也要從「上一筆」的快取拿掉。原本只 pop 事件，之後進來的 RTSP 連線等不到
            // 新的 launch 就退回用這份快取（舊的金鑰與 ping payload），可以再 ANNOUNCE 開出一條 session。
            last_session.reset();
          }
        }
      });
    }

    // §REVIEW-1215 R021：以下三個函式由 nvhttp／stream 執行緒呼叫，launch_event、raised_timer、last_session
    // 都只由 RTSP io_context 執行緒讀寫；一律 post 進去，避免 weak_ptr 與 timer 跨執行緒競爭。
    void raise_on_rtsp_thread(std::shared_ptr<launch_session_t> launch_session) {
      // If a launch event is still pending, don't overwrite it.
      //
      // §M01-D A3 2026-09-23：例外——pending 的與新的來自同一個 client
      // （TLS 憑證 UUID 兩邊都非空且相等）時改為替換。情境：client 在
      // /resume 之後、ENet 連上之前被強制關閉，10 s 內重開；照上游「不
      // 覆蓋」規則，新 /resume 帶的 rikey 與 ping payload 會被丟掉，RTSP
      // 拿到的是舊 launch → rtspenc 解密失敗或 Initial Ping Timeout。
      // client 用的一定是最後一次 /resume 的 rikey，所以以新的為準。
      // uuid 為空（relay HTTP 路徑）或兩邊不同時維持原規則。
      if (auto pending = launch_event.view(0s)) {
        const bool same_client = launch_session &&
                                 !launch_session->client_cert_uuid.empty() &&
                                 pending->client_cert_uuid == launch_session->client_cert_uuid;
        if (!same_client) {
          return;
        }

        BOOST_LOG(info) << "[VIPLE-MULTI] §M01-D replaced stale pending launch of same client (old id="sv
                        << pending->id << " new id="sv << launch_session->id << ')';

        // 舊 launch 可能已被 handle_accept 指派給半途的 RTSP 連線並快取成
        // tunnel 重用對象；清掉，之後的 RTSP 連線一律拿新的 launch。
        last_session.reset();
      }

      // Raise the new launch session to prepare for the RTSP handshake
      // （§M01-D：raise 直接覆寫 pending，等同 pop 舊的再 raise 新的，
      // 但中間不留 handle_accept 看得到「沒有 pending」的空窗。下面的
      // expires_after 會取消舊 launch 的逾時 wait，重新計時。）
      const std::uint32_t raised_id = launch_session ? launch_session->id : 0u;  // §REVIEW-1213 M16
      launch_event.raise(std::move(launch_session));
      arm_raised_timer(raised_id);
    }

    /**
     * @brief Launch a new streaming session.
     * @note If the client does not begin streaming within the ping_timeout,
     *       the session will be discarded.
     * @param launch_session Streaming session information.
     */
    void session_raise(std::shared_ptr<launch_session_t> launch_session) {
      asio::post(io_context, [this, launch_session = std::move(launch_session)]() mutable {
        raise_on_rtsp_thread(std::move(launch_session));
      });
    }

    void drop_pending_launch_on_rtsp_thread() {
      raised_timer.cancel();
      if (auto discarded = launch_event.pop(0s)) {
        BOOST_LOG(info) << "[VIPLE-MULTI] dropped a pending launch that was never picked up (id="sv << discarded->id << ')';
      }
      last_session.reset();
    }

    /**
     * @brief §REVIEW-1111：丟掉還沒被控制通道取走的 launch（/cancel、takeover、強制斷線時呼叫）。
     *
     * 原本這些路徑只收已經建立的 session，待取的 launch 還留著；接著來的新 launch 若不是同一張憑證
     * （relay 的 HTTP 路徑沒有憑證、或另一台裝置 takeover），session_raise 會因為「還有一筆待取」直接丟掉新的，
     * /launch 卻已經回 200——client 拿新的 rikey 來握 RTSP，host 手上還是舊的那一筆。
     */
    void drop_pending_launch() {
      asio::post(io_context, [this] {
        drop_pending_launch_on_rtsp_thread();
      });
    }

    void session_clear_on_rtsp_thread(uint32_t launch_session_id) {
      // We currently only support a single pending RTSP session,
      // so the ID should always match the one for that session.
      auto launch_session = launch_event.view(0s);
      bool has_newer_pending = false;
      bool cleared = false;
      if (launch_session) {
        if (launch_session->id != launch_session_id) {
          BOOST_LOG(error) << "Attempted to clear unexpected session: "sv << launch_session_id << " vs "sv << launch_session->id;
          has_newer_pending = true;
        } else {
          raised_timer.cancel();
          // §REVIEW-1213 M16：原本用沒有逾時的 pop()。view 之後同一筆可能已被逾時處理常式或 drop_pending_launch() 取走，
          // 這時 pop() 會在共用的控制執行緒上永久等下去（所有場次的控制輸入停住，下一個 /launch 還會被它吃掉）。
          // 改成不等；取到的不是這一筆（剛好換成新的 launch）就放回去。
          if (auto popped = launch_event.pop(0s); popped && popped->id != launch_session_id) {
            const auto popped_id = popped->id;
            BOOST_LOG(warning) << "[VIPLE-RTSP] session_clear raced with a new launch (id="sv << popped_id << "), putting it back"sv;
            launch_event.raise(std::move(popped));
            // §REVIEW-1215 R021：放回新的 launch 時要重新啟用逾時計時器，否則它永遠不會逾時
            arm_raised_timer(popped_id);
            has_newer_pending = true;
          } else if (popped) {
            cleared = true;
          }
        }
      }
      // §REVIEW-1215 R021：只有沒有新的 pending launch 或確實清掉相符的那筆時才重置快取，避免誤清新場次
      if (!has_newer_pending || cleared) {
        last_session.reset();  // VipleStream: clear cached tunnel session
      }
    }

    /**
     * @brief Clear state for the oldest launch session.
     * @param launch_session_id The ID of the session to clear.
     */
    void session_clear(uint32_t launch_session_id) {
      asio::post(io_context, [this, launch_session_id] {
        session_clear_on_rtsp_thread(launch_session_id);
      });
    }

    /**
     * @brief Get the number of active sessions.
     * @return Count of active sessions.
     */
    int session_count() {
      auto lg = _session_slots.lock();
      return (int) _session_slots->size();
    }

    safe::event_t<std::shared_ptr<launch_session_t>> launch_event;
    std::weak_ptr<launch_session_t> last_session;  // §S.5a VipleStream: weak ref — session lifetime tied to connection
    // §REVIEW-1213 M2：重用快取 launch 的限制（只在 RTSP 的 io_context 執行緒上讀寫）
    static constexpr int kMaxTunnelReuse = 16;
    bool last_session_loopback = false;
    std::chrono::steady_clock::time_point last_session_assigned_at {};
    int last_session_reuses = 0;
    std::chrono::steady_clock::time_point refused_log_at {};  // 「No pending session」那一行的限流（只有 RTSP 的 io 執行緒碰）
    std::uint64_t refused_suppressed = 0;
    std::uint32_t origin_logged_id = 0;  // 「[VIPLE-RTSP-ORIGIN]」那一行的限流（同上，只有 RTSP 的 io 執行緒碰）
    std::chrono::steady_clock::time_point origin_logged_at {};

    // 「全部結束」（terminate_sessions）每次加一。cmd_announce 處理到一半（launch 已被 RTSP 連線取走、場次還沒放進
    // 清單）時 clear(true) 與 drop_pending_launch 都看不到它；cmd_announce 進來時記下這個值，放進清單後再比一次。
    std::atomic<std::uint64_t> terminate_epoch {0};

    /**
     * @brief Clear launch sessions.
     * @param all If true, clear all sessions. Otherwise, only clear timed out and stopped sessions.
     * @examples
     * clear(false);
     * @examples_end
     */
    void clear(bool all = true) {
      auto lg = _session_slots.lock();

      for (auto i = _session_slots->begin(); i != _session_slots->end();) {
        auto &slot = *(*i);
        // 先留下停止要求、再讀狀態（順序不可反）：slot 可能還在 session::start 裡（cmd_announce 已 insert、
        // 還沒標成 RUNNING）。這時 stop 沒有作用，join 會碰到還沒建立的執行緒（丟 std::system_error）或等到
        // 10 秒看門狗把整個行程結束。只標記：start 標成 RUNNING 後自己停，下一輪例行清理收掉。
        if (all) {
          stream::session::request_stop(slot);
        }
        const auto st = stream::session::state(slot);
        const auto action = session_rules::clear_action(all, st == stream::session::state_e::STOPPED, st == stream::session::state_e::STOPPING);
        if (action == session_rules::clear_action_e::stop_and_join) {
          stream::session::stop(slot);
          stream::session::join(slot);

          i = _session_slots->erase(i);
        } else {
          if (action == session_rules::clear_action_e::mark_only) {
            BOOST_LOG(info) << "[VIPLE-SESSION-STOP] a session was still starting when asked to stop; it will stop once it is up"sv;
          }
          i++;
        }
      }
      // §M.1.f race-condition — see remove() note.  Defensive auto-clear
      // reverted; clear() runs during normal stream-setup cleanup of stale
      // sessions and would wipe just-set owner_uuid.
    }

    /**
     * @brief §M01-D A1：終止同一 client（TLS 憑證 UUID）殘留的 stream session。
     *
     * 做法照 clear(true)（/cancel、takeover 用的同一條持鎖 stop → join →
     * erase 路徑），只挑 uuid 相符的 slot。先把所有相符的 slot 標記
     * superseded 並 stop（讓它們並行收尾），第二輪再逐一 join → erase。
     *
     * 還沒 start 的 slot（state 仍是 STOPPED：cmd_announce 已 insert、
     * session::start 還在跑）不能 join——videoThread 可能還是預設建構、
     * 不可 join 的 std::thread，join 會丟 std::system_error。這種只標記
     * superseded、記 log，不 stop 也不 join（交給既有的 ping timeout）。
     *
     * @return 被終止（已 join、移出清單）的 session 數。
     */
    int clear_for_client(const std::string &uuid, const char *via, bool include_unknown = false) {
      if (uuid.empty()) {
        return 0;
      }

      auto lg = _session_slots.lock();
      const auto active_before = _session_slots->size();

      std::vector<std::shared_ptr<stream::session_t>> stopped;
      for (const auto &slot_p : *_session_slots) {
        auto &slot = *slot_p;
        const auto &slot_uuid = stream::session::client_cert_uuid(slot);
        if (slot_uuid != uuid && !(include_unknown && slot_uuid.empty())) {
          continue;
        }

        // 先標記、再讀狀態（順序不可反，理由同 clear()）：先讀再標的話，start() 可以在兩者之間標成 RUNNING 並
        // 讀到「沒被取代」，這一場就照樣跑到 ping 逾時。標記也要在 stop 之前：join 拆除 QUIC 閘門時要看得到（A2）。
        stream::session::mark_superseded(slot);
        if (stream::session::state(slot) == stream::session::state_e::STOPPED) {
          BOOST_LOG(info) << "[VIPLE-MULTI] §M01-D stale session of uuid="sv << uuid
                          << " has not started yet — marked superseded, not joined (before "sv
                          << via << ')';
          continue;
        }

        stream::session::stop(slot);
        stopped.push_back(slot_p);
      }

      for (const auto &slot_p : stopped) {
        stream::session::join(*slot_p);
        _session_slots->erase(slot_p);
      }

      if (!stopped.empty()) {
        BOOST_LOG(info) << "[VIPLE-MULTI] §M01-D superseded "sv << stopped.size()
                        << " stale session(s) of uuid="sv << uuid
                        << " before "sv << via
                        << " (active before="sv << active_before << ')';
      }

      // 最後一個參考在這裡釋放：若殭屍是最後一條 session，session_t 解構
      // 會同步觸發 end_broadcast（QUIC listener 停止並釋放舊 cnx）。放在
      // log 之後，讓 log 順序是 superseded → Listener stopped。
      const int count = (int) stopped.size();
      stopped.clear();
      return count;
    }

    /**
     * @brief Removes the provided session from the set of sessions.
     * @param session The session to remove.
     */
    void remove(const std::shared_ptr<stream::session_t> &session) {
      auto lg = _session_slots.lock();
      _session_slots->erase(session);
      // §M.1.f race-condition note (2026-05-14):
      // Earlier patch added `proc::proc.clear_owner_uuid()` here when slots
      // dropped to 0, intending to cover client-crash / WiFi-drop paths
      // where /cancel cannot be sent.  But evidence (host log 14:02:47
      // launch → 14:02:50 release owner → 14:02:50 RTSP sessions actually
      // insert) showed `clear()` and `remove()` both fire transiently
      // during normal stream-setup teardown of stale prior sessions,
      // wiping the *new* owner_uuid that was just set by /launch.
      // Reverted; rely on client-side `shouldNotifyServerCancel` (always
      // send /cancel on graceful exit) + existing proc.terminate() /
      // proc.detach() in /cancel + /launch?takeover=1 handlers for normal
      // cleanup.  Abnormal-disconnect coverage TBD via a timeout-based
      // mechanism.
    }

    /**
     * @brief Inserts the provided session into the set of sessions.
     * @param session The session to insert.
     */
    void insert(const std::shared_ptr<stream::session_t> &session) {
      auto lg = _session_slots.lock();
      _session_slots->emplace(session);
      BOOST_LOG(info) << "New streaming session started [active sessions: "sv << _session_slots->size() << ']';
    }

    /**
     * @brief Runs an iteration of the RTSP server loop
     */
    void iterate() {
      // If we have a session, we will return to the server loop every
      // 500ms to allow session cleanup to happen.
      if (session_count() > 0) {
        io_context.run_one_for(500ms);
      } else {
        io_context.run_one();
      }
    }

    /**
     * @brief Stop the RTSP server.
     */
    void stop() {
      acceptor.close();
      io_context.stop();
      clear();
    }

  private:
    std::unordered_map<std::string_view, cmd_func_t> _map_cmd_cb;

    sync_util::sync_t<std::set<std::shared_ptr<stream::session_t>>> _session_slots;

    boost::asio::io_context io_context;
    tcp::acceptor acceptor {io_context};
    boost::asio::steady_timer raised_timer {io_context};
    boost::asio::steady_timer accept_retry_timer {io_context};  // §REVIEW-1204 U083#3：接受連線失敗後的重試

    std::shared_ptr<socket_t> next_socket;
  };

  rtsp_server_t server {};

  void launch_session_raise(std::shared_ptr<launch_session_t> launch_session) {
    server.session_raise(std::move(launch_session));
  }

  void launch_session_clear(uint32_t launch_session_id) {
    server.session_clear(launch_session_id);
  }

  int session_count() {
    // Ensure session_count is up-to-date
    server.clear(false);

    return server.session_count();
  }

  void terminate_sessions() {
    server.terminate_epoch.fetch_add(1);  // 先加再清：見 terminate_epoch 的說明
    server.clear(true);
    server.drop_pending_launch();
  }

  int terminate_sessions_for_client(const std::string &uuid, const char *via, bool include_unknown) {
    return server.clear_for_client(uuid, via, include_unknown);
  }

  int send(tcp::socket &sock, const std::string_view &sv) {
    std::size_t bytes_send = 0;

    while (bytes_send != sv.size()) {
      boost::system::error_code ec;
      bytes_send += sock.send(boost::asio::buffer(sv.substr(bytes_send)), 0, ec);

      if (ec) {
        BOOST_LOG(error) << "RTSP: Couldn't send data over tcp socket: "sv << util::error_message_utf8(ec);
        return -1;
      }
    }

    return 0;
  }

  void respond(tcp::socket &sock, launch_session_t &session, msg_t &resp) {
    auto payload = std::make_pair(resp->payload, resp->payloadLength);

    // Restore response message for proper destruction
    auto lg = util::fail_guard([&]() {
      resp->payload = payload.first;
      resp->payloadLength = payload.second;
    });

    resp->payload = nullptr;
    resp->payloadLength = 0;

    // §REVIEW-1215 SV-R021：serializeRtspMessage 失敗（配置失敗）回 NULL 且不寫長度；原本拿未初始化的長度
    // 組 log、配置緩衝與 memcpy。初始化成 0，失敗就記一行後不送。
    int serialized_len = 0;
    util::c_ptr<char> raw_resp {serializeRtspMessage(resp.get(), &serialized_len)};
    if (!raw_resp) {
      BOOST_LOG(error) << "RTSP: Couldn't serialize the response message"sv;
      return;
    }
    BOOST_LOG(debug)
      << "---Begin Response---"sv << std::endl
      << std::string_view {raw_resp.get(), (std::size_t) serialized_len} << std::endl
      << std::string_view {payload.first, (std::size_t) payload.second} << std::endl
      << "---End Response---"sv << std::endl;

    // Encrypt the RTSP message if encryption is enabled
    if (session.rtsp_cipher) {
      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'RH' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 RTSP messages to be
      // sent to each client before the IV repeats.
      crypto::aes_t iv(12);
      session.rtsp_iv_counter++;
      std::copy_n((uint8_t *) &session.rtsp_iv_counter, sizeof(session.rtsp_iv_counter), std::begin(iv));
      iv[10] = 'H';  // Host originated
      iv[11] = 'R';  // RTSP

      // Allocate the message with an empty header and reserved space for the payload
      auto payload_length = serialized_len + payload.second;
      std::vector<uint8_t> message(sizeof(encrypted_rtsp_header_t) + payload_length);


      // Copy the complete plaintext into the message
      std::memcpy(message.data() + sizeof(encrypted_rtsp_header_t), raw_resp.get(), serialized_len);
      if (payload.second > 0) std::memcpy(message.data() + sizeof(encrypted_rtsp_header_t) + serialized_len, payload.first, payload.second);

      // Initialize the message header
      auto header = (encrypted_rtsp_header_t *) message.data();
      header->typeAndLength = util::endian::big<std::uint32_t>(encrypted_rtsp_header_t::ENCRYPTED_MESSAGE_TYPE_BIT + payload_length);
      header->sequenceNumber = util::endian::big<std::uint32_t>(session.rtsp_iv_counter);

      // Encrypt the RTSP message in place
      session.rtsp_cipher->encrypt(std::string_view {(const char *) header->payload(), (std::size_t) payload_length}, header->tag, &iv);

      // Send the full encrypted message
      send(sock, std::string_view {(char *) message.data(), message.size()});
    } else {
      std::string_view tmp_resp {raw_resp.get(), (size_t) serialized_len};

      // Send the plaintext RTSP message header
      if (send(sock, tmp_resp)) {
        return;
      }

      // Send the plaintext RTSP message payload (if present)
      send(sock, std::string_view {payload.first, (std::size_t) payload.second});
    }
  }

  void respond(tcp::socket &sock, launch_session_t &session, POPTION_ITEM options, int statuscode, const char *status_msg, int seqn, const std::string_view &payload) {
    msg_t resp {new msg_t::element_type};
    createRtspResponse(resp.get(), nullptr, 0, const_cast<char *>("RTSP/1.0"), statuscode, const_cast<char *>(status_msg), seqn, options, const_cast<char *>(payload.data()), (int) payload.size());

    respond(sock, session, resp);
  }

  void cmd_not_found(tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    respond(sock, session, nullptr, 404, "NOT FOUND", req->sequenceNumber, {});
  }

  void cmd_option(rtsp_server_t *server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

#ifdef VIPLE_MPQUIC
  /**
   * @brief §Q-SESSION-TOKEN（R020）：這場 QUIC 連線要出示的證明＝HMAC-SHA256(rikey, 標籤 ‖ nonce)。
   *        client 端（moonlight-common-c QuicSessionProof.h）用同一把 rikey 算同一個值。
   */
  static std::optional<quic_session_proof::proof_t> compute_quic_session_proof(const crypto::aes_t &rikey,
                                                                                const quic_session_proof::nonce_t &nonce,
                                                                                const quic_session_proof::cert_sha256_t *cert_sha256 = nullptr) {
    const auto msg = cert_sha256 ? quic_session_proof::hmac_input_v2(nonce, *cert_sha256)
                                 : quic_session_proof::hmac_input(nonce);
    quic_session_proof::proof_t out {};
    unsigned int len = 0;
    if (HMAC(EVP_sha256(), rikey.data(), (int) rikey.size(), msg.data(), msg.size(), out.data(), &len) == nullptr || len != out.size()) {
      return std::nullopt;
    }
    return out;
  }
#endif

  void cmd_describe(rtsp_server_t *server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    std::stringstream ss;

    // Tell the client about our supported features
    ss << "a=x-ss-general.featureFlags:" << (uint32_t) platf::get_capabilities() << std::endl;

    // cmd_setup 不看 Session 標頭，音訊、影像與控制的 SETUP 可以同時送；舊 client 忽略這一行，照原本順序送。
    ss << "a=x-ss-general.setupWithoutSession:1" << std::endl;

    // §ML-PAIR：多連線可以中途換位址（vr_multilink_hotadd）。client 看到才會把第二條配到主機的另一個位址，
    // 連不到時退得回來；沒有這一行就照原本的配法。
    if (config::vr.multilink_hotadd) {
      ss << "a=x-viple-multilink-rebind:1" << std::endl;
    }

    // Always request new control stream encryption if the client supports it
    uint32_t encryption_flags_supported = SS_ENC_CONTROL_V2 | SS_ENC_AUDIO;
    uint32_t encryption_flags_requested = SS_ENC_CONTROL_V2;

    // Determine the encryption desired for this remote endpoint
    auto encryption_mode = net::encryption_mode_for_address(sock.remote_endpoint().address());
    if (encryption_mode != config::ENCRYPTION_MODE_NEVER) {
      // Advertise support for video encryption if it's not disabled
      encryption_flags_supported |= SS_ENC_VIDEO;

      // If it's mandatory, also request it to enable use if the client
      // didn't explicitly opt in, but it otherwise has support.
      if (encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
        encryption_flags_requested |= SS_ENC_VIDEO | SS_ENC_AUDIO;
      }
    }

    // Report supported and required encryption flags
    ss << "a=x-ss-general.encryptionSupported:" << encryption_flags_supported << std::endl;
    ss << "a=x-ss-general.encryptionRequested:" << encryption_flags_requested << std::endl;

#ifdef VIPLE_MPQUIC
    // §Q-SESSION-TOKEN（R020）：MP-QUIC 有開就發一個新的 nonce，同時當「這台 server 會驗 QUIC 場次證明」的宣告。
    // 舊 client 不認得這一行、照舊；新 client 在 ANNOUNCE 回 x-viple-quic-proof:1 才會被要求證明。
    // 看設定而不是 g_listener：第一個場次的 DESCRIBE 時 broadcast（連同 listener）還沒啟動
    session.quic_proof_nonce.reset();
    session.quic_proof_cert_sha256.reset();
    if (config::stream.mpquic_enabled) {
      quic_session_proof::nonce_t nonce;
      if (RAND_bytes(nonce.data(), (int) nonce.size()) == 1) {
        session.quic_proof_nonce = nonce;
        ss << "a="sv << quic_session_proof::kSdpAttr << ':' << quic_session_proof::nonce_sdp_value(nonce) << std::endl;
        // §Q-SESSION-TOKEN v2：宣告可以把這台 server 的 QUIC 葉憑證指紋納入證明（舊 client 只找 kSdpAttr，不會誤認）
        const auto certHex = quic_server::quic_cert_sha256_hex(config::nvhttp.cert);
        quic_session_proof::cert_sha256_t cert {};
        if (quic_session_proof::parse_cert_sha256_hex(certHex, cert)) {
          session.quic_proof_cert_sha256 = cert;
          ss << "a="sv << quic_session_proof::kSdpAttrV2 << ":1"sv << std::endl;
        }
      } else {
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: RAND_bytes failed - not offering a session proof"sv;
      }
    }
#endif

    if (video::last_encoder_probe_supported_ref_frames_invalidation) {
      ss << "a=x-nv-video[0].refPicInvalidation:1"sv << std::endl;
    }

    if (video::active_hevc_mode != 1) {
      ss << "sprop-parameter-sets=AAAAAU"sv << std::endl;
    }

    if (video::active_av1_mode != 1) {
      ss << "a=rtpmap:98 AV1/90000"sv << std::endl;
    }

    if (pyrowave::is_available()) {
      ss << "a=rtpmap:100 PYROWAVE/90000"sv << std::endl;
    }

    if (!session.surround_params.empty()) {
      // If we have our own surround parameters, advertise them twice first
      ss << "a=fmtp:97 surround-params="sv << session.surround_params << std::endl;
      ss << "a=fmtp:97 surround-params="sv << session.surround_params << std::endl;
    }

    for (int x = 0; x < audio::MAX_STREAM_CONFIG; ++x) {
      auto &stream_config = audio::stream_configs[x];
      std::uint8_t mapping[platf::speaker::MAX_SPEAKERS];

      auto mapping_p = stream_config.mapping;

      /**
       * GFE advertises incorrect mapping for normal quality configurations,
       * as a result, Moonlight rotates all channels from index '3' to the right
       * To work around this, rotate channels to the left from index '3'
       */
      if (x == audio::SURROUND51 || x == audio::SURROUND71) {
        std::copy_n(mapping_p, stream_config.channelCount, mapping);
        // §REVIEW-1103：終點原本是 audio::MAX_STREAM_CONFIG（設定組數＝6，不是聲道數），5.1 剛好
        // 對上，7.1 只轉了 [3,6)；client（RtspConnection.c）對整段 [3, channelCount) 右轉回來，
        // 7.1 一般音質有三個聲道會送到錯的喇叭。改用實際聲道數。
        std::rotate(mapping + 3, mapping + 4, mapping + stream_config.channelCount);

        mapping_p = mapping;
      }

      ss << "a=fmtp:97 surround-params="sv << stream_config.channelCount << stream_config.streams << stream_config.coupledStreams;

      std::for_each_n(mapping_p, stream_config.channelCount, [&ss](std::uint8_t digit) {
        ss << (char) (digit + '0');
      });

      ss << std::endl;
    }

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, ss.str());
  }

  void cmd_setup(rtsp_server_t *server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM options[4] {};

    auto &seqn = options[0];
    auto &session_option = options[1];
    auto &port_option = options[2];
    auto &payload_option = options[3];

    seqn.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    seqn.content = const_cast<char *>(seqn_str.c_str());

    std::string_view target {req->message.request.target ? req->message.request.target : ""};
    auto eq_pos = target.find('=');
    if (eq_pos == std::string_view::npos || eq_pos + 1 >= target.size()) {
      cmd_not_found(sock, session, std::move(req));
      return;
    }
    auto slash_pos = target.find('/', eq_pos + 1);
    std::string_view type = (slash_pos == std::string_view::npos) ? target.substr(eq_pos + 1) : target.substr(eq_pos + 1, slash_pos - (eq_pos + 1));




    std::uint16_t port;
    if (type == "audio"sv) {
      port = net::map_port(stream::AUDIO_STREAM_PORT);
    } else if (type == "video"sv) {
      port = net::map_port(stream::VIDEO_STREAM_PORT);
    } else if (type == "control"sv) {
      port = net::map_port(stream::CONTROL_PORT);
    } else {
      cmd_not_found(sock, session, std::move(req));

      return;
    }

    seqn.next = &session_option;

    session_option.option = const_cast<char *>("Session");
    session_option.content = const_cast<char *>("DEADBEEFCAFE;timeout = 90");

    session_option.next = &port_option;

    // Moonlight merely requires 'server_port=<port>'
    auto port_value = std::format("server_port={}", static_cast<int>(port));

    port_option.option = const_cast<char *>("Transport");
    port_option.content = port_value.data();

    // Send identifiers that will be echoed in the other connections
    auto connect_data = std::to_string(session.control_connect_data);
    if (type == "control"sv) {
      payload_option.option = const_cast<char *>("X-SS-Connect-Data");
      payload_option.content = connect_data.data();
    } else {
      payload_option.option = const_cast<char *>("X-SS-Ping-Payload");
      payload_option.content = session.av_ping_payload.data();
    }

    port_option.next = &payload_option;

    respond(sock, session, &seqn, 200, "OK", req->sequenceNumber, {});
  }

  void cmd_announce(rtsp_server_t *server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    const auto terminate_epoch_at_entry = server->terminate_epoch.load();
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    std::string_view payload {req->payload, (size_t) req->payloadLength};

    std::vector<std::string_view> lines;

    auto whitespace = [](char ch) {
      return ch == '\n' || ch == '\r';
    };

    {
      auto pos = payload.data();
      auto begin = pos;
      auto payload_end = payload.data() + payload.size();
      while (pos != payload_end) {
        if (whitespace(*pos++)) {
          lines.emplace_back(begin, pos - begin - 1);

          while (pos != payload_end && whitespace(*pos)) {
            ++pos;
          }
          begin = pos;
        }
      }
      // VipleStream: §S.4a if the payload doesn't end with a newline (common
      // when the SDP is built without a trailing CRLF) the final attribute
      // would otherwise be silently dropped — e.g. `a=x-nv-video[0].maxFPS:60`
      // would never reach `args` and the session would fall back to defaults.
      if (begin != payload_end) {
        lines.emplace_back(begin, payload_end - begin);
      }
    }

    std::string_view client;
    std::unordered_map<std::string_view, std::string_view> args;

    for (auto line : lines) {
      auto type = line.substr(0, 2);
      if (type == "s="sv) {
        client = line.substr(2);
      } else if (type == "a=") {
        // VipleStream: §S.4b a malformed `a=` line without ':' would otherwise
        // make `pos = npos`, and the downstream `val[val.size() - 1]` access on
        // a possibly-empty string_view is UB. Skip such lines instead of
        // letting a single bad attribute drop the RTSP session.
        auto pos = line.find(':');
        if (pos == std::string_view::npos) {
          continue;
        }

        auto name = line.substr(2, pos - 2);
        auto val = line.substr(pos + 1);

        if (!val.empty() && val[val.size() - 1] == ' ') {
          val = val.substr(0, val.size() - 1);
        }
        args.emplace(name, val);
      }
    }

    // Initialize any omitted parameters to defaults
    args.try_emplace("x-nv-video[0].encoderCscMode"sv, "0"sv);
    args.try_emplace("x-nv-vqos[0].bitStreamFormat"sv, "0"sv);
    args.try_emplace("x-nv-video[0].dynamicRangeMode"sv, "0"sv);
    args.try_emplace("x-nv-aqos.packetDuration"sv, "5"sv);
    args.try_emplace("x-nv-general.useReliableUdp"sv, "1"sv);
    args.try_emplace("x-nv-vqos[0].fec.minRequiredFecPackets"sv, "0"sv);
    args.try_emplace("x-nv-general.featureFlags"sv, "135"sv);
    args.try_emplace("x-ml-general.featureFlags"sv, "0"sv);
    args.try_emplace("x-nv-vqos[0].qosTrafficType"sv, "5"sv);
    args.try_emplace("x-nv-aqos.qosTrafficType"sv, "4"sv);
    args.try_emplace("x-ml-video.configuredBitrateKbps"sv, "0"sv);
    args.try_emplace("x-ml-video.autoAdjustBitrate"sv, "1"sv);
    args.try_emplace("x-ml-video.tunnelMaxBitrateKbps"sv, "0"sv);  // §RELAY-WS-RATE
    args.try_emplace("x-ss-general.encryptionEnabled"sv, "0"sv);
    args.try_emplace("x-ss-video[0].chromaSamplingType"sv, "0"sv);
    args.try_emplace("x-ss-video[0].intraRefresh"sv, "0"sv);
    args.try_emplace("x-nv-video[0].clientRefreshRateX100"sv, "0"sv);
    // §AUDIO-FEC-DELAY：client 宣告會等延後送的同位包；沒帶＝0（照舊立刻送）
    args.try_emplace("x-viple-audio-fec-delay"sv, "0"sv);

    stream::config_t config;

    std::int64_t configuredBitrateKbps;
    std::int64_t tunnelMaxBitrateKbps;
    config.audio.flags[audio::config_t::HOST_AUDIO] = session.host_audio;
    try {
      config.audio.channels = (int) util::from_view(args.at("x-nv-audio.surround.numChannels"sv));
      config.audio.mask = (int) util::from_view(args.at("x-nv-audio.surround.channelMask"sv));
      config.audio.packetDuration = (int) util::from_view(args.at("x-nv-aqos.packetDuration"sv));

      config.audio.flags[audio::config_t::HIGH_QUALITY] =
        util::from_view(args.at("x-nv-audio.surround.AudioQuality"sv));

      config.controlProtocolType = (int) util::from_view(args.at("x-nv-general.useReliableUdp"sv));
      config.packetsize = (int) util::from_view(args.at("x-nv-video[0].packetSize"sv));
      config.minRequiredFecPackets = (int) util::from_view(args.at("x-nv-vqos[0].fec.minRequiredFecPackets"sv));
      config.mlFeatureFlags = (int) util::from_view(args.at("x-ml-general.featureFlags"sv));
      config.audioQosType = (int) util::from_view(args.at("x-nv-aqos.qosTrafficType"sv));
      config.videoQosType = (int) util::from_view(args.at("x-nv-vqos[0].qosTrafficType"sv));
      config.encryptionFlagsEnabled = (uint32_t) util::from_view(args.at("x-ss-general.encryptionEnabled"sv));

      // Legacy clients use nvFeatureFlags to indicate support for audio encryption
      if (util::from_view(args.at("x-nv-general.featureFlags"sv)) & 0x20) {
        config.encryptionFlagsEnabled |= SS_ENC_AUDIO;
      }

      config.monitor.height = (int) util::from_view(args.at("x-nv-video[0].clientViewportHt"sv));
      config.monitor.width = (int) util::from_view(args.at("x-nv-video[0].clientViewportWd"sv));
      config.monitor.framerate = (int) util::from_view(args.at("x-nv-video[0].maxFPS"sv));
      config.monitor.framerateX100 = (int) util::from_view(args.at("x-nv-video[0].clientRefreshRateX100"sv));
      config.monitor.bitrate = (int) util::from_view(args.at("x-nv-vqos[0].bw.maximumBitrateKbps"sv));
      config.monitor.slicesPerFrame = (int) util::from_view(args.at("x-nv-video[0].videoEncoderSlicesPerFrame"sv));
      config.monitor.numRefFrames = (int) util::from_view(args.at("x-nv-video[0].maxNumReferenceFrames"sv));
      config.monitor.encoderCscMode = (int) util::from_view(args.at("x-nv-video[0].encoderCscMode"sv));
      config.monitor.videoFormat = (int) util::from_view(args.at("x-nv-vqos[0].bitStreamFormat"sv));
      config.monitor.dynamicRange = (int) util::from_view(args.at("x-nv-video[0].dynamicRangeMode"sv));
      config.monitor.chromaSamplingType = (int) util::from_view(args.at("x-ss-video[0].chromaSamplingType"sv));
      config.monitor.enableIntraRefresh = (int) util::from_view(args.at("x-ss-video[0].intraRefresh"sv));
      config.monitor.packetSize = config.packetsize;

      // §AUDIO-FEC-DELAY：舊 client 沒有這一行，維持 0＝同位包立刻送
      config.audioFecDelay = util::from_view(args.at("x-viple-audio-fec-delay"sv)) != 0;

      configuredBitrateKbps = util::from_view(args.at("x-ml-video.configuredBitrateKbps"sv));
      config.autoAdjustBitrate = util::from_view(args.at("x-ml-video.autoAdjustBitrate"sv)) != 0;
      tunnelMaxBitrateKbps = util::from_view(args.at("x-ml-video.tunnelMaxBitrateKbps"sv));
    } catch (std::out_of_range &) {
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    // §REVIEW-1111：這幾個值直接進影像／音訊執行緒的除法與配置，client 給什麼就是什麼。packetSize＝16 會讓
    // 「每包可放的位元組數」變 0（% 0），−16 讓分塊大小變 0，太大讓速率控制的每毫秒封包數變 0（0/0）——整數除以零
    // 不是 C++ 例外，整個服務直接結束。一般 client 用 1024～1392；這裡只擋掉不可能正常運作的值。
    // 同一批：碼率（kbps，之後會乘 1000 放進 int）、更新率、解析度也是 client 給什麼就是什麼。超出合理範圍的拒絕，
    // 每幀 slice 數與參考幀數夾在編碼器可接受的範圍（avcodec 路徑把 slice 數直接當成執行緒數）。
    config.monitor.slicesPerFrame = std::clamp(config.monitor.slicesPerFrame, 1, 16);
    config.monitor.numRefFrames = std::clamp(config.monitor.numRefFrames, 0, 16);
    if (config.monitor.bitrate < 1 || config.monitor.bitrate > 2000000 ||
        config.monitor.framerate < 1 || config.monitor.framerate > 1000 ||
        config.monitor.framerateX100 < 0 || config.monitor.framerateX100 > 100000 ||
        config.monitor.width < 16 || config.monitor.width > 16384 ||
        config.monitor.height < 16 || config.monitor.height > 16384) {
      BOOST_LOG(warning) << "RTSP ANNOUNCE rejected: "sv << config.monitor.width << 'x' << config.monitor.height << '@' << config.monitor.framerate
                         << " (x100="sv << config.monitor.framerateX100 << ") bitrate="sv << config.monitor.bitrate << " kbps"sv;
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }
    // clientRefreshRateX100 是給 59.94 配 60 這種更新率用的精確擷取節拍。和 maxFPS 差超過 1% 就不採用、照 maxFPS：
    // 已發佈的舊 Android client 送的是面板更新率（60 fps 配 45 Hz 會只擷取 45 張，開補幀時 60 fps 配 120 Hz）。
    if (const int accepted = session_rules::accepted_refresh_rate_x100(config.monitor.framerate, config.monitor.framerateX100);
        accepted != config.monitor.framerateX100) {
      BOOST_LOG(info) << "[VIPLE-RTSP] ignoring clientRefreshRateX100="sv << config.monitor.framerateX100
                      << " (more than 1% away from maxFPS "sv << config.monitor.framerate << "); capturing at maxFPS"sv;
      config.monitor.framerateX100 = accepted;
    }
    if (config.packetsize < 128 || config.packetsize > 4096 ||
        config.minRequiredFecPackets < 0 || config.minRequiredFecPackets > 255 ||
        // §REVIEW-1205 U083#5：聲道數只有 2／6／8 三種（stream_configs 與 surround-params 都只認這三種）。其他值原本
        // 直接進下面的音訊碼率換算（int 乘法，很大的值會溢位）與音訊設定
        (config.audio.channels != 2 && config.audio.channels != 6 && config.audio.channels != 8) ||
        // §REVIEW-1204 U093#1：只收 Opus 支援的幀長；其他值編碼器會拒絕，音訊執行緒結束、所有串流的聲音一起重建
        (config.audio.packetDuration != 5 && config.audio.packetDuration != 10 && config.audio.packetDuration != 20 &&
         config.audio.packetDuration != 40 && config.audio.packetDuration != 60)) {
      BOOST_LOG(warning) << "RTSP ANNOUNCE rejected: packetSize="sv << config.packetsize << " minRequiredFecPackets="sv
                         << config.minRequiredFecPackets << " audio packetDuration="sv << config.audio.packetDuration
                         << " channels="sv << config.audio.channels;
      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    // VipleStream §H.4 — record the negotiated client viewport so that any
    // resolution mismatch ("client asked for 1920x1200 but host displays
    // 1920x1080") shows up in the host log without having to attach a
    // debugger.  Encoder-side configured size is logged separately in video.cpp.
    BOOST_LOG(info) << "[VIPLE-RES] RTSP client viewport: " << config.monitor.width
                    << "x" << config.monitor.height
                    << " @ " << config.monitor.framerate << " fps";

    // When using stereo audio, the audio quality is (strangely) indicated by whether the Host field
    // in the RTSP message matches a local interface's IP address. Fortunately, Moonlight always sends
    // 0.0.0.0 when it wants low quality, so it is easy to check without enumerating interfaces.
    if (config.audio.channels == 2) {
      for (auto option = req->options; option != nullptr; option = option->next) {
        if ("Host"sv == option->option) {
          std::string_view content {option->content ? option->content : ""};
          BOOST_LOG(debug) << "Found Host: "sv << content;
          config.audio.flags[audio::config_t::HIGH_QUALITY] = (content.find("0.0.0.0"sv) == std::string::npos);
        }
      }
    } else if (session.surround_params.length() > 3) {
      // Channels
      std::uint8_t c = session.surround_params[0] - '0';
      // Streams
      std::uint8_t n = session.surround_params[1] - '0';
      // Coupled streams
      std::uint8_t m = session.surround_params[2] - '0';
      auto valid = false;
      // §REVIEW-1103：opus multistream 還要求 coupled ≤ streams 且 streams ≥ 1；例如 n=1 m=5 會讓 encoder 建立失敗
      if ((c == 6 || c == 8) && c == config.audio.channels && n + m == c && n >= 1 && m <= n &&
          session.surround_params.length() == c + 3) {
        config.audio.customStreamParams.channelCount = c;
        config.audio.customStreamParams.streams = n;
        config.audio.customStreamParams.coupledStreams = m;
        valid = true;
        for (std::uint8_t i = 0; i < c; i++) {
          config.audio.customStreamParams.mapping[i] = session.surround_params[i + 3] - '0';
          if (config.audio.customStreamParams.mapping[i] >= c) {
            valid = false;
            break;
          }
        }
      }
      config.audio.flags[audio::config_t::CUSTOM_SURROUND_PARAMS] = valid;
    }
    if (session.continuous_audio) {
      BOOST_LOG(info) << "Client requested continuous audio"sv;
      config.audio.flags[audio::config_t::CONTINUOUS_AUDIO] = true;
    }

    // If the client sent a configured bitrate, we will choose the actual bitrate ourselves
    // by using FEC percentage and audio quality settings. If the calculated bitrate ends up
    // too low, we'll allow it to exceed the limits rather than reducing the encoding bitrate
    // down to nearly nothing.
    if (configuredBitrateKbps) {
      BOOST_LOG(debug) << "Client configured bitrate is "sv << configuredBitrateKbps << " Kbps"sv;

      // Adjust the bitrate to account for audio traffic bandwidth usage (capped at 20% reduction).
      // The bitrate per channel is 256 Kbps for high quality mode and 96 Kbps for normal quality.
      auto audioBitrateAdjustment = (config.audio.flags[audio::config_t::HIGH_QUALITY] ? 256 : 96) * config.audio.channels;
      // 外地場次的高品質立體聲實際只用 256 kbps（audio_remote_rate.h）：照實際的量扣，判斷與聲音編碼那邊用同一組函式。
      // 位址取不到（client 剛好斷線）就當成區網，照原本的量扣
      if (config.audio.flags[audio::config_t::HIGH_QUALITY] && config.audio.channels == 2) {
        boost::system::error_code peer_ec;
        const auto peer = sock.remote_endpoint(peer_ec);
        const bool peer_far = !peer_ec && stream::peer_address_is_far(peer.address().to_string());
        audioBitrateAdjustment = audio_remote_rate::bitrate(true, audioBitrateAdjustment * 1000, peer_far) / 1000;
      }
      const auto video_share = [&](std::int64_t kbps) {
        // If the FEC percentage isn't too high, adjust the configured bitrate to ensure video
        // traffic doesn't exceed the user's selected bitrate when the FEC shards are included.
        if (config::stream.fec_percentage <= 80) {
          kbps /= 100.f / (100 - config::stream.fec_percentage);
        }
        kbps -= std::min((std::int64_t) audioBitrateAdjustment, kbps / 5);

        // Reduce it by another 500Kbps to account for A/V packet overhead and control data
        // traffic (capped at 10% reduction).
        kbps -= std::min((std::int64_t) 500, kbps / 10);
        // §REVIEW-1204 U083#1：上面檢查過的上下限在這裡又被 client 給的值覆寫，再夾一次
        return (int) std::clamp<std::int64_t>(kbps, 1, 2000000);
      };

      config.monitor.bitrate = video_share(configuredBitrateKbps);
      BOOST_LOG(debug) << "Final adjusted video encoding bitrate is "sv << config.monitor.bitrate << " Kbps"sv;

      // §RELAY-WS-RATE：client 到 relay 的那一段走 WebSocket。configuredBitrateKbps 是起跑值（舊 host 只認得它、當成上限），
      // tunnelMaxBitrateKbps 才是使用者要的碼率：從起跑值開始，之後由 stream.cpp 照實測往上調
      if (tunnelMaxBitrateKbps > 0) {
        config.clientRelayWs = true;
        config.relayStartKbps = config.monitor.bitrate;
        config.monitor.bitrate = std::max(config.monitor.bitrate, video_share(tunnelMaxBitrateKbps));
      }
    }

    BOOST_LOG(info) << "[VIPLE-DIAG] RTSP ANNOUNCE: client requested videoFormat=" << config.monitor.videoFormat
                     << " (0=H264 1=HEVC 2=AV1) active_hevc_mode=" << video::active_hevc_mode
                     << " active_av1_mode=" << video::active_av1_mode;

    if (config.monitor.videoFormat == 1 && video::active_hevc_mode == 1) {
      BOOST_LOG(warning) << "HEVC is disabled, yet the client requested HEVC"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (config.monitor.videoFormat == 2 && video::active_av1_mode == 1) {
      BOOST_LOG(warning) << "AV1 is disabled, yet the client requested AV1"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    if (config.monitor.videoFormat == 3 && !pyrowave::is_available()) {
      BOOST_LOG(warning) << "PyroWave is unavailable, yet the client requested PyroWave"sv;

      respond(sock, session, &option, 400, "BAD REQUEST", req->sequenceNumber, {});
      return;
    }

    // Check that any required encryption is enabled
    auto encryption_mode = net::encryption_mode_for_address(sock.remote_endpoint().address());
    if (encryption_mode == config::ENCRYPTION_MODE_MANDATORY &&
        (config.encryptionFlagsEnabled & (SS_ENC_VIDEO | SS_ENC_AUDIO)) != (SS_ENC_VIDEO | SS_ENC_AUDIO)) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      respond(sock, session, &option, 403, "Forbidden", req->sequenceNumber, {});
      return;
    }

#ifdef _WIN32
    bool palvr_direct = false;
#endif
    // §FLAT-FRUC-SRV：/launch 協商過 server 協力補幀（只有平面場次會成立，VR 那邊會把它清掉）
    config.monitor.flatFrucSrv = session.flat_fruc_srv ? 1 : 0;
    config.monitor.flatFrucTriple = session.flat_fruc_srv && session.flat_fruc_triple;
    config.monitor.flatFrucOpenFps = session.flat_fruc_srv ? fruc_srv_auto::session_fps(config.monitor.framerate, config.monitor.framerateX100) : 0;
    // §LINUX-VDISP：這份設定是 client 的串流場次（不是編碼器探測），Linux 可為它建虛擬螢幕
    config.monitor.streamCapture = true;
    config.monitor.clientCursor = session.client_cursor;  // §CLIENT-CURSOR：協商結果帶進擷取設定（Linux KWin 虛擬螢幕據此開 metadata 串流 B）
    // VipleStream 2.0 §VR：/launch 協商過 VR 的 session 在這裡套上 VR encode profile。
    // 放在 intraRefresh 等 SDP 參數解析之後、session::alloc 之前。recovery=intra 時強制
    // enableIntraRefresh=1，不依賴 client SDP 的 x-ss-video[0].intraRefresh
    // （docs/vr_architecture.md 附錄 A 第 1 項；SdpGenerator.c 不改）。
    if (session.vr) {
      const auto &neg = *session.vr;
      config.monitor.vrProfile = 1;
      config.monitor.vrIntraRefreshFrames = neg.ir_frames;
      if (neg.recovery_intra) {
        config.monitor.enableIntraRefresh = 1;
      }

      if (neg.pcvr) {
        // M1b S1-10（§C.8）：pcvr 以協商值為準——擷取來源換成 display_vr_t，SDR 4:2:0（§VR-10BIT：client 要求、
        // codec 是 HEVC、而且 VR 探測通過時用 10-bit，否則 8-bit）、
        // 打包尺寸、協商 Hz、4 slices。client 在 SDP 帶的值不同時以協商值覆寫並記一行。
        const auto override_field = [&](const char *field, int &value, int negotiated) {
          if (value != negotiated) {
            BOOST_LOG(info) << "[VIPLE-VR-SESSION] rtsp override field=" << field << " client=" << value << " negotiated=" << negotiated;
            value = negotiated;
          }
        };
        config.monitor.captureSource = 1;
        config.monitor.vrClip = neg.bench;  // §VR-NETBENCH
        config.monitor.vrDualEye = neg.dual_eye;
        config.monitor.vrEncodeOffload = neg.encode_offload;
#ifdef _WIN32
        // §VR-WIN-RUNTIME：/launch 協商時決定的（vr/vr_win_runtime_policy.h），這裡只照做：captureSource 維持 1、display 換成 CUDA 那一份
        config.monitor.vrWinRuntime = neg.win_runtime;
        // §PALVR-DIRECT：捷徑標了 direct 的這一場改走 palvr。網路測試（vrClip）維持 captureSource=1。
        // §VR-WIN-RUNTIME 的場次協商時已經排除 direct 捷徑，這裡再擋一次
        if (!neg.bench && !neg.win_runtime) {
          const std::string palvr_app = ::vr::orchestrator::session_steam_app_id();
          if (!palvr_app.empty() && ::vr::shortcuts::direct_for(config::vr.shortcuts, palvr_app)) {
            config.monitor.captureSource = 2;
            palvr_direct = true;
            if (!::vr::palvr::start()) {
              BOOST_LOG(error) << "[VIPLE-PALVR] bridge did not start; direct submit stays black until the pipe is up"sv;
            }
            ::vr::palvr::layout_t lay;
            const auto &p = neg.params;
            const auto mag = [](int v) {
              return v < 0 ? -v : v;
            };
            bool fov_ok = false;
            for (int e = 0; e < 2; ++e) {
              lay.fov_tan[e][0] = -static_cast<float>(mag(p.fov[e * 4 + 0])) / 10000.0f;
              lay.fov_tan[e][1] = static_cast<float>(mag(p.fov[e * 4 + 1])) / 10000.0f;
              lay.fov_tan[e][2] = static_cast<float>(mag(p.fov[e * 4 + 2])) / 10000.0f;
              lay.fov_tan[e][3] = -static_cast<float>(mag(p.fov[e * 4 + 3])) / 10000.0f;
              if (p.fov[e * 4 + 1] != 0 || p.fov[e * 4 + 2] != 0) {
                fov_ok = true;
              }
            }
            lay.ipd_m = static_cast<float>(p.ipd) / 100000.0f;
            lay.eye_to_head_x[0] = static_cast<float>(p.eye_to_head[0]) / 100000.0f;
            lay.eye_to_head_x[1] = static_cast<float>(p.eye_to_head[7]) / 100000.0f;
            lay.fov_valid = fov_ok;
            {
              // §PALVR-EYE-AUTO：把 client 要求的每眼串流尺寸交給 palvr（palvr_cfg.txt 的 desktop_eye_server=1 才拿來挑
              // 遊戲桌面模式＝每眼渲染解析度）。不套 SteamVR 路徑的 render_scale_pct：帕魯的每眼渲染受限於桌面模式，
              // 由 palvr 自己決定要不要超取樣
              if (p.eye_width > 0 && p.eye_width <= 8190 && p.eye_height > 0 && p.eye_height <= 8190) {
                lay.render_eye_w = static_cast<uint16_t>(p.eye_width);
                lay.render_eye_h = static_cast<uint16_t>(p.eye_height);
              }
              BOOST_LOG(info) << "[VIPLE-PALVR] client eye request "sv << p.eye_width << "x"sv << p.eye_height;
            }
            ::vr::palvr::set_layout(lay);
            ::vr::palvr::arm_session();
            BOOST_LOG(info) << "[VIPLE-PALVR] direct submit app="sv << palvr_app << " captureSource=2"sv;
          }
        }
#endif
        // §VR-WIN-RUNTIME：CUDA 那份編碼器只出 8-bit（HEVC，或 §VR-WIN-AV1 的 AV1；AV1 本來就不走這裡的 10-bit），不協商 10-bit
        const bool vr_10bit = config.monitor.dynamicRange != 0 && neg.video_format() == 1 && video::hevc_10bit_supported() && !neg.win_runtime;
        override_field("dynamicRange", config.monitor.dynamicRange, vr_10bit ? 1 : 0);
        if (vr_10bit) {
          BOOST_LOG(info) << "[VIPLE-VR-SESSION] 10-bit HEVC (Main10, SDR) requested by the client";
        }
        override_field("chromaSamplingType", config.monitor.chromaSamplingType, 0);
        override_field("width", config.monitor.width, neg.packed_width());
        override_field("height", config.monitor.height, neg.packed_height());
        const int sdp_framerate = config.monitor.framerate;
        override_field("framerate", config.monitor.framerate, neg.params.hz);
        if (config.monitor.framerate != sdp_framerate) {
          // §REVIEW-1215 R021：幀率改採協商值後，原本依 SDP maxFPS 驗過的 framerateX100 會讓下游忽略新幀率，清掉改用整數值
          config.monitor.framerateX100 = 0;
        }
        override_field("slicesPerFrame", config.monitor.slicesPerFrame, 4);
        override_field("videoFormat", config.monitor.videoFormat, neg.video_format());
        // §VR-RFI：頭盔解碼器未宣告支援參考幀失效時，client 在 SDP 會送 maxNumReferenceFrames=1，
        // 會把 NVENC 的 DPB 壓成 1 張而讓 RFI 永遠不可行；VR 場次是否用 RFI 由 /launch 協商，交由編碼器決定張數。
        // 值相同時 override_field 不印也不寫。規則在 nvenc_rfi_range.h（有單元測試）
        override_field("numRefFrames", config.monitor.numRefFrames, nvenc::vr_num_ref_frames(neg.rfi, config.monitor.numRefFrames));
        // §VR-FOVEA-QP：分塊時上半張＝兩眼的全視野那一塊，量化可以比注視點那塊粗（vr_fovea_periph_qp）
        if (neg.tiles() && config::vr.fovea_periph_qp > 0) {
          config.monitor.vrPeriphQpDelta = config::vr.fovea_periph_qp;
          config.monitor.vrPeriphRows = neg.packed_height() / 2;
        }
        // 分塊由我們自己的 CUDA 編碼器縮全視野、裁注視點的場次要知道每塊多大（platform/linux/display_linux_vr.cpp）：
        // §VR-DUAL-TILES 一卡一眼、§VR-SINGLE-TILES 單卡。Windows 走 SteamVR 的場次由 driver 排好分塊，那個 display 不看這幾個欄位
        if (neg.tiles()) {
          config.monitor.vrTileW = neg.params.tile_w;
          config.monitor.vrTileH = neg.params.tile_h;
          config.monitor.vrTileRenderW = neg.params.tile_render_w;
          config.monitor.vrTileRenderH = neg.params.tile_render_h;
          config.monitor.vrTileGaze = neg.gaze_fovea;
          for (int e = 0; e < 2; ++e) {
            // vrFov 是 tan×10000（元素可為負值），換成 OpenXR 慣例（同 vr_orchestrator 給 driver 的 fov_tan）
            config.monitor.vrFovTan[e][0] = -std::abs(neg.params.fov[e * 4 + 0]) / 10000.0f;
            config.monitor.vrFovTan[e][1] = std::abs(neg.params.fov[e * 4 + 1]) / 10000.0f;
            config.monitor.vrFovTan[e][2] = std::abs(neg.params.fov[e * 4 + 2]) / 10000.0f;
            config.monitor.vrFovTan[e][3] = -std::abs(neg.params.fov[e * 4 + 3]) / 10000.0f;
          }
        }
      } else if (config.monitor.width != neg.packed_width() || config.monitor.height != neg.packed_height()) {
        // stub 直接擷取目前桌面、照 client 在 SDP 要求的尺寸／codec 編碼；與 /launch 協商的
        // 打包尺寸、codec、Hz 不一致時只記警告，方便整合測試時對照 client 的設定。
        BOOST_LOG(warning) << "[VIPLE-VR-SESSION] RTSP viewport " << config.monitor.width << 'x' << config.monitor.height
                           << " != negotiated packed " << neg.packed_width() << 'x' << neg.packed_height()
                           << " (stub encodes what the client requested)";
      }
      // §REVIEW-1215 R021：等 pcvr 覆寫完幀率再算 intra refresh 週期，才會和實際編碼幀率一致
      config.monitor.vrIntraRefreshPeriodFrames =
        neg.safety_ms > 0 ? std::max(1, (int) ((int64_t) neg.safety_ms * config.monitor.framerate / 1000)) : 0;
      if (config.monitor.videoFormat != neg.video_format()) {
        BOOST_LOG(warning) << "[VIPLE-VR-SESSION] RTSP videoFormat " << config.monitor.videoFormat
                           << " != negotiated codec " << ::vr::codec_name(neg.codec);
      }
      if (config.monitor.framerate != neg.params.hz) {
        BOOST_LOG(warning) << "[VIPLE-VR-SESSION] RTSP maxFPS " << config.monitor.framerate
                           << " != negotiated hz " << neg.params.hz;
      }

      BOOST_LOG(info) << "[VIPLE-VR-SESSION] RTSP ANNOUNCE session=" << ::vr::log_guid(neg.guid)
                      << " vrProfile=1 irFrames=" << config.monitor.vrIntraRefreshFrames
                      << " irPeriodFrames=" << config.monitor.vrIntraRefreshPeriodFrames
                      << " enableIntraRefresh=" << config.monitor.enableIntraRefresh
                      << " recovery=" << (neg.recovery_intra ? "intra" : "idr")
                      << " encode=" << config.monitor.width << 'x' << config.monitor.height
                      << '@' << config.monitor.framerate;
    }

#ifdef VIPLE_MPQUIC
    {
      // §Q-SESSION-TOKEN（R020）：client 收到 nonce 並宣告會送證明（a=x-viple-quic-proof:1／:2）才要求；其餘組合照舊
      const auto it = args.find(quic_session_proof::kSdpAttr);
      const auto announcedVersion = it != args.end() ? quic_session_proof::client_announced_version(it->second)
                                                     : quic_session_proof::proof_version_e::none;
      const bool announced = announcedVersion != quic_session_proof::proof_version_e::none;
      if (quic_session_proof::session_requires_proof(session.quic_proof_nonce.has_value(), announced, session.gcm_key.size())) {
        const bool certBound = announcedVersion == quic_session_proof::proof_version_e::v2;
        if (certBound && !session.quic_proof_cert_sha256) {
          BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: client announced a certificate-bound proof but this server "
                                "has no QUIC certificate fingerprint - this session's QUIC stays unverified"sv;
        } else {
          config.quicSessionProof = compute_quic_session_proof(session.gcm_key, *session.quic_proof_nonce,
                                                               certBound ? &*session.quic_proof_cert_sha256 : nullptr);
          if (config.quicSessionProof) {
            config.quicSessionProofCertBound = certBound;
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: client negotiated a session proof for its QUIC connection"
                            << (certBound ? " (certificate-bound v2)" : " (v1)");
          } else {
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: computing the session proof failed - this session's QUIC stays unverified"sv;
          }
        }
      } else if (session.quic_proof_nonce) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: client did not negotiate a session proof (old client or QUIC off); "
                           "its QUIC connection, if any, stays unverified"sv;
      }
    }
#endif

    auto stream_session = stream::session::alloc(config, session);
    server->insert(stream_session);

    // §REVIEW-1204：client 剛好在這裡斷線時 remote_endpoint() 會丟例外。場次已經放進清單、卻沒有啟動的話沒有人會收它，
    // 之後每次 VR /launch 都會回忙碌（以前是整個行程結束再由服務重啟，現在例外不會結束行程了）。丟例外就當成啟動失敗。
    int start_failed = 1;
    // 這個 ANNOUNCE 處理到一半時來了 /cancel 或接管（場次那時還不在清單裡，沒有被標記）：不啟動，照啟動失敗收掉
    const bool terminated = server->terminate_epoch.load() != terminate_epoch_at_entry;
    // §REVIEW-1224 S2-1：開場途中裝置被停用或取消配對時同樣不啟動。一定要在上面的 insert 之後查（說明在 device_revoked）
    const bool revoked = session_rules::device_revoked(session.client_cert_uuid, browser_policy::k_client_uuid, nvhttp::client_allowed(session.client_cert_uuid));
    const bool cancelled = terminated || revoked;
    if (cancelled) {
      BOOST_LOG(info) << (revoked ? "[VIPLE-SESSION-STOP] the device is not paired or is disabled now; not starting its session"sv :
                                    "[VIPLE-SESSION-STOP] sessions were terminated while this ANNOUNCE was being handled; not starting it"sv);
      if (revoked) {
        // 沒有 /cancel 會來收：丟掉還沒被取走的 launch 與 VR 預約，別台才不必等它們逾時
        server->session_clear(session.id);
        if (session.vr) {
          ::vr::clear_reservation_if(session.client_cert_uuid);
          video::restore_desktop_probe_state();
        }
      }
    } else {
      // remote_endpoint() 丟例外時 start() 還沒碰到場次，可以照一般的啟動失敗收掉
      std::string peer_addr;
      try {
        peer_addr = sock.remote_endpoint().address().to_string();
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "[VIPLE-RTSP] client went away before the session started: "sv << utf_utils::acp_to_utf8(e.what());
      }
      if (!peer_addr.empty()) {
        try {
          start_failed = stream::session::start(*stream_session, peer_addr);
        } catch (const std::exception &e) {
          // §T61（原 §REVIEW-1213 M17）：start() 已把中途建立的狀態、執行緒與 running_sessions 回滾並重新丟出；
          // 這裡只記錄，場次照啟動失敗由下面 server->remove 收掉，不需要再隔離物件。
          BOOST_LOG(error) << "[VIPLE-RTSP] starting the session threw: "sv << utf_utils::acp_to_utf8(e.what());
        }
      }
    }
    if (start_failed) {
      if (!cancelled) {
        BOOST_LOG(error) << "Failed to start a streaming session"sv;
      }
#ifdef _WIN32
      if (palvr_direct) {
        ::vr::palvr::clear_session();
        if (::vr::palvr::barcode_period() <= 0) {
          ::vr::palvr::stop();
        }
      }
#endif

      server->remove(stream_session);
      respond(sock, session, &option, 500, "Internal Server Error", req->sequenceNumber, {});
      return;
    }

    // §AUDIO-FEC-DELAY：只有這場真的會延後（client 在 ANNOUNCE 宣告了、我們也照做）才在回應標頭告知；
    // 沿用 SETUP 的 X- 回應標頭做法，client 收到值 1 才把音訊 FEC 的等法改成延後版。舊 client 不讀，不受影響。
    OPTION_ITEM delay_option {};
    delay_option.option = const_cast<char *>("X-Viple-Audio-Fec-Delay");
    delay_option.content = const_cast<char *>("1");
    if (config.audioFecDelay) {
      option.next = &delay_option;
    }

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

  void cmd_play(rtsp_server_t *server, tcp::socket &sock, launch_session_t &session, msg_t &&req) {
    OPTION_ITEM option {};

    // I know these string literals will not be modified
    option.option = const_cast<char *>("CSeq");

    auto seqn_str = std::to_string(req->sequenceNumber);
    option.content = const_cast<char *>(seqn_str.c_str());

    respond(sock, session, &option, 200, "OK", req->sequenceNumber, {});
  }

  void start() {
    platf::set_thread_name("rtsp");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    server.map("OPTIONS"sv, &cmd_option);
    server.map("DESCRIBE"sv, &cmd_describe);
    server.map("SETUP"sv, &cmd_setup);
    server.map("ANNOUNCE"sv, &cmd_announce);
    server.map("PLAY"sv, &cmd_play);

    boost::system::error_code ec;
    if (server.bind(net::af_from_enum_string(config::sunshine.address_family), net::map_port(rtsp_stream::RTSP_SETUP_PORT), [&]() {
          return shutdown_event->peek();
        }, ec)) {
      if (shutdown_event->peek()) {
        return;
      }
      BOOST_LOG(fatal) << "Couldn't bind RTSP server to port ["sv << net::map_port(rtsp_stream::RTSP_SETUP_PORT) << "], " << util::error_message_utf8(ec);
      shutdown_event->raise(true);

      return;
    }

    std::thread rtsp_thread {[&shutdown_event] {
      platf::set_thread_name("rtsp::handler");
      auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

      while (!shutdown_event->peek()) {
        // §REVIEW-1204：這個埠沒配對就連得到；處理常式丟出的例外原本會讓整個行程結束
        try {
          server.iterate();
        } catch (const std::exception &e) {
          BOOST_LOG(error) << "[VIPLE-RTSP] request handler threw: "sv << utf_utils::acp_to_utf8(e.what());
        }

        if (broadcast_shutdown_event->peek()) {
          server.clear();
        } else {
          // cleanup all stopped sessions
          server.clear(false);
        }
      }

      server.clear();
    }};

    // Wait for shutdown
    shutdown_event->view();

    // Stop the server and join the server thread
    // LD-018：與 nvhttp、confighttp 平行收尾，各自記進度（stop() 會 stop＋join 所有場次）
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] rtsp: stopping server"sv;
    server.stop();
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] rtsp: joining"sv;
    rtsp_thread.join();
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] rtsp: thread joined"sv;
  }

  void print_msg(PRTSP_MESSAGE msg) {
    if (!msg) return;
    std::string_view type = msg->type == TYPE_RESPONSE ? "RESPONSE"sv : "REQUEST"sv;

    std::string_view payload {msg->payload ? msg->payload : "", (size_t) (msg->payload ? msg->payloadLength : 0)};
    std::string_view protocol {msg->protocol ? msg->protocol : ""};
    auto seqnm = msg->sequenceNumber;
    std::string_view messageBuffer {msg->messageBuffer ? msg->messageBuffer : ""};

    BOOST_LOG(debug) << "type ["sv << type << ']';
    BOOST_LOG(debug) << "sequence number ["sv << seqnm << ']';
    BOOST_LOG(debug) << "protocol :: "sv << protocol;
    BOOST_LOG(debug) << "payload :: "sv << payload;

    if (msg->type == TYPE_RESPONSE) {
      auto &resp = msg->message.response;

      auto statuscode = resp.statusCode;
      std::string_view status {resp.statusString ? resp.statusString : ""};

      BOOST_LOG(debug) << "statuscode :: "sv << statuscode;
      BOOST_LOG(debug) << "status :: "sv << status;
    } else {
      auto &req = msg->message.request;

      std::string_view command {req.command ? req.command : ""};
      std::string_view target {req.target ? req.target : ""};

      BOOST_LOG(debug) << "command :: "sv << command;
      BOOST_LOG(debug) << "target :: "sv << target;
    }

    for (auto option = msg->options; option != nullptr; option = option->next) {
      std::string_view content {option->content ? option->content : ""};
      std::string_view name {option->option ? option->option : ""};

      BOOST_LOG(debug) << name << " :: "sv << content;
    }

    BOOST_LOG(debug) << "---Begin MessageBuffer---"sv << std::endl
                     << messageBuffer << std::endl
                     << "---End MessageBuffer---"sv << std::endl;
  }
}  // namespace rtsp_stream
