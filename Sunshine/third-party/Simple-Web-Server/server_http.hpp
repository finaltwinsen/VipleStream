#ifndef SIMPLE_WEB_SERVER_HTTP_HPP
#define SIMPLE_WEB_SERVER_HTTP_HPP

#include "asio_compatibility.hpp"
#include "mutex.hpp"
#include "utility.hpp"
#include <functional>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// Late 2017 TODO: remove the following checks and always use std::regex
#ifdef USE_BOOST_REGEX
#include <boost/regex.hpp>
namespace SimpleWeb {
  namespace regex = boost;
}
#else
#include <regex>
namespace SimpleWeb {
  namespace regex = std;
}
#endif

namespace SimpleWeb {
  template <class socket_type>
  class Server;

  template <class socket_type>
  class ServerBase {
  protected:
    class Connection;
    class Session;

  public:
    /// Response class where the content of the response is sent to client when the object is about to be destroyed.
    class Response : public std::enable_shared_from_this<Response>, public std::ostream {
      friend class ServerBase<socket_type>;
      friend class Server<socket_type>;

      std::unique_ptr<asio::streambuf> streambuf = std::unique_ptr<asio::streambuf>(new asio::streambuf());

      std::shared_ptr<Session> session;
      long timeout_content;

      Mutex send_queue_mutex;
      std::list<std::pair<std::shared_ptr<asio::streambuf>, std::function<void(const error_code &)>>> send_queue GUARDED_BY(send_queue_mutex);

      Response(std::shared_ptr<Session> session_, long timeout_content) noexcept : std::ostream(nullptr), session(std::move(session_)), timeout_content(timeout_content) {
        rdbuf(streambuf.get());
      }

      template <typename size_type>
      void write_header(const CaseInsensitiveMultimap &header, size_type size) {
        bool content_length_written = false;
        bool chunked_transfer_encoding = false;
        bool event_stream = false;
        for(auto &field : header) {
          if(!content_length_written && case_insensitive_equal(field.first, "content-length"))
            content_length_written = true;
          else if(!chunked_transfer_encoding && case_insensitive_equal(field.first, "transfer-encoding") && case_insensitive_equal(field.second, "chunked"))
            chunked_transfer_encoding = true;
          else if(!event_stream && case_insensitive_equal(field.first, "content-type") && case_insensitive_equal(field.second, "text/event-stream"))
            event_stream = true;

          *this << field.first << ": " << field.second << "\r\n";
        }
        if(!content_length_written && !chunked_transfer_encoding && !event_stream && !close_connection_after_response)
          *this << "Content-Length: " << size << "\r\n\r\n";
        else
          *this << "\r\n";
      }

      void send_from_queue() REQUIRES(send_queue_mutex) {
        auto buffer = send_queue.begin()->first->data();
        auto self = this->shared_from_this();
        post(session->connection->write_strand, [self, buffer] {
          auto lock = self->session->connection->handler_runner->continue_lock();
          if(!lock)
            return;
          asio::async_write(*self->session->connection->socket, buffer, [self](const error_code &ec, std::size_t /*bytes_transferred*/) {
            auto lock = self->session->connection->handler_runner->continue_lock();
            if(!lock)
              return;
            {
              LockGuard lock(self->send_queue_mutex);
              if(!ec) {
                auto it = self->send_queue.begin();
                auto callback = std::move(it->second);
                self->send_queue.erase(it);
                if(self->send_queue.size() > 0)
                  self->send_from_queue();

                lock.unlock();
                if(callback)
                  callback(ec);
              }
              else {
                // All handlers in the queue is called with ec:
                std::list<std::function<void(const error_code &)>> callbacks;
                for(auto &pair : self->send_queue) {
                  if(pair.second)
                    callbacks.emplace_back(std::move(pair.second));
                }
                self->send_queue.clear();

                lock.unlock();
                for(auto &callback : callbacks)
                  callback(ec);
              }
            }
          });
        });
      }

      void send_on_delete(const std::function<void(const error_code &)> &callback = nullptr) noexcept {
        auto buffer = streambuf->data();
        auto self = this->shared_from_this(); // Keep Response instance alive through the following async_write
        post(session->connection->write_strand, [self, buffer, callback] {
          auto lock = self->session->connection->handler_runner->continue_lock();
          if(!lock)
            return;
          asio::async_write(*self->session->connection->socket, buffer, [self, callback](const error_code &ec, std::size_t /*bytes_transferred*/) {
            auto lock = self->session->connection->handler_runner->continue_lock();
            if(!lock)
              return;
            if(callback)
              callback(ec);
          });
        });
      }

    public:
      std::size_t size() const noexcept {
        return streambuf->size();
      }

      /// Send the content of the response stream to client. The callback is called when the send has completed.
      ///
      /// Use this function if you need to recursively send parts of a longer message, or when using server-sent events.
      void send(std::function<void(const error_code &)> callback = nullptr) noexcept {
        std::shared_ptr<asio::streambuf> streambuf = std::move(this->streambuf);
        this->streambuf = std::unique_ptr<asio::streambuf>(new asio::streambuf());
        rdbuf(this->streambuf.get());

        LockGuard lock(send_queue_mutex);
        send_queue.emplace_back(std::move(streambuf), std::move(callback));
        if(send_queue.size() == 1)
          send_from_queue();
      }

