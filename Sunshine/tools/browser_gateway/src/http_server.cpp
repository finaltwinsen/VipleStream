/**
 * @file http_server.cpp
 */
#include "http_server.h"

#include "admission.h"
#include "http_rules.h"
#include "keep_direct.h"
#include "login_table.h"
#include "log.h"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <map>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gw {
  namespace {
    namespace net = boost::asio;
    namespace ssl = net::ssl;
    namespace beast = boost::beast;
    namespace http = beast::http;
    using tcp = net::ip::tcp;
    using json = nlohmann::json;

    constexpr size_t max_header = 16 * 1024;
    constexpr size_t max_body = 4 * 1024;
    /**
     * §REVIEW-1223 R1-H1：讀取緩衝加上上限，一個要求從頭到尾收的位元組（含分塊傳輸的框架）也加上上限。
     *
     * 緩衝要比 max_header 大，標頭太大時才回得出 431。總量：HTTP 48 條 ×（這 24 KB＋解析後的 20 KB＋TLS 約 40 KB）約 4 MB，
     * WebSocket 16 條 × 260 KB 也是約 4 MB。
     */
    constexpr size_t max_buffered = max_header + max_body + 4 * 1024;
    constexpr size_t max_request = 64 * 1024;
    constexpr size_t max_probe = 4 * 1024;  ///< 分辨 TLS 與明文只要前幾個位元組
    constexpr size_t max_asset = 8 * 1024 * 1024;
    constexpr size_t max_art_cache = 64;
    constexpr auto handshake_timeout = std::chrono::seconds {10};
    constexpr auto idle_timeout = std::chrono::seconds {15};
    constexpr auto work_timeout = std::chrono::seconds {30};
    constexpr auto revoke_retry = std::chrono::seconds {5};
    constexpr uint64_t otp_state_ttl_ms = 2000;  ///< 驗證器狀態問一次用多久；開一次清單頁有好幾個要求，不必每個都問
    constexpr const char *cookie_name = "__Host-viple";
    constexpr const char *login_cookie_name = "__Host-viple-login";  ///< 沒有 Max-Age：瀏覽器整個關掉就沒了

    using request_t = http::request<http::string_body>;
    using response_t = http::response<http::string_body>;
    using reply_fn_t = std::function<void(response_t)>;

    std::string_view sv(beast::string_view s) {
      return {s.data(), s.size()};
    }

    struct asset_t {
      std::string content;
      std::string type;
      std::string tag;
    };
  }  // namespace

  struct http_server_t::impl_t: std::enable_shared_from_this<impl_t> {
    impl_t(net::io_context &context, const config_t &c, auth_t &a, const host_client_t &h, controller_t &s):
        io {context},
        config {c},
        auth {a},
        host {h},
        controller {s},
        acceptor {context},
        revoke_timer {context},
        keep_direct_timer {context},
        workers {2} {
    }

    net::io_context &io;
    const config_t &config;
    auth_t &auth;
    const host_client_t &host;
    controller_t &controller;
    tcp::acceptor acceptor;
    net::steady_timer revoke_timer;
    net::steady_timer keep_direct_timer;
    net::thread_pool workers;  ///< 對 server 的 HTTP 是同步的，不能卡住主執行緒
    std::shared_ptr<ssl::context> tls;  ///< 換憑證時整個換掉；已經連著的繼續用舊的
    admission_t admission;
    uint64_t refused_at {};
    bool stopped {};
    uint64_t next_http_connection {1};
    std::map<uint64_t, std::string> http_connections;  ///< 目前連著的 HTTP 連線（清單頁等）的 Tailscale 位址；key＝連線編號
    keep_direct::plan_t keep_direct_plan;  ///< §TS-ALWAYS：哪些位址要請主機打洞、下一次何時叫
    bool keep_direct_unsupported {};
    bool keep_direct_logged {};
    std::optional<uint64_t> keep_direct_armed_for;  ///< 已排的計時器是為了哪個時刻；避免重複 cancel／arm
    login_table_t logins;
    otp_state_e otp_state {otp_state_e::unknown};
    uint64_t otp_state_at {};
    std::vector<std::function<void(otp_state_e)>> otp_state_waiters;
    std::string host_name;
    std::map<int, std::string> art_cache;
    /// 啟動時就全部讀進來並算好 ETag：不用登入就能要這些檔，每次都讀檔算雜湊的話，灌要求就能拖住影音那條執行緒
    std::map<std::string, asset_t, std::less<>> assets;
    /// 這一份靜態檔的內容版本（含主機版本與每一檔的內容）；帶在 /v/<版本>/... 的長期快取網址裡
    std::string assets_version;

    void load_assets() {
      struct raw_t {
        std::string content;
        std::string type;
      };
      std::map<std::string, raw_t, std::less<>> raw;
      std::error_code ec;
      const auto &root = config.assets_dir;
      for (std::filesystem::recursive_directory_iterator it {root, ec}, end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().lexically_relative(root).generic_u8string();
        const std::string relative {name.begin(), name.end()};
        if (rules::static_path("/" + relative) != relative) {
          continue;
        }
        if (auto content = read_file(it->path(), max_asset)) {
          raw[relative] = {std::move(*content), std::string {rules::mime_type(relative)}};
        }
      }
      if (!raw.contains("index.html")) {
        throw config_error_t {"assetsDir has no index.html"};
      }
      std::string material = config.version;
      material.push_back('\0');
      for (const auto &[relative, a] : raw) {
        material += relative;
        material.push_back('\0');
        material += sha256_hex(a.content);
        material.push_back('\n');
      }
      assets_version = sha256_hex(material).substr(0, 16);
      const auto is_asset = [&raw](std::string_view name) {
        return raw.contains(std::string {name});
      };
      for (auto &[relative, a] : raw) {
        std::string content = std::move(a.content);
        // 模組的相對 import 跟著模組自己的 /v/<版本>/ 網址走；只有入口 HTML 的連結與相容版頁面直接寫死字串的靜態檔要改
        if (relative.ends_with(".html")) {
          content = rules::versioned_html(content, assets_version, is_asset);
        } else if (relative == "compat.js") {
          content = rules::versioned_compat_js(content, assets_version);
        }
        auto tag = "\"" + sha256_hex(content).substr(0, 24) + "\"";
        assets[relative] = {std::move(content), std::move(a.type), std::move(tag)};
      }
    }

    // ── 憑證 ───────────────────────────────────────────────────────────────

    static std::shared_ptr<ssl::context> make_tls(const std::string &cert, const std::string &key) {
      auto ctx = std::make_shared<ssl::context>(ssl::context::tls_server);
      ctx->set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
      SSL_CTX_set_min_proto_version(ctx->native_handle(), TLS1_2_VERSION);
      boost::system::error_code ec;
      // 有密碼的私鑰要直接失敗：不設的話 OpenSSL 會在主控台或 stdin 問密碼，卡住整個閘道
      ctx->set_password_callback([](std::size_t, ssl::context::password_purpose) {
        return std::string {};
      }, ec);
      ctx->use_certificate_chain(net::buffer(cert), ec);
      if (!ec) {
        ctx->use_private_key(net::buffer(key), ssl::context::pem, ec);
      }
      if (ec || SSL_CTX_check_private_key(ctx->native_handle()) != 1) {
        throw config_error_t {"the TLS certificate and key are not usable"};
      }
      return ctx;
    }

    // ── 接受連線 ───────────────────────────────────────────────────────────

    void listen() {
      net::ip::address address = config.ipv4_only ? net::ip::address {net::ip::address_v4::any()} : net::ip::address {net::ip::address_v6::any()};
      if (!config.bind_address.empty()) {
        boost::system::error_code ec;
        address = net::ip::make_address(config.bind_address, ec);
        if (ec) {
          throw config_error_t {"bindAddress is not an IP address"};
        }
      }
      const auto open = [this](const net::ip::address &a) {
        const tcp::endpoint ep {a, config.port};
        acceptor.open(ep.protocol());
        if (a.is_v6() && a.is_unspecified()) {
          acceptor.set_option(net::ip::v6_only {false});
        }
#ifndef _WIN32
        // Windows 的同名選項意思不同：會讓別的程式搶走這個埠
        acceptor.set_option(net::socket_base::reuse_address {true});
#endif
        acceptor.bind(ep);
        acceptor.listen();
      };
      try {
        open(address);
      } catch (const boost::system::system_error &) {
        if (!address.is_v6() || !config.bind_address.empty()) {
          throw;
        }
        // 系統關掉 IPv6 時還是要能用
        boost::system::error_code ignore;
        acceptor.close(ignore);
        open(net::ip::address_v4::any());
      }
      accept();
    }

    void accept() {
      acceptor.async_accept([self = shared_from_this()](boost::system::error_code ec, tcp::socket socket) {
        if (self->stopped || ec == net::error::operation_aborted) {
          return;
        }
        if (ec) {
          // 檔案代碼用完之類的：馬上再試會空轉
          auto pause = std::make_shared<net::steady_timer>(self->io, std::chrono::milliseconds {200});
          pause->async_wait([self, pause](boost::system::error_code) {
            self->accept();
          });
          return;
        }
        self->serve(std::move(socket));
        self->accept();
      });
    }

    /// 被擋下來的只記數量，一分鐘最多一行：這種 log 自己不能變成被灌爆的東西
    void log_refused() {
      if (const auto now = now_ms(); refused_at == 0 || now - refused_at >= 60000) {
        refused_at = now;
        log::print(log::warning, "[http] connection limits reached; {} refused so far", admission.refused);
      }
    }

    // ── §TS-ALWAYS：請主機對 Tailscale 瀏覽器位址走 keep_direct ────────────────

    uint64_t new_http_connection_id() {
      return next_http_connection++;
    }

    /// HTTP 連線（清單頁等）收到要求時記下它的位址；經過代理或不是 100.64/10 的留空／移除
    void note_http_address(uint64_t id, const std::string &address) {
      if (stopped || keep_direct_unsupported) {
        return;
      }
      if (!keep_direct::is_tailscale_ipv4(address)) {
        if (http_connections.erase(id) > 0) {
          refresh_keep_direct();
        }
        return;
      }
      const auto it = http_connections.find(id);
      if (it != http_connections.end() && it->second == address) {
        return;
      }
      http_connections[id] = address;
      refresh_keep_direct();
    }

    void drop_http_address(uint64_t id) {
      if (http_connections.erase(id) > 0) {
        refresh_keep_direct();
      }
    }

    std::vector<std::string> keep_direct_addresses() const {
      std::vector<std::string> addresses;
      addresses.reserve(http_connections.size() + 16);
      for (const auto &[id, address] : http_connections) {
        addresses.push_back(address);
      }
      auto ws = controller.connection_addresses();
      for (auto &address : ws) {
        addresses.push_back(std::move(address));
      }
      return addresses;
    }

    /// 重新整理目前要監看的位址；沒有符合的連線時計時器會取消，不再排下一次醒來
    void refresh_keep_direct() {
      if (stopped) {
        return;
      }
      if (!keep_direct_unsupported) {
        keep_direct_plan.update(keep_direct_addresses(), now_ms());
      }
      sync_keep_direct_timer();
    }

    void sync_keep_direct_timer() {
      const auto due = (stopped || keep_direct_unsupported) ? std::optional<uint64_t> {} : keep_direct_plan.next_ms();
      if (!due) {
        if (keep_direct_armed_for) {
          keep_direct_armed_for.reset();
          keep_direct_timer.cancel();
        }
        return;
      }
      if (keep_direct_armed_for && *keep_direct_armed_for == *due) {
        return;
      }
      const auto now = now_ms();
      keep_direct_armed_for = *due;
      keep_direct_timer.expires_after(std::chrono::milliseconds {*due > now ? *due - now : 0});
      keep_direct_timer.async_wait([self = shared_from_this()](boost::system::error_code ec) {
        if (ec) {
          return;
        }
        self->keep_direct_armed_for.reset();
        self->keep_direct_tick();
      });
    }

    void keep_direct_tick() {
      if (stopped || keep_direct_unsupported) {
        return;
      }
      const auto now = now_ms();
      keep_direct_plan.update(keep_direct_addresses(), now);
      const auto due = keep_direct_plan.due(now);
      if (!due.empty()) {
        if (!keep_direct_logged) {
          keep_direct_logged = true;
          log::print(log::info, "[session] asking the host to keep the Tailscale path direct");
        }
        for (const auto &address : due) {
          net::post(workers, [self = shared_from_this(), address]() {
            const int status = self->host.keep_direct(address);
            net::post(self->io, [self, address, status]() {
              if (!self->stopped) {
                self->keep_direct_done(address, status);
              }
            });
          });
        }
      }
      sync_keep_direct_timer();
    }

    void keep_direct_done(const std::string &address, int status) {
      keep_direct_plan.finished(address);
      if (status == 404 || status == 405) {
        // 舊主機沒有這個端點：這次啟動的 server 不會有，別再每 3 秒問一次
        keep_direct_unsupported = true;
        keep_direct_plan.clear();
        refresh_keep_direct();
      }
    }

    void serve(tcp::socket socket);

    // ── 要求 ───────────────────────────────────────────────────────────────

    static response_t make(http::status status, std::string body = {}, std::string_view type = "text/plain; charset=utf-8") {
      response_t r {status, 11};
      if (!body.empty()) {
        r.set(http::field::content_type, beast::string_view {type.data(), type.size()});
      }
      r.body() = std::move(body);
      r.set(http::field::cache_control, "no-store");
      return r;
    }

    static response_t make_json(http::status status, const json &j) {
      return make(status, j.dump(-1, ' ', false, json::error_handler_t::replace), "application/json; charset=utf-8");
    }

    // ── 驗證器登入 ─────────────────────────────────────────────────────────

    /// 問 server 目前要不要輸入 6 位數。問不到時沿用上次的答案（server 不在時什麼也開不了）；從來沒問到過就是 unknown
    void with_otp_state(std::function<void(otp_state_e)> then) {
      if (otp_state != otp_state_e::unknown && now_ms() < otp_state_at + otp_state_ttl_ms) {
        return then(otp_state);
      }
      otp_state_waiters.push_back(std::move(then));
      if (otp_state_waiters.size() > 1) {
        return;  // 已經有人去問了
      }
      offload(
        [this] {
          return host.otp_state();
        },
        [this](otp_state_e s) {
          if (s != otp_state_e::unknown) {
            otp_state = s;
            otp_state_at = now_ms();
          }
          if (otp_state == otp_state_e::off) {
            logins.clear();  // 停用之後再啟用，要重新輸入
          }
          for (auto &w : std::exchange(otp_state_waiters, {})) {
            w(otp_state);
          }
        }
      );
    }

    /**
     * @brief 這個已配對的瀏覽器現在能不能用。
     *
     * refused 是空的才可以；可以的話 device.login 會填好。403 {"error":"otp"}＝要輸入 6 位數（401 是沒有配對，兩個不同）。
     */
    void admit(const request_t &req, device_t device, std::function<void(device_t, std::optional<response_t> refused)> then) {
      const auto token = rules::cookie_value(sv(req[http::field::cookie]), login_cookie_name);
      with_otp_state([this, device = std::move(device), token = std::string {token.value_or("")}, then = std::move(then)](otp_state_e s) mutable {
        if (s == otp_state_e::off) {
          return then(std::move(device), std::nullopt);
        }
        if (s == otp_state_e::unknown) {
          return then(std::move(device), make_json(http::status::service_unavailable, {{"error", "host"}}));
        }
        device.login = logins.use(token, device.id, now_ms());
        if (device.login.empty()) {
          return then(std::move(device), make_json(http::status::forbidden, {{"error", "otp"}}));
        }
        then(std::move(device), std::nullopt);
      });
    }

    void enter_code(const request_t &req, const device_t &device, const net::ip::address &peer, reply_fn_t reply) {
      const auto body = json::parse(req.body(), nullptr, false);
      const auto it = body.is_object() ? body.find("code") : body.end();
      if (!body.is_object() || it == body.end() || !it->is_string() || !auth_t::is_otp(it->get_ref<const std::string &>())) {
        return reply(make_json(http::status::bad_request, {{"error", "invalid"}}));
      }
      const auto code = it->get<std::string>();
      const auto source = client_source(peer, last_header(req, "X-Forwarded-For"), last_header(req, "CF-Connecting-IP"));
      with_otp_state([this, code, source, device, reply = std::move(reply)](otp_state_e s) {
        if (s == otp_state_e::off) {
          return reply(make(http::status::no_content));  // 剛剛停用了：不用輸入
        }
        if (s == otp_state_e::unknown) {
          return reply(make_json(http::status::service_unavailable, {{"error", "host"}}));
        }
        if (s == otp_state_e::locked) {
          return reply(make_json(http::status::locked, {{"error", "locked"}}));
        }
        if (auth.admit_otp(unix_seconds(), source) != auth_t::pair_result_e::ok) {
          return reply(make_json(http::status::too_many_requests, {{"error", "rate"}}));
        }
        offload(
          [this, code] {
            return host.verify_otp(code);
          },
          [this, device, reply](bool ok) {
            if (!ok || !auth.exists(device.id)) {
              otp_state_at = 0;  // 這一次可能剛好錯滿次數而鎖住：下一次重新問
              log::print(log::info, "[login] browser {}... entered a wrong code", device.id.substr(0, 4));
              return reply(make_json(http::status::forbidden, {{"error", "invalid"}}));
            }
            log::print(log::info, "[login] browser {}... signed in", device.id.substr(0, 4));
            auto r = make(http::status::no_content);
            r.set(http::field::set_cookie, std::string {login_cookie_name} + "=" + logins.create(device.id, now_ms()) + "; Path=/; Secure; HttpOnly; SameSite=Strict");
            reply(std::move(r));
          }
        );
      });
    }

    std::optional<device_t> login(const request_t &req) {
      const auto value = rules::cookie_value(sv(req[http::field::cookie]), cookie_name);
      return value ? auth.authenticate(*value, unix_seconds()) : std::nullopt;
    }

    static bool same_origin(const request_t &req, const net::ip::address &peer) {
      const bool local = is_loopback(peer) && req.count("X-Forwarded-Proto") == 0;
      return rules::origin_matches(sv(req[http::field::origin]), sv(req[http::field::host]), sv(req["X-Forwarded-Host"]), local);
    }

    /// 登出時檔案刪不掉的：隔一陣子再刪，免得閘道重啟之後又認得它
    void retry_revoked() {
      revoke_timer.expires_after(revoke_retry);
      revoke_timer.async_wait([self = shared_from_this()](boost::system::error_code ec) {
        if (!ec && !self->stopped && !self->auth.retry_revoked()) {
          self->retry_revoked();
        }
      });
    }

    /// 在工作執行緒跑 work，結果回主執行緒交給 done
    template<class Work, class Done>
    void offload(Work work, Done done) {
      net::post(workers, [self = shared_from_this(), work = std::move(work), done = std::move(done)]() mutable {
        auto result = std::make_shared<decltype(work())>(work());
        net::post(self->io, [self, result, done = std::move(done)]() mutable {
          done(std::move(*result));
        });
      });
    }

    /// peer＝連線的對端；代理加的標頭要不要信由 client_source 決定
    void handle(const request_t &req, const std::optional<device_t> &device, const net::ip::address &peer, reply_fn_t reply) {
      const std::string_view target = sv(req.target());
      const std::string path {target.substr(0, target.find('?'))};
      const auto method = req.method();
      const bool read = method == http::verb::get || method == http::verb::head;
      const auto not_allowed = [&] {
        reply(make(http::status::method_not_allowed));
      };

      if (!path.starts_with("/api/")) {
        return read ? reply(static_file(req, path)) : not_allowed();
      }
      if (method == http::verb::post) {
        if (!same_origin(req, peer) && !rules::own_page_without_origin(req.count(http::field::origin) > 0, sv(req["X-Viple-Page"]))) {
          return reply(make(http::status::forbidden));
        }
        if (path == "/api/pair") {
          return pair(req, peer, std::move(reply));
        }
        if (path == "/api/login") {
          return device ? enter_code(req, *device, peer, std::move(reply)) : reply(make(http::status::unauthorized));
        }
        if (path == "/api/logout") {
          if (!device) {
            return reply(make(http::status::unauthorized));
          }
          const bool removed = auth.revoke(device->id);
          logins.drop_device(device->id);
          controller.drop_device(device->id);
          if (removed) {
            log::print(log::info, "[auth] browser {}... logged out", device->id.substr(0, 4));
          } else {
            log::print(log::warning, "[auth] browser {}... logged out, but its file cannot be deleted yet; retrying", device->id.substr(0, 4));
            retry_revoked();
          }
          // 刪不掉也清 cookie：它已經不能用了，留著只會讓頁面一直以為還登入著
          auto r = removed ? make(http::status::no_content) : make_json(http::status::internal_server_error, {{"error", "storage"}});
          r.set(http::field::set_cookie, std::string {cookie_name} + "=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0");
          return reply(std::move(r));
        }
        return reply(make(http::status::not_found));
      }
      if (!read) {
        return not_allowed();
      }
      if (!device) {
        return reply(make(http::status::unauthorized));
      }
      admit(req, *device, [this, path, reply = std::move(reply)](device_t allowed, std::optional<response_t> refused) mutable {
        refused ? reply(std::move(*refused)) : read_api(path, allowed, std::move(reply));
      });
    }

    /// 配對過、該輸入的 6 位數也輸入過了
    void read_api(const std::string &path, const device_t &device, reply_fn_t reply) {
      if (path == "/api/me") {
        return me(device, std::move(reply));
      }
      if (path == "/api/apps") {
        offload(
          [this] {
            return host.app_list();
          },
          [reply](std::optional<std::vector<app_t>> apps) {
            if (!apps) {
              return reply(make(http::status::bad_gateway));
            }
            auto list = json::array();
            for (const auto &a : *apps) {
              json item = {{"id", a.id}, {"title", a.title}};
              if (!a.source.empty()) {
                item["source"] = a.source;
              }
              if (a.last_played > 0) {
                item["lastPlayed"] = a.last_played;
              }
              if (a.playtime > 0) {
                item["playtime"] = a.playtime;
              }
              if (!a.aliases.empty()) {  // §LOCNAMES：有別名才多一個欄位（只有名稱字串，舊頁面無視這個欄位）
                item["aliases"] = a.aliases;
              }
              list.push_back(std::move(item));
            }
            reply(make_json(http::status::ok, list));
          }
        );
        return;
      }
      if (const auto id = rules::art_id(path)) {
        return art(*id, std::move(reply));
      }
      reply(make(http::status::not_found));
    }

    static std::string_view last_header(const request_t &req, std::string_view name) {
      std::string_view value;
      // 有些代理是另外加一行而不是接在後面：要的是最後一行
      const auto [first, last] = req.equal_range(beast::string_view {name.data(), name.size()});
      for (auto it = first; it != last; ++it) {
        value = sv(it->value());
      }
      return value;
    }

    void pair(const request_t &req, const net::ip::address &peer, reply_fn_t reply) {
      const auto body = json::parse(req.body(), nullptr, false);
      const auto field = [&](const char *name) -> std::string {
        if (!body.is_object()) {
          return {};
        }
        const auto it = body.find(name);
        return it != body.end() && it->is_string() ? it->get<std::string>() : std::string {};
      };
      const auto code = field("code");
      const auto name = clean_name(field("name"), 64, "Browser");
      const auto source = client_source(peer, last_header(req, "X-Forwarded-For"), last_header(req, "CF-Connecting-IP"));
      // 驗證器的 6 位數不能拿來配對，在這裡就是格式不對
      reply(pair_response(auth.pair(code, name, unix_seconds(), source)));
    }

    static response_t pair_response(const auth_t::pair_t &r) {
      switch (r.result) {
        case auth_t::pair_result_e::ok:
          {
            auto res = make(http::status::no_content);
            res.set(http::field::set_cookie, std::string {cookie_name} + "=" + r.cookie + "; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=31536000");
            return res;
          }
        case auth_t::pair_result_e::bad_request:
          return make_json(http::status::bad_request, {{"error", "invalid"}});
        case auth_t::pair_result_e::rate_limited:
          return make_json(http::status::too_many_requests, {{"error", "rate"}});
        case auth_t::pair_result_e::invalid:
          return make_json(http::status::forbidden, {{"error", "invalid"}});
        default:
          return make_json(http::status::internal_server_error, {{"error", "storage"}});
      }
    }

    void me(const device_t &device, reply_fn_t reply) {
      offload(
        [this] {
          return host.server_info();
        },
        [this, device, reply](std::optional<server_info_t> info) {
          json busy;
          if (const auto name = controller.viewer_name(device.id)) {
            busy = {{"owner", *name}};
          } else if (info && info->current_app != 0 && info->has_owner && !info->owned) {
            busy = {{"owner", info->owner_name}};
          }
          if (info) {
            host_name = info->hostname;
          }
          json about = {{"name", host_name}, {"version", config.version}};
          if (info && info->display_w > 0) {
            about["display"] = {{"w", info->display_w}, {"h", info->display_h}, {"hz", info->display_hz}};
          }
          if (info && info->soft_encoder) {
            about["soft"] = true;
          }
          if (info && (info->mouse_off || info->keys_off || info->pad_off)) {
            auto &off = about["off"] = json::array();
            if (info->mouse_off) {
              off.push_back("mouse");
            }
            if (info->keys_off) {
              off.push_back("keys");
            }
            if (info->pad_off) {
              off.push_back("pad");
            }
          }
          // server 暫時不回應時照樣回 200：使用者已經登入，叫他重新配對是錯的
          json out = {{"device", {{"name", device.name}}}, {"host", about}, {"busy", busy}};
          if (!device.login.empty()) {
            out["login"] = true;  // 這台主機要驗證碼：新開的分頁自己先問一次（頁面的 login.js）
          }
          reply(make_json(http::status::ok, out));
        }
      );
    }

    static response_t art_response(const std::string &image) {
      auto r = make(http::status::ok, image, image_type(image));
      r.set(http::field::cache_control, "private, max-age=86400");
      return r;
    }

    void art(int id, reply_fn_t reply) {
      if (const auto it = art_cache.find(id); it != art_cache.end()) {
        return reply(art_response(it->second));
      }
      offload(
        [this, id] {
          return host.app_art(id);
        },
        [this, id, reply](std::optional<std::string> image) {
          if (!image) {
            return reply(make(http::status::not_found));
          }
          auto r = art_response(*image);
          if (image->size() <= 1024 * 1024) {
            if (art_cache.size() >= max_art_cache) {
              art_cache.erase(art_cache.begin());
            }
            art_cache[id] = std::move(*image);
          }
          reply(std::move(r));
        }
      );
    }

    static response_t asset_response(const request_t &req, const asset_t &asset, std::string_view cache_control) {
      const bool fresh = rules::etag_matches(sv(req[http::field::if_none_match]), asset.tag);
      auto r = make(fresh ? http::status::not_modified : http::status::ok, fresh ? std::string {} : asset.content, asset.type);
      r.set(http::field::etag, asset.tag);
      r.set(http::field::cache_control, cache_control);
      return r;
    }

    static response_t redirect_to(std::string location) {
      auto r = make(http::status::temporary_redirect);
      r.set(http::field::location, std::move(location));
      return r;
    }

    response_t static_file(const request_t &req, const std::string &path) {
      if (const auto v = rules::split_versioned_path(path)) {
        const auto it = assets.find(v->relative);
        if (it == assets.end()) {
          return make(http::status::not_found);
        }
        // 入口頁一定要從根目錄重新驗證；擺在 /v/… 底下會讓頁面自己的相對 api/… 網址解析錯
        if (v->relative.ends_with(".html")) {
          return redirect_to(rules::climb(v->relative, 2) + v->relative);
        }
        if (v->version != assets_version) {
          // 升級後舊頁面來要舊版本的檔案：轉到現在這一版，不讓它卡在 404
          return redirect_to(rules::climb(v->relative, 1) + assets_version + "/" + v->relative);
        }
        return asset_response(req, it->second, "public, max-age=31536000, immutable");
      }
      const auto relative = rules::static_path(path);
      if (!relative) {
        return make(http::status::not_found);
      }
      const auto it = assets.find(*relative);
      if (it == assets.end()) {
        return make(http::status::not_found);
      }
      if (!relative->ends_with(".html")) {
        // 沒帶版本的舊網址（升級前就開著的分頁、或直接打的檔名）也轉到現在這一版
        return redirect_to(rules::climb(*relative, 0) + "v/" + assets_version + "/" + *relative);
      }
      // 入口頁每次都要重新驗證；內容沒變回 304，換版時 ETag 跟著版本變
      return asset_response(req, it->second, "no-cache");
    }

    static std::string_view public_host(const request_t &req) {
      return rules::public_host(sv(req[http::field::host]), sv(req["X-Forwarded-Host"]));
    }

    static void decorate(const request_t &req, response_t &r) {
      std::string csp =
        "default-src 'none'; script-src 'self'; worker-src 'self'; style-src 'self'; font-src 'self'; manifest-src 'self'; "
        "img-src 'self' data: blob:; media-src 'self' blob:; connect-src 'self'";
      // 舊一點的瀏覽器不把 wss 算進 'self'，明寫這個站自己的
      if (const auto h = public_host(req); rules::valid_host(h)) {
        csp += " wss://" + std::string {h};
      }
      csp += "; base-uri 'none'; form-action 'self'; frame-ancestors 'none'";
      r.set("Content-Security-Policy", csp);
      r.set("X-Content-Type-Options", "nosniff");
      r.set("Referrer-Policy", "no-referrer");
      r.set("X-Frame-Options", "DENY");
      r.set("Cross-Origin-Resource-Policy", "same-origin");
      r.set("Cross-Origin-Opener-Policy", "same-origin");
      r.version(req.version());
      const auto size = r.body().size();
      if (r.result() != http::status::no_content && r.result() != http::status::not_modified) {
        r.content_length(size);
      }
      if (req.method() == http::verb::head) {
        r.body().clear();
      }
    }
  };

  /// 一條 HTTP 連線（TLS 或明文）
  template<class Stream>
  class http_session_t: public std::enable_shared_from_this<http_session_t<Stream>> {
  public:
    http_session_t(std::shared_ptr<http_server_t::impl_t> server, Stream s, beast::flat_buffer already, std::shared_ptr<admission_t::slot_t> connection_slot, net::ip::address remote):
        srv {std::move(server)},
        stream {std::move(s)},
        buffer {std::move(already)},
        slot {std::move(connection_slot)},
        peer {std::move(remote)} {
      buffer.max_size(max_buffered);
      http_connection = srv->new_http_connection_id();
    }

    ~http_session_t() {
      srv->drop_http_address(http_connection);
    }

    void start() {
      slot->cut = [weak = this->weak_from_this()] {
        if (const auto self = weak.lock()) {
          beast::get_lowest_layer(self->stream).close();
        }
      };
      if constexpr (secure) {
        stream.async_handshake(ssl::stream_base::server, buffer.data(), [self = this->shared_from_this()](beast::error_code ec, size_t used) {
          if (ec) {
            log::print(log::debug, "[http] TLS handshake failed");
            return;
          }
          self->buffer.consume(used);
          self->read(handshake_timeout);
        });
      } else {
        read(handshake_timeout);
      }
    }

  private:
    static constexpr bool secure = !std::is_same_v<Stream, plain_stream_t>;

    /// 逾時是「整個要求收完」的期限，慢慢一個位元組一個位元組送的也會到期
    void read(std::chrono::seconds limit) {
      parser.emplace();
      parser->header_limit(max_header);
      parser->body_limit(max_body);
      received = 0;
      beast::get_lowest_layer(stream).expires_after(limit);
      read_more();
    }

    /// 一次解析一段（標頭、一個分塊…），才數得到總共收了多少。期限在 read 設定，不會因為多讀幾次而延長
    void read_more() {
      http::async_read_some(stream, buffer, *parser, [self = this->shared_from_this()](beast::error_code ec, size_t used) {
        self->received += used;
        if (!ec && !self->parser->is_done()) {
          if (self->received <= max_request) {
            return self->read_more();
          }
          ec = http::error::body_limit;
        }
        self->on_read(ec);
      });
    }

    void on_read(beast::error_code ec) {
      if (ec == http::error::end_of_stream) {
        return finish();
      }
      if (ec == http::error::header_limit || ec == http::error::body_limit) {
        req = {};
        const auto status = ec == http::error::body_limit ? http::status::payload_too_large : http::status::request_header_fields_too_large;
        return write(http_server_t::impl_t::make(status), false);
      }
      if (ec) {
        return;
      }
      req = parser->release();
      device = req.count(http::field::cookie) ? srv->login(req) : std::nullopt;
      // §TS-ALWAYS：清單頁也走 HTTP keep-alive 連線；已登入的瀏覽器連線記下它的位址，連線收掉就停
      srv->note_http_address(http_connection, device ? direct_address(peer, req.count("X-Forwarded-For") + req.count("CF-Connecting-IP") + req.count("Forwarded") > 0) : std::string {});
      srv->admission.on_request(*slot, device.has_value(), now_ms());
      beast::get_lowest_layer(stream).expires_after(work_timeout);

      if constexpr (!secure) {
        const bool get = req.method() == http::verb::get || req.method() == http::verb::head;
        // §REVIEW-1223 R1-L4：代理改掉 Host 時，轉址要用瀏覽器看到的那個，不是內部位址
        const auto host = http_server_t::impl_t::public_host(req);
        switch (rules::plain_policy(slot->local, sv(req["X-Forwarded-Proto"]), get, host)) {
          case rules::plain_e::accept:
            break;
          case rules::plain_e::redirect:
            {
              auto r = http_server_t::impl_t::make(http::status::temporary_redirect);
              r.set(http::field::location, "https://" + std::string {host} + std::string {sv(req.target())});
              return write(std::move(r), false);
            }
          case rules::plain_e::reject:
            return write(http_server_t::impl_t::make(http::status::forbidden), false);
        }
      }

      if (boost::beast::websocket::is_upgrade(req)) {
        return upgrade();
      }
      srv->handle(req, device, peer, [self = this->shared_from_this()](response_t r) {
        self->write(std::move(r), self->req.keep_alive());
      });
    }

    void upgrade() {
      const auto target = sv(req.target());
      if (target.substr(0, target.find('?')) != "/api/ws") {
        return write(http_server_t::impl_t::make(http::status::not_found), false);
      }
      if (!device) {
        return write(http_server_t::impl_t::make(http::status::unauthorized), false);
      }
      // 瀏覽器不會替 WebSocket 擋跨站，cookie 會照帶：一定要自己看 Origin
      if (!http_server_t::impl_t::same_origin(req, peer)) {
        return write(http_server_t::impl_t::make(http::status::forbidden), false);
      }
      srv->admit(req, *device, [self = this->shared_from_this()](device_t allowed, std::optional<response_t> refused) {
        refused ? self->write(std::move(*refused), false) : self->open_websocket(std::move(allowed));
      });
    }

    void open_websocket(device_t allowed) {
      auto lease = srv->admission.admit_websocket();
      if (!lease) {
        srv->log_refused();
        return write(http_server_t::impl_t::make(http::status::service_unavailable), false);
      }
      const auto address = direct_address(peer, req.count("X-Forwarded-For") + req.count("CF-Connecting-IP") + req.count("Forwarded") > 0);
      const auto network = client_source(peer, http_server_t::impl_t::last_header(req, "X-Forwarded-For"), http_server_t::impl_t::last_header(req, "CF-Connecting-IP"));
      slot->cut = nullptr;
      slot.reset();  // 從這裡起不佔 HTTP 的名額
      accept_websocket(std::move(stream), std::move(req), std::move(lease), [server = srv, device = std::move(allowed), address, network](std::shared_ptr<ws_link_t> link) {
        if (!server->stopped) {
          server->controller.add_connection(std::move(link), device, address, network);
        }
      });
    }

    void write(response_t r, bool keep_alive) {
      // 沒登入的連線不能靠一直送小要求永遠佔著
      keep_alive = keep_alive && !slot->expired(now_ms());
      r.keep_alive(keep_alive);
      http_server_t::impl_t::decorate(req, r);
      res = std::move(r);
      beast::get_lowest_layer(stream).expires_after(work_timeout);
      http::async_write(stream, res, [self = this->shared_from_this(), keep_alive](beast::error_code ec, size_t) {
        if (ec) {
          return;
        }
        if (!keep_alive || self->srv->stopped) {
          return self->finish();
        }
        self->slot->busy = false;
        self->read(idle_timeout);
      });
    }

    void finish() {
      if constexpr (secure) {
        beast::get_lowest_layer(stream).expires_after(std::chrono::seconds {3});
        stream.async_shutdown([self = this->shared_from_this()](beast::error_code) {});
      } else {
        beast::error_code ec;
        stream.socket().shutdown(tcp::socket::shutdown_send, ec);
      }
    }

    std::shared_ptr<http_server_t::impl_t> srv;
    Stream stream;
    beast::flat_buffer buffer;
    std::shared_ptr<admission_t::slot_t> slot;
    net::ip::address peer;
    uint64_t http_connection {};
    std::optional<device_t> device;
    std::optional<http::request_parser<http::string_body>> parser;
    size_t received {};  ///< 這個要求到目前為止解析掉的位元組
    request_t req;
    response_t res;
  };

  void http_server_t::impl_t::serve(tcp::socket socket) {
    boost::system::error_code ec;
    const auto remote = socket.remote_endpoint(ec);
    if (ec) {
      return;
    }
    auto slot = admission.admit(remote.address(), now_ms());
    if (!slot) {
      log_refused();
      return;  // socket 解構時就關了
    }
    socket.set_option(tcp::no_delay {true}, ec);

    struct probe_t {
      beast::tcp_stream stream;
      beast::flat_buffer buffer;
    };

    auto p = std::make_shared<probe_t>(beast::tcp_stream {std::move(socket)}, beast::flat_buffer {max_probe});
    slot->cut = [weak = std::weak_ptr {p}] {
      if (const auto probe = weak.lock()) {
        probe->stream.close();
      }
    };
    p->stream.expires_after(handshake_timeout);
    beast::async_detect_ssl(p->stream, p->buffer, [self = shared_from_this(), p, slot, peer = remote.address()](beast::error_code err, bool secure) mutable {
      if (err || self->stopped || !slot->cut) {
        return;  // cut 是空的＝剛剛被請走，只是這個結果已經排進佇列
      }
      if (secure) {
        // ssl::context 的 SSL_CTX 有自己的參考計數，換憑證後舊連線不受影響
        std::make_shared<http_session_t<tls_stream_t>>(self, tls_stream_t {std::move(p->stream), *self->tls}, std::move(p->buffer), std::move(slot), peer)->start();
      } else {
        std::make_shared<http_session_t<plain_stream_t>>(self, std::move(p->stream), std::move(p->buffer), std::move(slot), peer)->start();
      }
    });
  }

  http_server_t::http_server_t(net::io_context &io, const config_t &config, auth_t &auth, const host_client_t &host, controller_t &controller):
      impl {std::make_shared<impl_t>(io, config, auth, host, controller)} {
    impl->controller.set_connection_listener([weak = std::weak_ptr<impl_t> {impl}]() {
      if (const auto self = weak.lock()) {
        self->logins.connections(now_ms(), [&](std::string_view login) {
          return self->controller.connected_with(login);
        });
        self->refresh_keep_direct();
      }
    });
  }

  http_server_t::~http_server_t() {
    stop();
    impl->workers.join();
  }

  void http_server_t::start() {
    impl->tls = impl_t::make_tls(impl->config.cert_pem, impl->config.key_pem);
    std::error_code ec;
    if (!std::filesystem::is_directory(impl->config.assets_dir, ec)) {
      throw config_error_t {"assetsDir does not exist"};
    }
    impl->load_assets();
    impl->listen();
  }

  void http_server_t::set_certificate(const certificate_t &c) {
    try {
      impl->tls = impl_t::make_tls(c.cert_pem, c.key_pem);
      log::print(log::info, "[http] TLS certificate reloaded");
    } catch (const std::exception &) {
      // 可能只寫了一半：先用舊的，檔案時間再變時 server 會再送一次
      log::print(log::warning, "[http] the new TLS certificate is not usable yet; keeping the old one");
    }
  }

  void http_server_t::stop() {
    impl->stopped = true;
    boost::system::error_code ec;
    impl->acceptor.close(ec);
    impl->revoke_timer.cancel();
    impl->keep_direct_timer.cancel();
    impl->keep_direct_armed_for.reset();
    impl->keep_direct_plan.clear();
    impl->workers.stop();
  }

  uint16_t http_server_t::port() const {
    boost::system::error_code ec;
    return impl->acceptor.local_endpoint(ec).port();
  }
}  // namespace gw
