// POST /api/pair 走哪一條路：6 位數問 server、8 位數自己比。另外測收要求的上限、轉址、快取與登出。
// 正式的 http_server 加一個假的主機，只用 127.0.0.1
#include "check.h"
#include "http_server.h"
#include "log.h"

#include <atomic>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/http.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <thread>

#ifndef _WIN32
  #include <unistd.h>
#endif

namespace gw {
  // 配對用不到場次主控：空的就好，不必連結 WebRTC
  controller_t::controller_t(boost::asio::io_context &c, stream_backend_t &b, auth_t &a, rtc_config_t r, timer_resolution_t *t):
      io {c},
      backend {b},
      auth {a},
      rtc_config {std::move(r)},
      timer {c},
      inputs {b},
      timer_resolution {t} {
  }

  controller_t::~controller_t() = default;

  void controller_t::add_connection(std::shared_ptr<ws_link_t>, device_t, std::string, std::string) {
  }

  std::optional<std::string> controller_t::viewer_name(std::string_view) const {
    return std::nullopt;
  }

  void controller_t::drop_device(std::string_view) {
  }

  struct rtc_peer_t::impl_t {};

  rtc_peer_t::~rtc_peer_t() = default;
}  // namespace gw

using namespace gw;
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace fs = std::filesystem;
using asio::ip::tcp;

namespace {
  std::string pem(const std::function<void(BIO *)> &write) {
    BIO *b = BIO_new(BIO_s_mem());
    write(b);
    char *data = nullptr;
    const auto n = BIO_get_mem_data(b, &data);
    std::string s {data, static_cast<size_t>(n)};
    BIO_free(b);
    return s;
  }