      /// VipleStream §MEDIA-XCODE: restart the connection timer (closes the connection when it expires; 0 = no timer).
      /// The timer normally runs once from the request, so a long streamed response (send() in parts) would be cut
      /// after timeout_content; the caller restarts it after each part that was sent, so it only fires when the
      /// client stops reading. Safe to call from any thread.
      void set_timeout(long seconds) noexcept {
        auto self = this->shared_from_this();
        post(session->connection->write_strand, [self, seconds] {
          auto lock = self->session->connection->handler_runner->continue_lock();
          if(!lock)
            return;
          self->session->connection->set_timeout(seconds);
        });
      }

      /// Write directly to stream buffer using std::ostream::write.
      void write(const char_type *ptr, std::streamsize n) {
        std::ostream::write(ptr, n);
      }

      /// Convenience function for writing status line, potential header fields, and empty content.
      void write(StatusCode status_code = StatusCode::success_ok, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        *this << "HTTP/1.1 " << SimpleWeb::status_code(status_code) << "\r\n";
        write_header(header, 0);
      }

      /// Convenience function for writing status line, header fields, and content.
      void write(StatusCode status_code, string_view content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        *this << "HTTP/1.1 " << SimpleWeb::status_code(status_code) << "\r\n";
        write_header(header, content.size());
        if(!content.empty())
          *this << content;
      }

      /// Convenience function for writing status line, header fields, and content.
      void write(StatusCode status_code, std::istream &content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        *this << "HTTP/1.1 " << SimpleWeb::status_code(status_code) << "\r\n";
        content.seekg(0, std::ios::end);
        auto size = content.tellg();
        content.seekg(0, std::ios::beg);
        write_header(header, size);
        if(size)
          *this << content.rdbuf();
      }

      /// Convenience function for writing success status line, header fields, and content.
      void write(string_view content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        write(StatusCode::success_ok, content, header);
      }

      /// Convenience function for writing success status line, header fields, and content.
      void write(std::istream &content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        write(StatusCode::success_ok, content, header);
      }

      /// Convenience function for writing success status line, and header fields.
      void write(const CaseInsensitiveMultimap &header) {
        write(StatusCode::success_ok, std::string(), header);
      }

      /// If set to true, force server to close the connection after the response have been sent.
      ///
      /// This is useful when implementing a HTTP/1.0-server sending content
      /// without specifying the content length.
      bool close_connection_after_response = false;
    };

    class Content : public std::istream {
      friend class ServerBase<socket_type>;

    public:
      std::size_t size() const noexcept {
        return streambuf.size();
      }
      /// Convenience function to return content as std::string.
      std::string string() const noexcept {
        return std::string(asio::buffers_begin(streambuf.data()), asio::buffers_end(streambuf.data()));
      }

    private:
      asio::streambuf &streambuf;
      Content(asio::streambuf &streambuf) noexcept : std::istream(&streambuf), streambuf(streambuf) {}
    };

    class Request {
      friend class ServerBase<socket_type>;
      friend class Server<socket_type>;
      friend class Session;

      std::unique_ptr<asio::streambuf> streambuf;
      asio::streambuf content_streambuf;
      std::weak_ptr<Connection> connection;
      std::function<bool(const char *, std::size_t)> body_sink_fn;  // VipleStream §REVIEW-1213 H7
      std::string optimization = std::to_string(0); // TODO: figure out what goes wrong in gcc optimization without this line

      Request(std::size_t max_request_streambuf_size, const std::shared_ptr<Connection> &connection_) noexcept
          : streambuf(new asio::streambuf(max_request_streambuf_size)), content_streambuf(max_request_streambuf_size), connection(connection_), content(content_streambuf) {}
      Request(std::size_t max_request_streambuf_size, const std::shared_ptr<Connection> &connection_, std::unique_ptr<asio::streambuf> &&previous_streambuf) noexcept
          : streambuf(std::move(previous_streambuf)), content_streambuf(max_request_streambuf_size), connection(connection_), content(content_streambuf) {
      }

    public:
      std::string method, path, query_string, http_version;

      Content content;

      CaseInsensitiveMultimap header;

      /// The result of the resource regular expression match of the request path.
      regex::smatch path_match;

      /// The time point when the request header was fully read.
      std::chrono::system_clock::time_point header_read_time;

      /// VipleStream §REVIEW-1213 H7: set when the body was handed to body_sink instead of being buffered in content.
      bool content_streamed = false;
      /// VipleStream §REVIEW-1213 H7: the sink refused a chunk; the rest of the body was not read (the connection is
      /// closed after the response).
      bool content_aborted = false;
      /// VipleStream §REVIEW-1213 H7: per-request state for the body_sink user (destroyed with the request).
      std::shared_ptr<void> user_data;

      asio::ip::tcp::endpoint remote_endpoint() const noexcept {
        try {
          if(auto connection = this->connection.lock())
            return connection->socket->lowest_layer().remote_endpoint();
        }
        catch(...) {
        }
        return asio::ip::tcp::endpoint();
      }

      asio::ip::tcp::endpoint local_endpoint() const noexcept {
        try {
          if(auto connection = this->connection.lock())
            return connection->socket->lowest_layer().local_endpoint();
        }
        catch(...) {
        }
        return asio::ip::tcp::endpoint();
      }

      /// Deprecated, please use remote_endpoint().address().to_string() instead.
      SW_DEPRECATED std::string remote_endpoint_address() const noexcept {
        try {
          if(auto connection = this->connection.lock())
            return connection->socket->lowest_layer().remote_endpoint().address().to_string();
        }
        catch(...) {
        }
        return std::string();
      }

