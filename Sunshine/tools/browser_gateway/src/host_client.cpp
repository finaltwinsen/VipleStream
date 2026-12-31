/**
 * @file host_client.cpp
 */
#include "host_client.h"

#include "log.h"
#include "util.h"

#include <algorithm>
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <format>
#include <nlohmann/json.hpp>
#include <sstream>

namespace gw {
  namespace {
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace pt = boost::property_tree;

    constexpr int short_timeout_ms = 8000;
    constexpr int launch_timeout_ms = 120000;  // 與 Qt client 相同：遊戲平台冷啟動可能很久
    constexpr size_t xml_limit = 4 * 1024 * 1024;
    constexpr size_t art_limit = 8 * 1024 * 1024;

    std::optional<pt::ptree> parse_xml(std::string_view xml) {
      try {
        std::istringstream in {std::string {xml}};
        pt::ptree tree;
        pt::read_xml(in, tree);
        const auto root = tree.get_child_optional("root");
        if (!root) {
          return std::nullopt;
        }
        return *root;
      } catch (const std::exception &) {
        return std::nullopt;
      }
    }

    int status_of(const pt::ptree &root) {
      return root.get<int>("<xmlattr>.status_code", 0);
    }

    /// 數字欄位：讀不到、格式不對、負數都當 0
    std::int64_t non_negative(const pt::ptree &node, const char *key) {
      const auto value = node.get<std::int64_t>(key, 0);
      return value > 0 ? value : 0;
    }
  }  // namespace

  std::optional<server_info_t> parse_server_info(std::string_view xml) {
    const auto root = parse_xml(xml);
    if (!root || status_of(*root) != 200) {
      return std::nullopt;
    }
    server_info_t s;
    s.hostname = root->get("hostname", "");
    s.app_version = root->get("appversion", "");
    s.gfe_version = root->get("GfeVersion", "");
    s.codec_mode_support = root->get("ServerCodecModeSupport", 0);
    s.current_app = root->get("currentgame", 0);
    s.owner_name = root->get("SessionOwnerName", "");
    s.has_owner = !root->get("SessionOwnerUuid", "").empty();
    s.owned = root->get("SessionOwnedByCaller", 0) == 1;
    s.soft_encoder = root->get("SoftwareEncoder", 0) == 1;
    const int input = root->get("VipleStreamInput", 0);  // 位元的意思見 server 的 nvhttp.cpp（§INPUT-OFF）
    s.keys_off = (input & 2) != 0;
    s.mouse_off = (input & 4) != 0;
    s.pad_off = (input & 8) != 0;
    for (const auto &[tag, node] : *root) {  // 同一台主機可能列好幾個：取最大的，一樣大取更新最快的
      if (tag != "DisplayMode") {
        continue;
      }
      const int w = node.get("Width", 0);
      const int h = node.get("Height", 0);
      const int hz = node.get("RefreshRate", 0);
      const auto area = static_cast<int64_t>(w) * h;
      const auto best = static_cast<int64_t>(s.display_w) * s.display_h;
      if (w > 0 && h > 0 && (area > best || (area == best && hz > s.display_hz))) {
        s.display_w = w;
        s.display_h = h;
        s.display_hz = hz;
      }
    }
    return s;
  }

  std::optional<std::vector<app_t>> parse_app_list(std::string_view xml) {
    const auto root = parse_xml(xml);
    if (!root || status_of(*root) != 200) {
      return std::nullopt;
    }
    std::vector<app_t> apps;
    for (const auto &[tag, node] : *root) {
      if (tag != "App") {
        continue;
      }
      app_t a;
      a.id = node.get("ID", 0);
      a.title = node.get("AppTitle", "");
      a.source = node.get("Source", "");
      a.last_played = non_negative(node, "LastPlayed");
      a.playtime = non_negative(node, "Playtime");
      // §LOCNAMES：<AliasName lang="…">名稱</AliasName>（lang 不轉給瀏覽器）。主機已整理過（最多 32 個）；
      // 這裡只防異常回應：空的不要、最多收 32 個，跟主機的上限對齊。
      for (const auto &[tag, child] : node) {
        if (tag == "AliasName" && !child.data().empty() && a.aliases.size() < 32) {
          a.aliases.push_back(child.data());
        }
      }
      if (a.id > 0 && !a.title.empty()) {
        apps.push_back(std::move(a));
      }
    }
    return apps;
  }

