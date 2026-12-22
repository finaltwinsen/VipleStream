/**
 * @file config.cpp
 */
#include "config.h"

#include "util.h"

#include <nlohmann/json.hpp>

namespace gw {
  namespace {
    using json = nlohmann::json;

    bool get_port(const json &j, const char *name, uint16_t &out) {
      const auto it = j.find(name);
      if (it == j.end() || !it->is_number_integer()) {
        return false;
      }
      const auto v = it->get<int64_t>();
      if (v < 1 || v > 65535) {
        return false;
      }
      out = static_cast<uint16_t>(v);
      return true;
    }

    std::string get_string(const json &j, const char *name) {
      const auto it = j.find(name);
      return it != j.end() && it->is_string() ? it->get<std::string>() : std::string {};
    }
  }  // namespace

  std::optional<config_t> parse_config(std::string_view text, std::string &error) {
    const auto j = json::parse(text, nullptr, false);
    if (!j.is_object()) {
      error = "configuration is not a JSON object";
      return std::nullopt;
    }
    config_t c;
    if (!get_port(j, "port", c.port) || !get_port(j, "httpPort", c.http_port)) {
      error = "port or httpPort is missing or out of range";
      return std::nullopt;
    }
    c.token = get_string(j, "token");
    // 太短的 token 等於沒有保護；含控制字元的會把 HTTP 標頭切開
    if (c.token.size() < 16 || c.token.size() > 512 || c.token.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_=+/.") != std::string::npos) {
      error = "token is missing or malformed";
      return std::nullopt;
    }
    const auto state_dir = get_string(j, "stateDir");
    const auto assets_dir = get_string(j, "assetsDir");
    if (state_dir.empty() || assets_dir.empty()) {
      error = "stateDir or assetsDir is missing";
      return std::nullopt;
    }
    c.state_dir = path_from_utf8(state_dir);
    c.assets_dir = path_from_utf8(assets_dir);
    c.cert_pem = get_string(j, "certPem");
    c.key_pem = get_string(j, "keyPem");
    if (c.cert_pem.empty() || c.key_pem.empty()) {
      error = "certPem or keyPem is missing";
      return std::nullopt;
    }
    if (const auto it = j.find("logLevel"); it != j.end() && it->is_number_integer()) {
      c.log_level = it->get<int>();
    }
    c.version = get_string(j, "version");
    c.ipv4_only = get_string(j, "addressFamily") != "both";
    c.bind_address = get_string(j, "bindAddress");
    return c;
  }

  std::optional<certificate_t> parse_certificate(std::string_view text) {
    const auto j = json::parse(text, nullptr, false);
    if (!j.is_object()) {
      return std::nullopt;
    }
    certificate_t c {get_string(j, "certPem"), get_string(j, "keyPem")};
    if (c.cert_pem.empty() || c.key_pem.empty()) {
      return std::nullopt;
    }
    return c;
  }
}  // namespace gw