      /// Deprecated, please use remote_endpoint().port() instead.
      SW_DEPRECATED unsigned short remote_endpoint_port() const noexcept {
        try {
          if(auto connection = this->connection.lock())
            return connection->socket->lowest_layer().remote_endpoint().port();
        }
        catch(...) {
        }
        return 0;
      }

      /// Returns query keys with percent-decoded values.
      CaseInsensitiveMultimap parse_query_string() const noexcept {
        return SimpleWeb::QueryString::parse(query_string);
      }

      /// VipleStream §M.1 — expose the underlying socket's native handle
      /// (e.g. SSL* for HTTPS) so request handlers can access per-connection
      /// TLS state (ex_data, peer cert, etc.).  Mirrors the public-access
      /// pattern used by remote_endpoint().  Returns null if the connection
      /// is already gone or has no socket.
      auto native_handle() const noexcept -> decltype(std::declval<socket_type>().native_handle()) {
        try {
          if(auto connection = this->connection.lock()) {
            if(connection->socket) {
              return connection->socket->native_handle();
            }
          }
        }
        catch(...) {
        }
        return decltype(std::declval<socket_type>().native_handle()) {};
      }
    };

  protected:
    class Connection : public std::enable_shared_from_this<Connection> {
    public:
      template <typename... Args>
      Connection(std::shared_ptr<ScopeRunner> handler_runner_, Args &&...args) noexcept : handler_runner(std::move(handler_runner_)), socket(new socket_type(std::forward<Args>(args)...)), write_strand(get_executor(socket->lowest_layer())) {}

      std::shared_ptr<ScopeRunner> handler_runner;

      std::unique_ptr<socket_type> socket; // Socket must be unique_ptr since asio::ssl::stream<asio::ip::tcp::socket> is not movable

      /**
       * Needed for TLS communication where async_write could be called outside of the io_context runners.
       * For more information see https://stackoverflow.com/a/12801042.
       */
      strand write_strand;

      std::unique_ptr<asio::steady_timer> timer;

      /// VipleStream §HTTP-LIMIT: set by admit_connection() when this connection is counted against the limits.
      std::string limit_address;
      bool limit_counted = false;

      void close() noexcept {
        error_code ec;
        socket->lowest_layer().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket->lowest_layer().cancel(ec);
      }

      void set_timeout(long seconds) noexcept {
        if(seconds == 0) {
          timer = nullptr;
          return;
        }

        timer = make_steady_timer(*socket, std::chrono::seconds(seconds));
        std::weak_ptr<Connection> self_weak(this->shared_from_this()); // To avoid keeping Connection instance alive longer than needed
        timer->async_wait([self_weak](const error_code &ec) {
          if(!ec) {
            if(auto self = self_weak.lock())
              self->close();
          }
        });
      }

      void cancel_timeout() noexcept {
        if(timer) {
          try {
            timer->cancel();
          }
          catch(...) {
          }
        }
      }
    };

    class Session {
    public:
      Session(std::size_t max_request_streambuf_size, std::shared_ptr<Connection> connection_) noexcept
          : connection(std::move(connection_)), request(new Request(max_request_streambuf_size, connection)) {}
      Session(std::size_t max_request_streambuf_size, std::shared_ptr<Connection> connection_, std::unique_ptr<asio::streambuf> &&previous_streambuf) noexcept
          : connection(std::move(connection_)), request(new Request(max_request_streambuf_size, connection, std::move(previous_streambuf))) {}

      std::shared_ptr<Connection> connection;
      std::shared_ptr<Request> request;
    };

  public:
    class Config {
      friend class ServerBase<socket_type>;

      Config(unsigned short port) noexcept : port(port) {}

    public:
      /// Port number to use. Defaults to 80 for HTTP and 443 for HTTPS. Set to 0 get an assigned port.
      unsigned short port;
      /// If io_service is not set, number of threads that the server will use when start() is called.
      /// Defaults to 1 thread.
      std::size_t thread_pool_size = 1;
      /// Timeout on request completion. Defaults to 5 seconds.
      long timeout_request = 5;
      /// Timeout on request/response content completion. Defaults to 300 seconds.
      long timeout_content = 300;
      /// VipleStream §HTTP-LIMIT: timeout for receiving the request body only. 0 (default) keeps the original
      /// behaviour (timeout_content covers the body). When set, timeout_content applies again once the body is in,
      /// so handlers that answer late (pairing waits for the PIN) are not cut short.
      long timeout_body = 0;
      /// VipleStream §HTTP-LIMIT: maximum simultaneous connections, in total and per remote address (loopback is not
      /// limited per address). 0 = unlimited. New connections over the limit are closed before anything is read.
      std::size_t max_connections = 0;
      std::size_t max_connections_per_address = 0;
      /// Maximum size of request stream buffer. Defaults to architecture maximum.
      /// Reaching this limit will result in a message_size error code.
      std::size_t max_request_streambuf_size = (std::numeric_limits<std::size_t>::max)();
      /// IPv4 address in dotted decimal form or IPv6 address in hexadecimal notation.
      /// If empty, the address will be any address.
      std::string address;
      /// Set to false to avoid binding the socket to an address that is already in use. Defaults to true.
      bool reuse_address = true;
      /// Make use of RFC 7413 or TCP Fast Open (TFO)
      bool fast_open = false;
    };
    /// Set before calling start().
    Config config;

  private:
    class regex_orderable : public regex::regex {
    public:
      std::string str;