  launch_result_t parse_launch(const http_reply_t &reply) {
    launch_result_t r;
    r.status = reply.status;
    const auto root = parse_xml(reply.body);
    if (!root) {
      r.message = reply.status == 0 ? "The host did not respond" : "Unexpected reply from the host";
      return r;
    }
    r.status = status_of(*root);
    r.message = root->get("<xmlattr>.status_message", "");
    r.owner = root->get("BusyByDevice", "");
    r.session_url = root->get("sessionUrl0", "");
    r.client_cursor = root->get("VipleStreamClientCursor", 0) == 1;  // §CLIENT-CURSOR：沒這個元素（舊主機）就是沒協商成
    r.busy = r.status == 503 && (root->get_child_optional("BusyByDevice") || root->get_child_optional("OwnerUuid"));
    r.ok = r.status == 200 && (root->get("gamesession", 0) != 0 || root->get("resume", 0) != 0);
    return r;
  }

  std::string launch_target(std::string_view verb, const launch_params_t &p) {
    // 參數照 moonlight-qt/app/backend/nvhttp.cpp 的 startApp()
    return std::format(
      "/{}?uniqueid=0123456789ABCDEF&uuid={}&appid={}&mode={}x{}x{}&additionalStates=1&sops=1&rikey={}&rikeyid={}"
      "&localAudioPlayMode=0&surroundAudioInfo={}&remoteControllersBitmap=0&gcmap=0&gcpersist=0{}{}{}{}",
      verb, random_hex(16), p.app, p.width, p.height, p.fps, to_hex(p.ri_key), p.ri_key_id,
      p.surround_audio_info, p.takeover ? "&takeover=1" : "",
      p.motion_codec >= 0 ? std::format("&flatFrucSrv=1&flatFrucSrvCodec={}", p.motion_codec) : "",
      p.client_cursor ? "&clientCursor=1" : "", p.extra_query
    );
  }

  host_client_t::host_client_t(uint16_t http_port, std::string auth_token):
      port {http_port},
      token {std::move(auth_token)} {
  }

  http_reply_t host_client_t::get(const std::string &target, int timeout_ms, size_t max_body, const std::string &otp) const {
    http_reply_t reply;
    try {
      // 每次一個自己的 io_context：同步呼叫沒有逾時，這樣才能用 run_for 限時
      asio::io_context io {1};
      beast::tcp_stream stream {io};
      beast::flat_buffer buffer;
      http::request<http::empty_body> req {http::verb::get, target, 11};
      req.set(http::field::host, std::format("127.0.0.1:{}", port));
      req.set("X-Viple-Browser", token);
      if (!otp.empty()) {
        req.set("X-Viple-Browser-Otp", otp);  // 放標頭不放網址：server 的 log 會遮掉它
      }
      req.set(http::field::connection, "close");
      http::response_parser<http::string_body> parser;
      parser.body_limit(max_body);
      bool done = false;

      stream.expires_after(std::chrono::milliseconds {timeout_ms});
      stream.async_connect(asio::ip::tcp::endpoint {asio::ip::address_v4::loopback(), port}, [&](beast::error_code ec) {
        if (ec) {
          return;
        }
        http::async_write(stream, req, [&](beast::error_code write_ec, size_t) {
          if (write_ec) {
            return;
          }
          http::async_read(stream, buffer, parser, [&](beast::error_code read_ec, size_t) {
            done = !read_ec;
          });
        });
      });
      io.run();
      if (done) {
        reply.status = static_cast<int>(parser.get().result_int());
        reply.body = std::move(parser.get().body());
      }
    } catch (const std::exception &e) {
      log::print(log::warning, "[host] request failed: {}", e.what());
    }
    return reply;
  }

