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
  CHECK(mime_type("probe4k.mp4") == "video/mp4");
  CHECK(static_path("/probe4k.mp4") == "probe4k.mp4");

  // 帶內容版本的靜態檔網址：版本是十六進位，後面的路徑照同一份白名單
  {
    const auto v = split_versioned_path("/v/0123456789abcdef/app.js?x=1");
    CHECK(v && v->version == "0123456789abcdef" && v->relative == "app.js");
    const auto nested = split_versioned_path("/v/0123456789abcdef/lang/fr.js");
    CHECK(nested && nested->relative == "lang/fr.js");
    for (const char *bad : {"/v/0123456789abcdef", "/v//app.js", "/v/ABC/app.js", "/v/0123456789abcdef/../x.js", "/v/0123456789abcdef/x.exe",
                             "/v/0123456789abcdef/a//b.js", "/app.js", "/v/0123456789abcdef/.hidden.js"}) {
      CHECK(!split_versioned_path(bad));
    }
  }
  // 轉址往上走幾層：根目錄的檔、語言檔、版本路徑底下的檔
  CHECK(climb("app.js", 0).empty());
  CHECK(climb("lang/fr.js", 0) == "../");
  CHECK(climb("app.js", 1) == "../");
  CHECK(climb("lang/fr.js", 1) == "../../");
  CHECK(climb("index.html", 2) == "../../");
  // 入口 HTML：靜態檔的 href/src 帶上版本路徑，入口頁與外部網址不動
  {
    const auto has = [](std::string_view s) {
      return s == "style.css" || s == "boot.js" || s == "app.js" || s == "favicon.svg" || s == "icons.svg";
    };
    const std::string html = R"(<link rel="icon" href="favicon.svg"><link rel="stylesheet" href="style.css"><script src="./boot.js"></script>)"
                             R"(<a href="remote.html">r</a><a href="https://x.example/a.js">x</a><a href="/root.js">y</a>)"
                             R"(<svg><use href="icons.svg#logo"></use></svg><img src="data:x.js">)";
    const auto out = versioned_html(html, "0123456789abcdef", has);
    CHECK(out.find("href=\"v/0123456789abcdef/favicon.svg\"") != std::string::npos);
    CHECK(out.find("href=\"v/0123456789abcdef/style.css\"") != std::string::npos);
    CHECK(out.find("src=\"v/0123456789abcdef/boot.js\"") != std::string::npos);
    CHECK(out.find("href=\"remote.html\"") != std::string::npos);
    CHECK(out.find("href=\"https://x.example/a.js\"") != std::string::npos);
    CHECK(out.find("href=\"/root.js\"") != std::string::npos);
    CHECK(out.find("href=\"v/0123456789abcdef/icons.svg#logo\"") != std::string::npos);
    CHECK(out.find("src=\"data:x.js\"") != std::string::npos);
    CHECK(out.find("src=\"app.js\"") == std::string::npos);
    CHECK(versioned_html("<p>no links</p>", "0123456789abcdef", has) == "<p>no links</p>");
  }
  {
    const auto js = versioned_compat_js("request('GET', 'i18n.js', null, f); request('GET', 'lang/' + id + '.js'); addModule('compat-audio.js'); x.open('GET', 'probe4k.mp4', true); request('GET', 'api/me');", "0123456789abcdef");
    CHECK(js.find("'v/0123456789abcdef/i18n.js'") != std::string::npos);
    CHECK(js.find("'v/0123456789abcdef/lang/'") != std::string::npos);
    CHECK(js.find("'v/0123456789abcdef/compat-audio.js'") != std::string::npos);
    CHECK(js.find("'v/0123456789abcdef/probe4k.mp4'") != std::string::npos);
    CHECK(js.find("'api/me'") != std::string::npos);
  }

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