      regex_orderable(const char *regex_cstr) : regex::regex(regex_cstr), str(regex_cstr) {}
      regex_orderable(std::string regex_str_) : regex::regex(regex_str_), str(std::move(regex_str_)) {}
      bool operator<(const regex_orderable &rhs) const noexcept {
        return str < rhs.str;
      }
    };

  public:
    /// Use this container to add resources for specific request paths depending on the given regex and method.
    /// Warning: do not add or remove resources after start() is called
    std::map<regex_orderable, std::map<std::string, std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Response>, std::shared_ptr<typename ServerBase<socket_type>::Request>)>>> resource;

    /// If the request path does not match a resource regex, this function is called.
    std::map<std::string, std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Response>, std::shared_ptr<typename ServerBase<socket_type>::Request>)>> default_resource;

    /// Called when an error occurs.
    std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Request>, const error_code &)> on_error;

    /// VipleStream REVIEW-1204: called when an exception escapes a connection handler (the server keeps running).
    std::function<void(const char * /*what*/)> on_exception;

    /// VipleStream §HTTP-LIMIT: called after the request header is parsed and before the body is read, when the
    /// request has a body (Content-Length > 0, or chunked: content_length is then the maximum value). Return
    /// StatusCode::unknown to read the body, or another status code to answer it and close the connection.
    std::function<StatusCode(const std::shared_ptr<typename ServerBase<socket_type>::Request> &, unsigned long long /*content_length*/)> check_content;

    /// VipleStream §REVIEW-1213 H7: optional streaming body. Called after check_content accepted a body. Return a sink to
    /// have the body handed over in pieces (at most k_body_piece bytes) instead of being buffered in request->content
    /// (which holds the whole body in memory: an unbounded upload filled the host's RAM). The sink returns false to stop
    /// reading; the handler then runs with request->content_aborted set and the connection is closed after the
    /// response. Each piece restarts the body timeout, so a long upload is limited by idle time, not total time.
    std::function<std::function<bool(const char *, std::size_t)>(const std::shared_ptr<typename ServerBase<socket_type>::Request> &)> body_sink;
    static constexpr std::size_t k_body_piece = 64 * 1024;
    static constexpr std::size_t k_max_streamed_chunk = 16 * 1024 * 1024;

    /// VipleStream §HTTP-LIMIT: called when a new connection is closed because of max_connections(_per_address).
    std::function<void(const std::string & /*address*/, bool /*per_address*/)> on_connection_limit;

    /// Called on upgrade requests.
    std::function<void(std::unique_ptr<socket_type> &, std::shared_ptr<typename ServerBase<socket_type>::Request>)> on_upgrade;

    /// If you want to reuse an already created asio::io_service, store its pointer here before calling start().
    std::shared_ptr<io_context> io_service;

    /// Start the server.
    /// If io_service is not set, an internal io_service is created instead.
    /// The callback argument is called after the server is accepting connections,
    /// where its parameter contains the assigned port.
    void start(const std::function<void(unsigned short /*port*/)> &callback = nullptr) {
      std::unique_lock<std::mutex> lock(start_stop_mutex);

      asio::ip::tcp::endpoint endpoint;
      if(!config.address.empty())
        endpoint = asio::ip::tcp::endpoint(make_address(config.address), config.port);
      else
        endpoint = asio::ip::tcp::endpoint(asio::ip::tcp::v6(), config.port);

      if(!io_service) {
        io_service = std::make_shared<io_context>();
        internal_io_service = true;
      }

      if(!acceptor)
        acceptor = std::unique_ptr<asio::ip::tcp::acceptor>(new asio::ip::tcp::acceptor(*io_service));
      try {
        acceptor->open(endpoint.protocol());
      }
      catch(const system_error &error) {
        if(error.code() == asio::error::address_family_not_supported && config.address.empty()) {
          endpoint = asio::ip::tcp::endpoint(asio::ip::tcp::v4(), config.port);
          acceptor->open(endpoint.protocol());
        }
        else
          throw;
      }
      acceptor->set_option(asio::socket_base::reuse_address(config.reuse_address));
      if(config.fast_open) {
#if defined(__linux__) && defined(TCP_FASTOPEN)
        const int qlen = 5; // This seems to be the value that is used in other examples.
        error_code ec;
        acceptor->set_option(asio::detail::socket_option::integer<IPPROTO_TCP, TCP_FASTOPEN>(qlen), ec);
#endif // End Linux
      }
      acceptor->bind(endpoint);

      after_bind();

      auto port = acceptor->local_endpoint().port();

      acceptor->listen();
      accept();

      if(internal_io_service && io_service->stopped())
        restart(*io_service);

      if(callback)
        post(*io_service, [callback, port] {
          callback(port);
        });

      if(internal_io_service) {
        // If thread_pool_size>1, start m_io_service.run() in (thread_pool_size-1) threads for thread-pooling
        threads.clear();
        for(std::size_t c = 1; c < config.thread_pool_size; c++) {
          threads.emplace_back([this]() {
            this->run_guarded();
          });
        }

        lock.unlock();

        // Main thread
        if(config.thread_pool_size > 0)
          run_guarded();

        lock.lock();

        // Wait for the rest of the threads, if any, to finish as well
        for(auto &t : threads)
          t.join();
      }
    }

    /// Stop accepting new requests, and close current connections.
    void stop() noexcept {
      std::lock_guard<std::mutex> lock(start_stop_mutex);

      if(acceptor) {
        error_code ec;
        acceptor->close(ec);

        {
          LockGuard lock(connections->mutex);
          for(auto &connection : connections->set)
            connection->close();
          connections->set.clear();
        }

        if(internal_io_service)
          io_service->stop();
      }
    }

    virtual ~ServerBase() noexcept {
      handler_runner->stop();
      stop();
    }

  protected:
    std::mutex start_stop_mutex;

    bool internal_io_service = false;

    std::unique_ptr<asio::ip::tcp::acceptor> acceptor;
    std::vector<std::thread> threads;

    struct Connections {
      Mutex mutex;
      std::unordered_set<Connection *> set GUARDED_BY(mutex);
      /// VipleStream §HTTP-LIMIT: connections counted by admit_connection(), released in the connection deleter.
      std::size_t counted GUARDED_BY(mutex) = 0;
      std::unordered_map<std::string, std::size_t> per_address GUARDED_BY(mutex);
    };
    std::shared_ptr<Connections> connections;

    std::shared_ptr<ScopeRunner> handler_runner;

    ServerBase(unsigned short port) noexcept : config(port), connections(new Connections()), handler_runner(new ScopeRunner()) {}

    virtual void after_bind() {}
    virtual void accept() = 0;

    /// VipleStream REVIEW-1204: an exception that escapes a handler used to leave this thread and end the whole process
    /// (std::terminate), so one bad request from an unpaired client took the server down. asio allows run() to be called
    /// again after a handler threw, without restart().
    void run_guarded() {
      for(;;) {
        try {
          io_service->run();
          return;
        }
        catch(const std::exception &e) {
          if(on_exception)
            on_exception(e.what());
        }
        catch(...) {
          if(on_exception)
            on_exception("unknown exception");
        }
      }
    }

    template <typename... Args>
    std::shared_ptr<Connection> create_connection(Args &&...args) noexcept {
      auto connections = this->connections;
      auto connection = std::shared_ptr<Connection>(new Connection(handler_runner, std::forward<Args>(args)...), [connections](Connection *connection) {
        {
          LockGuard lock(connections->mutex);
          auto it = connections->set.find(connection);
          if(it != connections->set.end())
            connections->set.erase(it);
          // VipleStream §HTTP-LIMIT: every way a connection ends goes through this deleter
          if(connection->limit_counted) {
            auto pit = connections->per_address.find(connection->limit_address);
            if(pit != connections->per_address.end() && --pit->second == 0)
              connections->per_address.erase(pit);
            if(connections->counted > 0)
              --connections->counted;
          }
        }
        delete connection;
      });
      {
        LockGuard lock(connections->mutex);
        connections->set.emplace(connection.get());
      }
      return connection;
    }

    /// VipleStream §HTTP-LIMIT: call right after a connection is accepted, before reading or handshaking.
    /// Returns false when the connection is over the limits; the caller then closes it and returns.
    bool admit_connection(const std::shared_ptr<Connection> &connection) noexcept {
      if(config.max_connections == 0 && config.max_connections_per_address == 0)
        return true;
      std::string address;
      bool loopback = false;
      try {
        auto addr = connection->socket->lowest_layer().remote_endpoint().address();
        loopback = addr.is_loopback();
        address = addr.to_string();
        // An IPv4 client on a dual-stack socket shows up as ::ffff:a.b.c.d
        if(address.rfind("::ffff:", 0) == 0 && address.find('.') != std::string::npos)
          address = address.substr(7);
        if(address.rfind("127.", 0) == 0)
          loopback = true;
      }
      catch(...) {
        return false;
      }
      bool per_address = false;
      {
        LockGuard lock(connections->mutex);
        auto count_it = connections->per_address.find(address);
        const std::size_t from_address = count_it == connections->per_address.end() ? 0 : count_it->second;
        if(config.max_connections != 0 && connections->counted >= config.max_connections) {
          per_address = false;
        }
        else if(!loopback && config.max_connections_per_address != 0 && from_address >= config.max_connections_per_address) {
          per_address = true;
        }
        else {
          ++connections->per_address[address];
          ++connections->counted;
          connection->limit_address = address;
          connection->limit_counted = true;
          return true;
        }
      }
      if(on_connection_limit)
        on_connection_limit(address, per_address);
      return false;
    }

    void read(const std::shared_ptr<Session> &session) {
      session->connection->set_timeout(config.timeout_request);
      asio::async_read_until(*session->connection->socket, *session->request->streambuf, "\r\n\r\n", [this, session](const error_code &ec, std::size_t bytes_transferred) {
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        session->request->header_read_time = std::chrono::system_clock::now();

        if(!ec) {
          session->connection->set_timeout(this->config.timeout_body != 0 ? this->config.timeout_body : this->config.timeout_content);
          // request->streambuf->size() is not necessarily the same as bytes_transferred, from Boost-docs:
          // "After a successful async_read_until operation, the streambuf may contain additional data beyond the delimiter"
          // The chosen solution is to extract lines from the stream directly when parsing the header. What is left of the
          // streambuf (maybe some bytes of the content) is appended to in the async_read-function below (for retrieving content).
          std::size_t num_additional_bytes = session->request->streambuf->size() - bytes_transferred;

          std::istream istream(session->request->streambuf.get());
          if(!RequestMessage::parse(istream, session->request->method, session->request->path,
                                    session->request->query_string, session->request->http_version, session->request->header)) {
            if(this->on_error)
              this->on_error(session->request, make_error_code::make_error_code(errc::protocol_error));
            return;
          }

          // If content, read that as well
          auto header_it = session->request->header.find("Content-Length");
          if(header_it != session->request->header.end()) {
            unsigned long long content_length = 0;
            try {
              content_length = std::stoull(header_it->second);
            }
            catch(const std::exception &) {
              if(this->on_error)
                this->on_error(session->request, make_error_code::make_error_code(errc::protocol_error));
              return;
            }
            if(content_length > session->request->streambuf->max_size()) {
              auto response = std::shared_ptr<Response>(new Response(session, this->config.timeout_content));
              response->write(StatusCode::client_error_payload_too_large);
              if(this->on_error)
                this->on_error(session->request, make_error_code::make_error_code(errc::message_size));
              return;
            }
            if(content_length > 0 && !this->content_allowed(session, content_length))
              return;

            // VipleStream §REVIEW-1213 H7: hand the body to the sink piece by piece
            if(content_length > 0 && this->body_sink) {
              if(auto sink = this->body_sink(session->request)) {
                session->request->content_streamed = true;
                auto &source = *session->request->streambuf;
                const auto first = std::min<std::size_t>(content_length, (unsigned long long)num_additional_bytes);
                // an empty piece first: a sink that already knows it will refuse answers now instead of after the first piece
                bool ok = sink(nullptr, 0);
                if(ok && first > 0) {
                  ok = this->feed_sink(sink, source.data(), first);
                  source.consume(first);
                }
                if(!ok || content_length == first) {
                  session->request->content_aborted = !ok;
                  this->find_resource(session);
                }
                else
                  this->read_streamed_body(session, std::move(sink), content_length - first);
                return;
              }
            }

            if(num_additional_bytes > 0) {
              auto content_bytes = std::min<std::size_t>(content_length, (unsigned long long)num_additional_bytes);
              auto &source = *session->request->streambuf;
              auto &target = session->request->content_streambuf;
              target.commit(asio::buffer_copy(target.prepare(content_bytes), source.data(), content_bytes));
              source.consume(content_bytes);
            }

            if(content_length > num_additional_bytes) {
              asio::async_read(*session->connection->socket, session->request->content_streambuf, asio::transfer_exactly(content_length - num_additional_bytes), [this, session](const error_code &ec, std::size_t /*bytes_transferred*/) {
                auto lock = session->connection->handler_runner->continue_lock();
                if(!lock)
                  return;

                if(!ec)
                  this->find_resource(session);
                else if(this->on_error)
                  this->on_error(session->request, ec);
              });
            }
            else {
              this->find_resource(session);
            }
          }
          else if((header_it = session->request->header.find("Transfer-Encoding")) != session->request->header.end() && header_it->second == "chunked") {
            if(!this->content_allowed(session, (std::numeric_limits<unsigned long long>::max)()))
              return;
            // VipleStream §REVIEW-1213 H7: chunked bodies go to the sink after each chunk (see flush_chunked_to_sink)
            if(this->body_sink) {
              if(auto sink = this->body_sink(session->request)) {
                session->request->content_streamed = true;
                if(!sink(nullptr, 0)) {  // refused before any chunk: answer now
                  session->request->content_aborted = true;
                  this->find_resource(session);
                  return;
                }
                session->request->body_sink_fn = std::move(sink);
              }
            }
            // Expect hex number to not exceed 16 bytes (64-bit number), but take into account previous additional read bytes
            auto chunk_size_streambuf = std::make_shared<asio::streambuf>(std::max<std::size_t>(16 + 2, session->request->streambuf->size()));

            // Move leftover bytes
            auto &source = *session->request->streambuf;
            auto &target = *chunk_size_streambuf;
            target.commit(asio::buffer_copy(target.prepare(source.size()), source.data()));
            source.consume(source.size());

            this->read_chunked_transfer_encoded(session, chunk_size_streambuf);
          }
          else
            this->find_resource(session);
        }
        else if(this->on_error)
          this->on_error(session->request, ec);
      });
    }

    void read_chunked_transfer_encoded(const std::shared_ptr<Session> &session, const std::shared_ptr<asio::streambuf> &chunk_size_streambuf) {
      asio::async_read_until(*session->connection->socket, *chunk_size_streambuf, "\r\n", [this, session, chunk_size_streambuf](const error_code &ec, size_t bytes_transferred) {
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;

        if(!ec) {
          std::istream istream(chunk_size_streambuf.get());
          std::string line;
          std::getline(istream, line);
          bytes_transferred -= line.size() + 1;
          unsigned long chunk_size = 0;
          try {
            chunk_size = std::stoul(line, 0, 16);
          }
          catch(...) {
            if(this->on_error)
              this->on_error(session->request, make_error_code::make_error_code(errc::protocol_error));
            return;
          }

          // VipleStream §REVIEW-1213 H7: a streamed body still reads one whole chunk into memory before handing it over
          if(chunk_size + session->request->content_streambuf.size() > session->request->content_streambuf.max_size() ||
             (session->request->body_sink_fn && chunk_size > k_max_streamed_chunk)) {
            auto response = std::shared_ptr<Response>(new Response(session, this->config.timeout_content));
            response->write(StatusCode::client_error_payload_too_large);
            if(this->on_error)
              this->on_error(session->request, make_error_code::make_error_code(errc::message_size));
            return;
          }

          auto read_next = [this, chunk_size](const std::shared_ptr<Session> &session, const std::shared_ptr<asio::streambuf> &chunk_size_streambuf) {
            // VipleStream §REVIEW-1213 H7: hand this chunk to the sink; a refusal ends the body here
            if(!this->flush_chunked_to_sink(session)) {
              session->request->content_aborted = true;
              this->find_resource(session);
              return;
            }
            if(chunk_size == 0) {
              if(chunk_size_streambuf->size() > 0) {
                // Remaining bytes are the beginning of the next request
                auto &source = *chunk_size_streambuf;
                auto &target = *session->request->streambuf;
                target.commit(asio::buffer_copy(target.prepare(chunk_size_streambuf->size()), source.data(), chunk_size_streambuf->size()));
                source.consume(chunk_size_streambuf->size());
              }
              this->find_resource(session);
            }
            else
              this->read_chunked_transfer_encoded(session, chunk_size_streambuf);
          };

          auto num_additional_bytes = chunk_size_streambuf->size() - bytes_transferred;

          auto bytes_to_move = std::min<std::size_t>(chunk_size, num_additional_bytes);
          if(bytes_to_move > 0) {
            // Move leftover bytes
            auto &source = *chunk_size_streambuf;
            auto &target = session->request->content_streambuf;
            target.commit(asio::buffer_copy(target.prepare(bytes_to_move), source.data(), bytes_to_move));
            source.consume(bytes_to_move);
          }

          if(chunk_size > num_additional_bytes) {
            asio::async_read(*session->connection->socket, session->request->content_streambuf, asio::transfer_exactly(chunk_size - num_additional_bytes), [this, session, chunk_size_streambuf, read_next](const error_code &ec, size_t /*bytes_transferred*/) {
              auto lock = session->connection->handler_runner->continue_lock();
              if(!lock)
                return;

              if(!ec) {
                // Remove "\r\n"
                auto null_buffer = std::make_shared<asio::streambuf>(2);
                asio::async_read(*session->connection->socket, *null_buffer, asio::transfer_exactly(2), [this, session, chunk_size_streambuf, null_buffer, read_next](const error_code &ec, size_t /*bytes_transferred*/) {
                  auto lock = session->connection->handler_runner->continue_lock();
                  if(!lock)
                    return;
                  if(!ec)
                    read_next(session, chunk_size_streambuf);
                  else if(this->on_error) // VipleStream REVIEW-1204: on_error may be unset
                    this->on_error(session->request, ec);
                });
              }
              else if(this->on_error)
                this->on_error(session->request, ec);
            });
          }
          else if(2 + chunk_size > num_additional_bytes) { // If only end of chunk remains unread (\n or \r\n)
            // Remove "\r\n"
            if(2 + chunk_size - num_additional_bytes == 1)
              istream.get();
            auto null_buffer = std::make_shared<asio::streambuf>(2);
            asio::async_read(*session->connection->socket, *null_buffer, asio::transfer_exactly(2 + chunk_size - num_additional_bytes), [this, session, chunk_size_streambuf, null_buffer, read_next](const error_code &ec, size_t /*bytes_transferred*/) {
              auto lock = session->connection->handler_runner->continue_lock();
              if(!lock)
                return;
              if(!ec)
                read_next(session, chunk_size_streambuf);
              else if(this->on_error) // VipleStream REVIEW-1204: on_error may be unset
                this->on_error(session->request, ec);
            });
          }
          else {
            // Remove "\r\n"
            istream.get();
            istream.get();

            read_next(session, chunk_size_streambuf);
          }
        }
        else if(this->on_error)
          this->on_error(session->request, ec);
      });
    }

    /// VipleStream §REVIEW-1213 H7: feeds the readable bytes of a const buffer sequence to the sink.
    template <class Buffers>
    bool feed_sink(const std::function<bool(const char *, std::size_t)> &sink, const Buffers &buffers, std::size_t limit) {
      for(auto it = asio::buffer_sequence_begin(buffers); it != asio::buffer_sequence_end(buffers) && limit > 0; ++it) {
        const asio::const_buffer b = *it;
        const auto n = std::min<std::size_t>(b.size(), limit);
        if(n > 0 && !sink(static_cast<const char *>(b.data()), n))
          return false;
        limit -= n;
      }
      return true;
    }

    /// VipleStream §REVIEW-1213 H7: reads the rest of a Content-Length body in pieces and hands each to the sink.
    void read_streamed_body(const std::shared_ptr<Session> &session, std::function<bool(const char *, std::size_t)> sink, unsigned long long remaining) {
      auto buffer = std::make_shared<std::vector<char>>(std::min<unsigned long long>(remaining, k_body_piece));
      auto sink_ptr = std::make_shared<std::function<bool(const char *, std::size_t)>>(std::move(sink));
      asio::async_read(*session->connection->socket, asio::buffer(*buffer), asio::transfer_exactly(buffer->size()), [this, session, buffer, sink_ptr, remaining](const error_code &ec, std::size_t bytes_transferred) {
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if(ec) {
          if(this->on_error)
            this->on_error(session->request, ec);
          return;
        }
        // progress restarts the body timeout: a long upload is bounded by idle time, not total time
        session->connection->set_timeout(this->config.timeout_body != 0 ? this->config.timeout_body : this->config.timeout_content);
        const bool ok = (*sink_ptr)(buffer->data(), bytes_transferred);
        const auto left = remaining - bytes_transferred;
        if(!ok || left == 0) {
          session->request->content_aborted = !ok;
          this->find_resource(session);
          return;
        }
        this->read_streamed_body(session, std::move(*sink_ptr), left);
      });
    }

    /// VipleStream §REVIEW-1213 H7: moves what the chunked reader collected in content_streambuf to the sink.
    bool flush_chunked_to_sink(const std::shared_ptr<Session> &session) {
      auto &req = *session->request;
      if(!req.body_sink_fn)
        return true;
      auto &buf = req.content_streambuf;
      const auto n = buf.size();
      const bool ok = n == 0 || this->feed_sink(req.body_sink_fn, buf.data(), n);
      buf.consume(n);
      if(ok)
        session->connection->set_timeout(this->config.timeout_body != 0 ? this->config.timeout_body : this->config.timeout_content);
      return ok;
    }

    /// VipleStream §HTTP-LIMIT: asks check_content (if set) whether to read this body. When refused, answers with the
    /// returned status and closes the connection after the response (the unread body must not be parsed as a request).
    bool content_allowed(const std::shared_ptr<Session> &session, unsigned long long content_length) {
      if(!check_content)
        return true;
      const StatusCode status = check_content(session->request, content_length);
      if(status == StatusCode::unknown)
        return true;
      auto response = std::shared_ptr<Response>(new Response(session, this->config.timeout_content));
      response->close_connection_after_response = true;
      response->write(status);
      response->send();  // nothing reads from this connection again; it closes once the response is written
      return false;
    }

    void find_resource(const std::shared_ptr<Session> &session) {
      // VipleStream §HTTP-LIMIT: the body is in; the handler and the response get timeout_content again
      if(config.timeout_body != 0)
        session->connection->set_timeout(config.timeout_content);
      // VipleStream REVIEW-1204: std::regex (Linux) recurses once per character, so a path of about 25 KB from an
      // unauthenticated client overflowed the stack and ended the process. No resource path comes close to this length.
      if(session->request->path.size() > 2048) {
        if(this->on_error)
          this->on_error(session->request, make_error_code::make_error_code(errc::protocol_error));
        return;
      }
      // Upgrade connection
      if(on_upgrade) {
        auto it = session->request->header.find("Upgrade");
        if(it != session->request->header.end()) {
          // remove connection from connections
          {
            LockGuard lock(connections->mutex);
            auto it = connections->set.find(session->connection.get());
            if(it != connections->set.end())
              connections->set.erase(it);
          }

          on_upgrade(session->connection->socket, session->request);
          return;
        }
      }
      // Find path- and method-match, and call write
      for(auto &regex_method : resource) {
        auto it = regex_method.second.find(session->request->method);
        if(it != regex_method.second.end()) {
          regex::smatch sm_res;
          if(regex::regex_match(session->request->path, sm_res, regex_method.first)) {
            session->request->path_match = std::move(sm_res);
            write(session, it->second);
            return;
          }
        }
      }
      auto it = default_resource.find(session->request->method);
      if(it != default_resource.end())
        write(session, it->second);
    }

    void write(const std::shared_ptr<Session> &session,
               std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Response>, std::shared_ptr<typename ServerBase<socket_type>::Request>)> &resource_function) {
      auto response = std::shared_ptr<Response>(new Response(session, config.timeout_content), [this](Response *response_ptr) {
        auto response = std::shared_ptr<Response>(response_ptr);
        response->send_on_delete([this, response](const error_code &ec) {
          response->session->connection->cancel_timeout();
          if(!ec) {
            // VipleStream §REVIEW-1213 H7: the unread rest of an aborted body must not be parsed as the next request
            if(response->close_connection_after_response || response->session->request->content_aborted)
              return;

            auto range = response->session->request->header.equal_range("Connection");
            for(auto it = range.first; it != range.second; it++) {
              if(case_insensitive_equal(it->second, "close"))
                return;
              else if(case_insensitive_equal(it->second, "keep-alive")) {
                auto new_session = std::make_shared<Session>(this->config.max_request_streambuf_size, response->session->connection, std::move(response->session->request->streambuf));
                this->read(new_session);
                return;
              }
            }
            if(response->session->request->http_version >= "1.1") {
              auto new_session = std::make_shared<Session>(this->config.max_request_streambuf_size, response->session->connection, std::move(response->session->request->streambuf));
              this->read(new_session);
              return;
            }
          }
          else if(this->on_error)
            this->on_error(response->session->request, ec);
        });
      });

      try {
        resource_function(response, session->request);
      }
      catch(const std::exception &) {
        if(on_error)
          on_error(session->request, make_error_code::make_error_code(errc::operation_canceled));
        return;
      }
    }
  };

  template <class socket_type>
  class Server : public ServerBase<socket_type> {};

  using HTTP = asio::ip::tcp::socket;

  template <>
  class Server<HTTP> : public ServerBase<HTTP> {
  public:
    /// Constructs a server object.
    Server() noexcept : ServerBase<HTTP>::ServerBase(80) {}

  protected:
    void accept() override {
      auto connection = create_connection(*io_service);

      acceptor->async_accept(*connection->socket, [this, connection](const error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if(!lock)
          return;

        // Immediately start accepting a new connection (unless io_service has been stopped)
        if(ec != error::operation_aborted)
          this->accept();

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if(!ec) {
          if(!this->admit_connection(connection)) {
            connection->close();  // VipleStream §HTTP-LIMIT
            return;
          }
          asio::ip::tcp::no_delay option(true);
          error_code ec;
          session->connection->socket->set_option(option, ec);

          this->read(session);
        }
        else if(this->on_error)
          this->on_error(session->request, ec);
      });
    }
  };
} // namespace SimpleWeb

#endif /* SIMPLE_WEB_SERVER_HTTP_HPP */