  std::string_view image_type(std::string_view file) {
    using namespace std::string_view_literals;
    if (file.starts_with("\x89PNG\r\n\x1a\n"sv)) {
      return "image/png";
    }
    // Steam 收藏庫的封面多半是 JPEG，而且副檔名不可信（它會把 PNG 存成 .jpg）
    if (file.starts_with("\xff\xd8\xff"sv)) {
      return "image/jpeg";
    }
    return {};
  }

  std::optional<server_info_t> host_client_t::server_info() const {
    const auto r = get("/serverinfo?uniqueid=0123456789ABCDEF", short_timeout_ms, xml_limit);
    return r.status == 200 ? parse_server_info(r.body) : std::nullopt;
  }

  std::optional<std::vector<app_t>> host_client_t::app_list() const {
    // §LOCNAMES：多帶 locnames=1，請主機一併給別名；舊主機不認這個參數，會照以前的格式回（別名就是空的）
    const auto r = get("/applist?uniqueid=0123456789ABCDEF&locnames=1", short_timeout_ms, xml_limit);
    return r.status == 200 ? parse_app_list(r.body) : std::nullopt;
  }

  std::optional<std::string> host_client_t::app_art(int id) const {
    auto r = get(std::format("/appasset?uniqueid=0123456789ABCDEF&appid={}&AssetType=2&AssetIdx=0", id), short_timeout_ms, art_limit);
    if (r.status != 200 || image_type(r.body).empty()) {
      return std::nullopt;
    }
    return std::move(r.body);
  }

  launch_result_t host_client_t::launch(std::string_view verb, const launch_params_t &p) const {
    return parse_launch(get(launch_target(verb, p), launch_timeout_ms, xml_limit));
  }

  bool host_client_t::cancel() const {
    const auto r = get("/cancel?uniqueid=0123456789ABCDEF", 30000, xml_limit);
    const auto root = parse_xml(r.body);
    return root && status_of(*root) == 200;
  }

  bitrate_reply_t parse_bitrate(const http_reply_t &reply) {
    bitrate_reply_t r {reply.status};
    if (reply.status == 200) {
      const auto j = nlohmann::json::parse(reply.body, nullptr, false);
      const auto field = [&j](const char *name) {
        const auto it = j.is_object() ? j.find(name) : j.end();
        return j.is_object() && it != j.end() && it->is_number_integer() ? static_cast<int>(std::clamp<int64_t>(it->get<int64_t>(), 0, 1'000'000)) : 0;
      };
      r.kbps = field("kbps");
      r.max_kbps = field("max");
      r.fps = field("fps");
    }
    return r;
  }

  bitrate_reply_t host_client_t::set_bitrate(int kbps, int fps) const {
    auto target = std::format("/viple/browser/bitrate?kbps={}", kbps);
    if (fps > 0) {
      target += std::format("&fps={}", fps);
    }
    return parse_bitrate(get(target, 3000, 65536));
  }

  bool parse_otp(const http_reply_t &reply) {
    if (reply.status != 200) {
      return false;
    }
    const auto j = nlohmann::json::parse(reply.body, nullptr, false);
    const auto it = j.is_object() ? j.find("ok") : j.end();
    return j.is_object() && it != j.end() && it->is_boolean() && it->get<bool>();
  }

  otp_state_e parse_otp_state(const http_reply_t &reply) {
    if (reply.status != 200) {
      return otp_state_e::unknown;
    }
    const auto j = nlohmann::json::parse(reply.body, nullptr, false);
    const auto it = j.is_object() ? j.find("state") : j.end();
    if (!j.is_object() || it == j.end() || !it->is_string()) {
      return otp_state_e::unknown;
    }
    const auto &s = it->get_ref<const std::string &>();
    return s == "off" ? otp_state_e::off : s == "on" ? otp_state_e::on : s == "locked" ? otp_state_e::locked : otp_state_e::unknown;
  }

  otp_state_e host_client_t::otp_state() const {
    return parse_otp_state(get("/viple/browser/otp/state", 3000, 65536));
  }

  bool host_client_t::verify_otp(const std::string &code) const {
    return parse_otp(get("/viple/browser/otp", 3000, 65536, code));
  }

  int host_client_t::keep_direct(const std::string &ip) const {
    return get("/viple/browser/keepdirect?ip=" + ip, 3000, 65536).status;
  }
}  // namespace gw
