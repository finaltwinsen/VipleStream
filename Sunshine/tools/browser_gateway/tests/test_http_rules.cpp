// 靜態檔路徑、Origin、明文轉址、cookie、設定檔（docs/specs/browser_streaming.md §3、§4）
#include "check.h"
#include "config.h"
#include "http_rules.h"

using namespace gw;
using namespace gw::rules;

int main() {
  CHECK(static_path("/") == "index.html");
  CHECK(static_path("/?a=1") == "index.html");
  CHECK(static_path("/app.js?v=2") == "app.js");
  CHECK(static_path("/fonts/a-b_c.woff2") == "fonts/a-b_c.woff2");
  for (const char *bad : {
         "", "app.js", "/../pair.json", "/a/../../x.js", "/..", "/.", "//app.js", "/a//b.js", "/.git/config.json", "/a/.hidden.js",
         "/%2e%2e/x.js", "/a%2fb.js", "/..\\x.js", "/c:/x.js", "/x.js:stream", "/x.js::$DATA", "/x.exe", "/x", "/x.pem", "/dir/", "/a b.js",
         "/x.js.", "/con\x01.js"
       }) {
    CHECK(!static_path(bad));
  }
  CHECK(!static_path(std::string_view {"/a\0.js", 6}));
  CHECK(!static_path("/" + std::string(300, 'a') + ".js"));
  CHECK(mime_type("x.HTML") == "text/html; charset=utf-8");

  // 相容版頁面：只有完全沒帶 Origin 時才看自訂標頭
  CHECK(own_page_without_origin(false, "compat"));
  CHECK(!own_page_without_origin(true, "compat"));
  CHECK(!own_page_without_origin(false, ""));
  CHECK(!own_page_without_origin(false, "x"));
  CHECK(origin_matches("https://a.example", "a.example", "", false));
  CHECK(origin_matches("https://A.example:443", "a.example", "", false));
  CHECK(origin_matches("https://a.example:8443", "a.example:8443", "", false));
  CHECK(origin_matches("https://a.example", "127.0.0.1:48019", "a.example", false));
  CHECK(origin_matches("https://a.example", "127.0.0.1:48019", "a.example, proxy", false));
  CHECK(origin_matches("http://localhost:48019", "localhost:48019", "", true));
  CHECK(origin_matches("http://127.0.0.1:48019", "127.0.0.1:48019", "", true) && origin_matches("http://[::1]:48019", "[::1]:48019", "", true));
  CHECK(origin_matches("http://LOCALHOST", "localhost:80", "", true));
  // 從本機連來的（同一台主機上的代理）也只收本機自己的名稱；https 的頁面照收
  CHECK(!origin_matches("http://a.example", "a.example", "", true));
  CHECK(!origin_matches("http://a.example", "localhost:48019", "a.example", true));
  CHECK(!origin_matches("http://localhost.example", "localhost.example", "", true));
  CHECK(origin_matches("https://a.example", "a.example", "", true));
  CHECK(origin_matches("https://a.example", "localhost:48019", "a.example", true));
  CHECK(!origin_matches("http://localhost:48019", "localhost:48019", "", false));
  CHECK(!origin_matches("http://a.example", "a.example", "", false));
  CHECK(!origin_matches("http://a.example:48019", "192.0.2.7:48019", "a.example:48019", false));
  CHECK(!origin_matches("https://evil.example", "a.example", "", false));
  CHECK(!origin_matches("https://a.example.evil.example", "a.example", "", false));
  CHECK(!origin_matches("https://a.example:444", "a.example", "", false));
  CHECK(!origin_matches("null", "a.example", "", false));
  CHECK(!origin_matches("", "a.example", "", false));
  CHECK(!origin_matches("", "", "", false));
  CHECK(!origin_matches("https://", "", "", false));

  CHECK(plain_policy(true, "", true, "localhost") == plain_e::accept);
  CHECK(plain_policy(false, "https", false, "a.example") == plain_e::accept);
  CHECK(plain_policy(false, "HTTPS, http", false, "a.example") == plain_e::accept);
  CHECK(plain_policy(false, "", true, "a.example:48019") == plain_e::redirect);
  CHECK(plain_policy(true, "http", true, "a.example") == plain_e::redirect);
  CHECK(plain_policy(false, "", false, "a.example") == plain_e::reject);
  CHECK(plain_policy(false, "", true, "") == plain_e::reject);
  CHECK(plain_policy(false, "", true, "a/b") == plain_e::reject);
  CHECK(plain_policy(false, "", true, "a@b") == plain_e::reject);

  CHECK(public_host("192.0.2.7:48019", "a.example") == "a.example");
  CHECK(public_host("192.0.2.7:48019", " a.example:8443 , proxy") == "a.example:8443");
  CHECK(public_host("a.example", "") == "a.example" && public_host("a.example", "a/b") == "a.example" && public_host("", "") == "");

  CHECK(etag_matches("\"abc\"", "\"abc\"") && etag_matches("W/\"abc\"", "\"abc\""));
  CHECK(etag_matches("\"x\", W/\"abc\" ,\"y\"", "\"abc\""));
  CHECK(!etag_matches("", "\"abc\"") && !etag_matches("abc", "\"abc\"") && !etag_matches("W/\"abcd\"", "\"abc\"") && !etag_matches(",,", "\"abc\""));

  CHECK(cookie_value("a=1; __Host-viple=x.y; b=2", "__Host-viple") == "x.y");
  CHECK(cookie_value("__Host-viple=x", "__Host-viple") == "x");
  CHECK(!cookie_value("x__Host-viple=x", "__Host-viple"));
  CHECK(!cookie_value("", "__Host-viple"));
  CHECK(art_id("/api/apps/123/art") == 123);
  for (const char *bad : {"/api/apps//art", "/api/apps/-1/art", "/api/apps/1x/art", "/api/apps/0/art", "/api/apps/99999999999/art", "/api/apps/1/../art", "/api/apps/art"}) {
    CHECK(!art_id(bad));
  }

  std::string error;
  const std::string good = R"({"port":48019,"httpPort":47989,"token":"0123456789abcdef0123456789abcdef","stateDir":"s","assetsDir":"a","certPem":"c","keyPem":"k","logLevel":1,"version":"2.1.0","addressFamily":"both"})";
  const auto c = parse_config(good, error);
  CHECK(c && c->port == 48019 && c->http_port == 47989 && !c->ipv4_only && c->log_level == 1);
  CHECK(!parse_config("{}", error));
  CHECK(!parse_config("not json", error));
  CHECK(!error.empty());
  return report("http_rules");
}