  void make_certificate(config_t &c) {
    EVP_PKEY *key = EVP_EC_gen("P-256");
    X509 *cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, key);
    X509_sign(cert, key, EVP_sha256());
    c.cert_pem = pem([&](BIO *b) {
      PEM_write_bio_X509(b, cert);
    });
    c.key_pem = pem([&](BIO *b) {
      PEM_write_bio_PrivateKey(b, key, nullptr, nullptr, 0, nullptr, nullptr);
    });
    X509_free(cert);
    EVP_PKEY_free(key);
  }

  /// 假的主機：answer 是空的就不回應、直接關掉
  struct fake_host_t {
    asio::io_context io;
    tcp::acceptor acceptor {io, tcp::endpoint {asio::ip::address_v4::loopback(), 0}};
    std::string answer;
    std::atomic<int> asked {0};
    std::string last;
    std::thread thread {[this] {
      for (;;) {
        tcp::socket s {io};
        boost::system::error_code ec;
        acceptor.accept(s, ec);
        std::string req;
        asio::read_until(s, asio::dynamic_buffer(req), "\r\n\r\n", ec);
        if (ec || req.starts_with("QUIT")) {
          return;
        }
        last = req;
        ++asked;
        if (!answer.empty()) {
          asio::write(s, asio::buffer("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(answer.size()) + "\r\n\r\n" + answer), ec);
        }
      }
    }};

    uint16_t port() const {
      return acceptor.local_endpoint().port();
    }

    ~fake_host_t() {
      tcp::socket s {io};
      boost::system::error_code ec;
      s.connect({asio::ip::address_v4::loopback(), port()}, ec);
      asio::write(s, asio::buffer(std::string {"QUIT\r\n\r\n"}), ec);
      thread.join();
    }
  };

  struct answer_t {
    int status {};
    std::string body;
    std::string cookie;
    int ms {};
  };

  answer_t post_pair(uint16_t port, const std::string &code) {
    asio::io_context io;
    tcp::socket s {io};
    s.connect({asio::ip::address_v4::loopback(), port});
    http::request<http::string_body> req {http::verb::post, "/api/pair", 11};
    const auto host = "localhost:" + std::to_string(port);
    req.set(http::field::host, host);
    req.set(http::field::origin, "http://" + host);
    req.set(http::field::connection, "close");
    req.set("X-Forwarded-For", "203.0.113.5");  // 本機直接來的不分來源，裝成反向代理轉進來的
    req.body() = nlohmann::json {{"code", code}, {"name", "Car"}}.dump();
    req.prepare_payload();
    const auto begin = std::chrono::steady_clock::now();
    http::write(s, req);
    beast::flat_buffer buffer;
    http::response<http::string_body> r;
    http::read(s, buffer, r);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
    return {static_cast<int>(r.result_int()), r.body(), std::string {r[http::field::set_cookie]}, static_cast<int>(ms)};
  }

  struct raw_t {
    std::string reply;  ///< 斷線前收到的全部內容
    int ms {};  ///< 從開始送到被斷線
  };

  /// 原樣送出一段一段的位元組，讀到對方關線為止。對方中途關線時就不再送
  template<class Stream>
  raw_t exchange(Stream &s, const std::string &head, const std::string &chunk, int repeat) {
    const auto begin = std::chrono::steady_clock::now();
    boost::system::error_code ec;
    asio::write(s, asio::buffer(head), ec);
    for (int i = 0; i < repeat && !ec; ++i) {
      asio::write(s, asio::buffer(chunk), ec);
    }
    raw_t r;
    ec = {};
    asio::read(s, asio::dynamic_buffer(r.reply), ec);
    r.ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
    return r;
  }

  raw_t raw(uint16_t port, bool secure, const std::string &head, const std::string &chunk = {}, int repeat = 0) {
    asio::io_context io;
    tcp::socket s {io};
    s.connect({asio::ip::address_v4::loopback(), port});
    if (!secure) {
      return exchange(s, head, chunk, repeat);
    }
    asio::ssl::context tls {asio::ssl::context::tls_client};
    asio::ssl::stream<tcp::socket> t {std::move(s), tls};
    t.handshake(asio::ssl::stream_base::client);
    return exchange(t, head, chunk, repeat);
  }

  struct no_backend_t: stream_backend_t {
    // clang-format off
    void start(stream_request_t, stream_events_t) override {}
    void stop(bool) override {}
    void request_idr() override {}
    void set_bitrate(int, int) override {}
    void client_cursor_draw(bool) override {}
    void mouse_move(int16_t, int16_t) override {}
    void mouse_position(uint16_t, uint16_t) override {}
    void mouse_button(uint8_t, bool) override {}
    void scroll(int16_t, int16_t) override {}
    void key(uint16_t, bool, uint8_t) override {}
    void touch(touch_e, uint32_t, float, float, float) override {}
    void pad_arrival(uint8_t, uint16_t, uint8_t, bool) override {}
    void pad_state(uint8_t, uint16_t, const pad_state_t &) override {}
    void text(int, std::string_view) override {}
    void cancel_text(int) override {}
    // clang-format on
  };
}  // namespace

int main(int, char **argv) {
  log::set_level(9);
  const fs::path dir = fs::path {argv[1]} / "pairing";
  fs::remove_all(dir);
  fs::create_directories(dir / "assets" / "lang");
  std::ofstream {dir / "assets" / "index.html"}
    << R"(<link rel="stylesheet" href="style.css"><script type="module" src="app.js"></script><p>x</p>)";
  std::ofstream {dir / "assets" / "style.css"} << "p{}";
  std::ofstream {dir / "assets" / "app.js"} << "export const x = 1;";
  std::ofstream {dir / "assets" / "compat.js"}
    << "request('GET', 'i18n.js', null, f); request('GET', 'lang/' + id + '.js', null, g);";
  std::ofstream {dir / "assets" / "i18n.js"} << "export default {};";
  std::ofstream {dir / "assets" / "lang" / "fr.js"} << "export default {};" << std::flush;

  fake_host_t upstream;
  config_t config;
  config.http_port = upstream.port();
  config.token = "secret-token-secret-token";
  config.assets_dir = dir / "assets";
  config.bind_address = "127.0.0.1";
  make_certificate(config);

  asio::io_context io {1};
  auth_t auth {dir / "state"};
  const host_client_t host {config.http_port, config.token};
  no_backend_t backend;
  controller_t controller {io, backend, auth, {}};
  http_server_t server {io, config, auth, host, controller};
  server.start();
  const auto port = server.port();
  std::thread loop {[&] {
    io.run();
  }};
  const auto devices = [&] {
    return std::distance(fs::directory_iterator {dir / "state" / "devices"}, fs::directory_iterator {});
  };

  // 6 位：問 server。可以才配對
  upstream.answer = R"({"ok":true})";
  auto r = post_pair(port, "012345");
  CHECK(r.status == 204 && r.cookie.starts_with("__Host-viple="));
  CHECK(upstream.asked == 1 && upstream.last.find("X-Viple-Browser-Otp: 012345\r\n") != std::string::npos);
  CHECK(devices() == 1);

  // 不可以、主機沒回應、回看不懂的：同樣的 403，而且都沒有變快
  for (const char *answer : {R"({"ok":false})", "", "<html/>"}) {
    upstream.answer = answer;
    r = post_pair(port, "012345");
    CHECK(r.status == 403 && r.body == R"({"error":"invalid"})" && r.cookie.empty());
    CHECK(r.ms >= 490);
  }
  CHECK(devices() == 1 && upstream.asked == 4);

  // 8 位：不問 server，沒有配對碼時就是不對；對了就配
  r = post_pair(port, "12345678");
  CHECK(r.status == 403 && r.body == R"({"error":"invalid"})");
  const auto salt = random_bytes(16);
  std::ofstream {dir / "state" / "pair.json", std::ios::binary}
    << nlohmann::json {{"salt", to_hex(salt)}, {"hash", sha256_hex(std::string {salt.begin(), salt.end()} + "12345678")}, {"expires", unix_seconds() + 60}, {"tries", 0}}.dump();
  r = post_pair(port, "12345678");
  CHECK(r.status == 204 && devices() == 2);
  // 其他長度都是格式不對
  CHECK(post_pair(port, "1234567").status == 400);
  CHECK(post_pair(port, "12345x").status == 400);
  CHECK(upstream.asked == 4);

  // 同一個來源一分鐘 10 次，擋下來的不去煩 server
  upstream.answer = R"({"ok":true})";
  int limited = 0;
  for (int i = 0; i < 8; ++i) {
    limited += post_pair(port, "012345").status == 429 ? 1 : 0;
  }
  CHECK(limited == 4 && upstream.asked == 8);  // 前面已經用掉 6 次（4 次 6 位、2 次 8 位）

  // ── 收要求的上限：超過就馬上斷，不等 10 秒的期限；正常大小不受影響 ──
  const auto host_name = "localhost:" + std::to_string(port);
  const auto post = [&](const std::string &more) {
    return "POST /api/pair HTTP/1.1\r\nHost: " + host_name + "\r\nOrigin: https://" + host_name + "\r\nConnection: close\r\n" + more;
  };
  const std::string body = R"({"code":"1","name":"Car"})";  // 格式不對（400），不扣次數
  // 舊的瀏覽器不帶 Origin：相容版頁面的標頭才收；Origin 不對時有標頭也不收
  const auto from_page = [&](const std::string &more) {
    return raw(port, true, "POST /api/pair HTTP/1.1\r\nHost: " + host_name + "\r\nConnection: close\r\n" + more + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body).reply;
  };
  CHECK(from_page("").starts_with("HTTP/1.1 403"));
  CHECK(from_page("X-Viple-Page: compat\r\n").starts_with("HTTP/1.1 400"));
  CHECK(from_page("X-Viple-Page: compat\r\nOrigin: https://evil.example\r\n").starts_with("HTTP/1.1 403"));
  for (const bool secure : {false, true}) {
    const auto chunked = post("X-Forwarded-Proto: https\r\nTransfer-Encoding: chunked\r\n\r\n");
    // 緩衝的上限
    auto x = raw(port, secure, chunked + "1;", std::string(1024, 'a'), 128);
    CHECK(x.ms < 5000 && !x.reply.starts_with("HTTP/1.1 2"));
    // 整個要求的上限
    x = raw(port, secure, chunked, "1;" + std::string(8000, 'a') + "\r\nx\r\n", 64);
    CHECK(x.ms < 5000 && !x.reply.starts_with("HTTP/1.1 400"));
    // 正常的分塊（帶一點擴充欄位、分好幾塊、有尾端欄位）
    std::string chunks;
    for (const char c : body) {
      chunks += std::string {"1;a=b\r\n"} + c + "\r\n";
    }
    CHECK(raw(port, secure, chunked + chunks + "0\r\nX-T: 1\r\n\r\n").reply.starts_with("HTTP/1.1 400"));
    // 標頭太大、本體太大照樣有回應
    CHECK(raw(port, secure, post("X-Forwarded-Proto: https\r\nX-Big: " + std::string(17 * 1024, 'a') + "\r\n\r\n")).reply.starts_with("HTTP/1.1 431"));
    CHECK(raw(port, secure, post("X-Forwarded-Proto: https\r\nContent-Length: 5000\r\n\r\n")).reply.starts_with("HTTP/1.1 413"));
    // 接近上限的正常要求
    CHECK(raw(port, secure, post("X-Forwarded-Proto: https\r\nCookie: " + std::string(15 * 1024, 'a') + "\r\nContent-Length: 4096\r\n\r\n") + body + std::string(4096 - body.size(), ' ')).reply.starts_with("HTTP/1.1 400"));
  }

  // 會壓縮的代理把 ETag 改成弱的：檔案沒變照樣回 304
  const auto get = [&](const std::string &more, const std::string &path = "/") {
    return raw(port, false, "GET " + path + " HTTP/1.1\r\nConnection: close\r\n" + more + "\r\n").reply;
  };
  const auto page = get("Host: " + host_name + "\r\n");
  const auto tag_at = page.find("ETag: ") + 6;
  const auto tag = page.substr(tag_at, page.find("\r\n", tag_at) - tag_at);
  CHECK(page.starts_with("HTTP/1.1 200") && tag.size() == 26);
  CHECK(get("Host: " + host_name + "\r\nIf-None-Match: W/" + tag + "\r\n").starts_with("HTTP/1.1 304"));
  CHECK(get("Host: " + host_name + "\r\nIf-None-Match: W/\"other\"\r\n").starts_with("HTTP/1.1 200"));

  // 靜態檔帶版本路徑長期快取；入口頁每次重新驗證；舊版本網址轉到新版本，不會 404
  const auto v_at = page.find("\"v/");
  CHECK(v_at != std::string::npos);
  const std::string asset_version = page.substr(v_at + 3, 16);
  CHECK(asset_version.find_first_not_of("0123456789abcdef") == std::string::npos);
  CHECK(page.find("\"v/" + asset_version + "/style.css") != std::string::npos);
  CHECK(page.find("\"v/" + asset_version + "/app.js") != std::string::npos);
  CHECK(page.find("no-cache") != std::string::npos);
  CHECK(page.find("Content-Security-Policy: ") != std::string::npos && page.find("base-uri 'none'") != std::string::npos);
  CHECK(page.find("Set-Cookie") == std::string::npos);
  const auto immutable = get("Host: " + host_name + "\r\n", "/v/" + asset_version + "/app.js");
  CHECK(immutable.starts_with("HTTP/1.1 200") && immutable.find("max-age=31536000") != std::string::npos && immutable.find("immutable") != std::string::npos);
  CHECK(immutable.find("export const x = 1;") != std::string::npos);
  // 靜態檔不因登入與否而不同，也不含任何 cookie
  CHECK(immutable.find("Set-Cookie") == std::string::npos);
  const auto legacy = get("Host: " + host_name + "\r\n", "/app.js");
  CHECK(legacy.starts_with("HTTP/1.1 307") && legacy.find("Location: v/" + asset_version + "/app.js\r\n") != std::string::npos);
  const auto stale = get("Host: " + host_name + "\r\n", "/v/0000000000000000/app.js");
  CHECK(stale.starts_with("HTTP/1.1 307") && stale.find("Location: ../" + asset_version + "/app.js\r\n") != std::string::npos);
  const auto html_under_v = get("Host: " + host_name + "\r\n", "/v/" + asset_version + "/index.html");
  CHECK(html_under_v.starts_with("HTTP/1.1 307") && html_under_v.find("Location: ../../index.html\r\n") != std::string::npos);
  const auto compat_js = get("Host: " + host_name + "\r\n", "/v/" + asset_version + "/compat.js");
  CHECK(compat_js.starts_with("HTTP/1.1 200") && compat_js.find("'v/" + asset_version + "/i18n.js'") != std::string::npos &&
        compat_js.find("'v/" + asset_version + "/lang/'") != std::string::npos);
  // 換版（版本字串變了）入口頁的 ETag 也會變，不能回舊的 304
  CHECK(page.find("ETag: " + tag) != std::string::npos);

  // 代理改掉 Host：轉址要去瀏覽器看到的網域，也不可以露出內部位址
  auto moved = get("Host: 192.0.2.7:48019\r\nX-Forwarded-Proto: http\r\nX-Forwarded-Host: a.example\r\n");
  CHECK(moved.starts_with("HTTP/1.1 307") && moved.find("Location: https://a.example/\r\n") != std::string::npos && moved.find("192.0.2.7") == std::string::npos);
  moved = get("Host: a.example\r\nX-Forwarded-Proto: http\r\n");
  CHECK(moved.starts_with("HTTP/1.1 307") && moved.find("Location: https://a.example/\r\n") != std::string::npos);

  // 登入後反覆問主機：每次都在工作執行緒另開一個 io_context，都要有結果
  upstream.answer = R"(<root status_code="200"><hostname>PC</hostname><App><AppTitle>Desktop</AppTitle><ID>11</ID><Source>steam-auto</Source><LastPlayed>1800000000</LastPlayed><Playtime>90</Playtime><AliasName lang="schinese">简体名</AliasName><AliasName lang="tchinese">Desktop 桌面</AliasName></App><App><AppTitle>Manual</AppTitle><ID>12</ID></App></root>)";
  const auto reader = auth.add_device("Reader", unix_seconds()).cookie;
  for (int i = 0; i < 20; ++i) {
    const auto me = get("Host: a.example\r\nCookie: __Host-viple=" + reader + "\r\n", "/api/me");
    CHECK(me.starts_with("HTTP/1.1 200") && me.find(R"("name":"PC")") != std::string::npos);
    const auto apps = get("Host: a.example\r\nCookie: __Host-viple=" + reader + "\r\n", "/api/apps");
    CHECK(apps.starts_with("HTTP/1.1 200") && apps.find(R"("title":"Desktop")") != std::string::npos);
    const auto body = apps.substr(apps.find("\r\n\r\n") + 4);
    const auto j = nlohmann::json::parse(body, nullptr, false);
    CHECK(j.is_array() && j.size() == 2);
    CHECK(j.is_array() && j.size() == 2 && j[0]["id"] == 11 && j[0]["title"] == "Desktop" && j[0]["source"] == "steam-auto" && j[0]["lastPlayed"] == 1800000000 && j[0]["playtime"] == 90);
    CHECK(j.is_array() && j.size() == 2 && j[1]["id"] == 12 && j[1]["title"] == "Manual");
    CHECK(j.is_array() && j.size() == 2 && j[1].find("source") == j[1].end() && j[1].find("lastPlayed") == j[1].end() && j[1].find("playtime") == j[1].end());
    // §LOCNAMES：有別名才多 aliases（只有名稱字串、照主機順序），沒有別名不加這個欄位
    CHECK((j.is_array() && j.size() == 2 && j[0]["aliases"] == nlohmann::json {"简体名", "Desktop 桌面"}));
    CHECK(j.is_array() && j.size() == 2 && j[1].find("aliases") == j[1].end());
  }
  CHECK(upstream.last.find("locnames=1") != std::string::npos);  // 閘道抓主機清單時有帶 locnames=1

  // 登出：檔案刪不掉要回失敗，而且同一個 cookie 馬上不能用
  const auto logout = [&](const std::string &cookie) {
    return raw(port, false, "POST /api/logout HTTP/1.1\r\nConnection: close\r\nHost: a.example\r\nOrigin: https://a.example\r\nContent-Length: 0\r\nCookie: __Host-viple=" + cookie + "\r\n\r\n").reply;
  };
  const auto first = auth.add_device("First", unix_seconds()).cookie;
  CHECK(logout(first).starts_with("HTTP/1.1 204") && logout(first).starts_with("HTTP/1.1 401"));
  const auto second = auth.add_device("Second", unix_seconds()).cookie;
  const auto file = dir / "state" / "devices" / (second.substr(0, 16) + ".json");
#ifdef _WIN32
  std::ifstream holding {file};  // 開著又沒給刪除權，跟防毒掃描時一樣
  const bool stuck = true;
  const auto release = [&] {
    holding.close();
  };
#else
  const bool stuck = geteuid() != 0;  // root 不受資料夾權限限制，測不出來
  fs::permissions(file.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
  const auto release = [&] {
    fs::permissions(file.parent_path(), fs::perms::owner_all);
  };
#endif
  if (stuck) {
    const auto failed = logout(second);
    CHECK(failed.starts_with("HTTP/1.1 500") && failed.find("Max-Age=0") != std::string::npos);
    CHECK(fs::exists(file));
    CHECK(logout(second).starts_with("HTTP/1.1 401"));
  }
  release();
  if (stuck) {
    for (int i = 0; i < 70 && fs::exists(file); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds {100});
    }
    CHECK(!fs::exists(file));  // 之後自己補刪
  }

  asio::post(io, [&] {
    server.stop();
    io.stop();
  });
  loop.join();
  return report("pairing");
}
