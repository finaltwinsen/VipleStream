/**
 * @file src/platform/linux/vr_linux_steam.cpp
 * @brief §VR-LINUX-STEAM：Linux 的 Steam 收藏庫掃描（見標頭）。
 */
// standard includes
#include "src/platform/linux/vr_linux_steam.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

// local includes
// viple::vdf 是 header-only、只用標準函式庫，Windows 掃描器與這裡共用同一份（原檔不搬、不改）
#include "src/platform/windows/vdf_parser.h"
#include "src/vr/vr_list_fresh.h"

namespace platf::linux_vr {
  namespace fs = std::filesystem;

  namespace {
    bool read_text(const fs::path &p, std::string *out, size_t max_bytes = 8u << 20) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return false;
      }
      std::string s;
      char buf[16384];
      while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
        s.append(buf, (size_t) in.gcount());
        if (s.size() > max_bytes) {
          return false;  // 設定檔不該這麼大：當成讀不到
        }
      }
      *out = std::move(s);
      return true;
    }

    bool is_dir(const fs::path &p) {
      std::error_code ec;
      return fs::is_directory(p, ec);
    }

    fs::path canon(const fs::path &p) {
      std::error_code ec;
      fs::path c = fs::canonical(p, ec);
      return ec ? p.lexically_normal() : c;
    }

    bool all_digits(std::string_view s) {
      return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
        return c >= '0' && c <= '9';
      });
    }

    std::string lower(std::string s) {
      for (auto &c : s) {
        c = (char) std::tolower((unsigned char) c);
      }
      return s;
    }
  }  // namespace

  std::vector<fs::path> steam_root_candidates(const fs::path &home, const fs::path &xdg_data_home) {
    std::vector<fs::path> out;
    if (!xdg_data_home.empty() && xdg_data_home.is_absolute()) {
      out.push_back(xdg_data_home / "Steam");
    }
    if (!home.empty()) {
      out.push_back(home / ".local" / "share" / "Steam");
      out.push_back(home / ".steam" / "steam");
      out.push_back(home / ".steam" / "root");
    }
    return out;
  }

  fs::path find_steam_root(const fs::path &home, const fs::path &xdg_data_home) {
    for (const auto &c : steam_root_candidates(home, xdg_data_home)) {
      if (is_dir(c / "steamapps")) {
        return canon(c);
      }
    }
    return {};
  }

  fs::path find_steam_root_from_env() {
    const char *home = std::getenv("HOME");
    const char *xdg = std::getenv("XDG_DATA_HOME");
    return find_steam_root(home ? fs::path(home) : fs::path(), xdg ? fs::path(xdg) : fs::path());
  }

  std::vector<fs::path> parse_library_folders(std::string_view vdf_text, const fs::path &steam_root) {
    std::vector<fs::path> out;
    std::set<fs::path> seen;
    auto add = [&](const fs::path &p) {
      if (p.empty() || !p.is_absolute()) {
        return;
      }
      const fs::path c = canon(p);
      if (seen.insert(c).second) {
        out.push_back(c);
      }
    };
    add(steam_root);
    const auto root = viple::vdf::parse(vdf_text);
    if (!root) {
      return out;
    }
    // 新版 "libraryfolders"，舊版 "LibraryFolders"（child 不分大小寫）
    const auto *lf = root->child("libraryfolders");
    if (!lf || !lf->is_map()) {
      return out;
    }
    for (const auto &[key, node] : lf->as_map()) {
      if (!all_digits(key)) {
        continue;  // 舊格式還有 TimeNextStatsReport、ContentStatsID
      }
      if (node.is_leaf()) {
        add(fs::path(node.as_string()));  // 舊格式："1" "/path"
      } else if (node.is_map()) {
        add(fs::path(node.leaf_or("path")));
      }
    }
    return out;
  }

  std::optional<steam_app_t> parse_app_manifest(std::string_view acf_text) {
    const auto root = viple::vdf::parse(acf_text);
    if (!root) {
      return std::nullopt;
    }
    const auto *st = root->child("AppState");
    if (!st || !st->is_map()) {
      return std::nullopt;
    }
    steam_app_t a;
    a.app_id = st->leaf_or("appid");
    if (!all_digits(a.app_id) || a.app_id.size() > 10) {
      return std::nullopt;
    }
    a.name = ::vr::list_fresh::trim_app_name(st->leaf_or("name"));
    a.install_dir = fs::path(st->leaf_or("installdir"));
    const std::string flags = st->leaf_or("StateFlags", "0");
    a.state_flags = all_digits(flags) && flags.size() <= 10 ? (uint32_t) std::strtoul(flags.c_str(), nullptr, 10) : 0u;
    const std::string build = st->leaf_or("buildid");
    a.buildid = all_digits(build) && build.size() <= 20 ? build : std::string();  // §VR-COMPAT
    return a;
  }

  bool is_steam_tool(const steam_app_t &app) {
    return ::vr::list_fresh::is_steam_tool(app.app_id, app.name);
  }

  flat_steam_selection_t select_flat_steam_games(
    const std::vector<steam_app_t> &scanned,
    const std::set<std::string> &vr_listed_app_ids,
    const std::map<std::string, std::optional<bool>> &vr_only_cache,
    const std::set<std::string> &manual_app_names) {
    flat_steam_selection_t out;
    std::set<std::string> manual_lower;
    for (const auto &name : manual_app_names) {
      manual_lower.insert(lower(name));
    }
    for (const auto &raw : scanned) {
      steam_app_t app = raw;
      app.name = ::vr::list_fresh::trim_app_name(app.name);
      if (app.name.empty()) {
        ++out.skipped_empty_name;
        continue;
      }
      if (is_steam_tool(app)) {
        ++out.skipped_steam_tool;
        continue;
      }
      if (manual_lower.count(lower(app.name)) != 0) {
        ++out.skipped_manual_name;
        continue;
      }
      if (vr_listed_app_ids.count(app.app_id) != 0) {
        ++out.skipped_vr_listed;
        continue;
      }
      const auto only = vr_only_cache.find(app.app_id);
      if (only != vr_only_cache.end() && only->second && *only->second) {
        ++out.skipped_vr_only;
        continue;
      }
      out.apps.push_back(std::move(app));
    }
    return out;
  }

  std::map<std::string, std::string> parse_vr_manifest(std::string_view json_text) {
    std::map<std::string, std::string> ids;
    const auto j = nlohmann::json::parse(json_text, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("applications") || !j["applications"].is_array()) {
      return ids;
    }
    constexpr std::string_view kKeyPrefix = "steam.app.";
    constexpr std::string_view kUrlPrefix = "steam://launch/";
    for (const auto &a : j["applications"]) {
      if (!a.is_object() || !a.contains("app_key") || !a["app_key"].is_string() || !a.contains("url") || !a["url"].is_string()) {
        continue;
      }
      const std::string key = a["app_key"].get<std::string>();
      const std::string url = a["url"].get<std::string>();
      if (key.rfind(kKeyPrefix, 0) != 0 || url.rfind(kUrlPrefix, 0) != 0) {
        continue;
      }
      const std::string key_id = key.substr(kKeyPrefix.size());
      if (!::vr::list_fresh::numeric_app_id(key_id)) {
        continue;
      }
      const std::string rest = url.substr(kUrlPrefix.size());
      const size_t slash = rest.find('/');
      if (slash == std::string::npos) {
        continue;
      }
      const std::string url_id = rest.substr(0, slash);
      const std::string mode = rest.substr(slash + 1);
      if (url_id == key_id && (mode == "VR" || mode == "openxr")) {
        ids[key_id] = mode;
      }
    }
    return ids;
  }

  std::map<std::string, std::string> vr_manifest_app_ids(const fs::path &steam_root) {
    if (steam_root.empty()) {
      return {};
    }
    std::string text;
    if (!read_text(steam_root / "config" / "steamapps.vrmanifest", &text, 4u << 20)) {
      return {};
    }
    return parse_vr_manifest(text);
  }

  std::string find_librarycache_image(const fs::path &lc, const std::string &app_id, std::initializer_list<const char *> bases) {
    std::error_code ec;
    std::vector<fs::path> files;
    const fs::path dir = lc / app_id;
    for (fs::directory_iterator it {dir, ec}, end; !ec && it != end; it.increment(ec)) {
      std::error_code ec2;
      if (it->is_regular_file(ec2)) {
        files.push_back(it->path());
      } else if (it->is_directory(ec2)) {
        // 2025 起每張圖各自一個雜湊子資料夾：只往下看一層
        for (fs::directory_iterator sub {it->path(), ec2}, send; !ec2 && sub != send; sub.increment(ec2)) {
          std::error_code ec3;
          if (sub->is_regular_file(ec3)) {
            files.push_back(sub->path());
          }
        }
      }
    }
    for (const char *base_c : bases) {
      const std::string base(base_c);
      for (int pass = 0; pass < 2; ++pass) {
        fs::path best;
        fs::file_time_type best_time {};
        for (const auto &f : files) {
          const std::string name = lower(f.filename().string());
          const bool exact = name == base + ".jpg";
          const bool variant = name.size() > base.size() + 5 && name.compare(0, base.size() + 1, base + "_") == 0 &&
                               name.compare(name.size() - 4, 4, ".jpg") == 0;
          if (pass == 0 ? !exact : !variant) {
            continue;
          }
          std::error_code ec2;
          const auto t = fs::last_write_time(f, ec2);
          if (best.empty() || (!ec2 && t > best_time)) {
            best = f;
            best_time = ec2 ? fs::file_time_type {} : t;
          }
        }
        if (!best.empty()) {
          return best.string();
        }
        const fs::path flat = lc / (app_id + "_" + base + ".jpg");
        if (pass == 0 && fs::exists(flat, ec)) {
          return flat.string();
        }
      }
    }
    return {};
  }

  std::vector<steam_app_t> scan_steam_apps(const fs::path &steam_root) {
    std::vector<steam_app_t> out;
    if (steam_root.empty()) {
      return out;
    }
    std::string vdf;
    if (!read_text(steam_root / "steamapps" / "libraryfolders.vdf", &vdf)) {
      vdf.clear();  // 沒有這個檔＝只有根目錄一個收藏庫
    }
    const fs::path lc = steam_root / "appcache" / "librarycache";
    std::set<std::string> ids;
    for (const auto &lib : parse_library_folders(vdf, steam_root)) {
      const fs::path sa = lib / "steamapps";
      std::error_code ec;
      std::vector<fs::path> manifests;
      for (fs::directory_iterator it {sa, ec}, end; !ec && it != end; it.increment(ec)) {
        const std::string fname = it->path().filename().string();
        if (fname.size() < 18 || fname.rfind("appmanifest_", 0) != 0 || fname.compare(fname.size() - 4, 4, ".acf") != 0) {
          continue;
        }
        std::error_code ec2;
        if (it->is_regular_file(ec2)) {
          manifests.push_back(it->path());
        }
      }
      std::sort(manifests.begin(), manifests.end());  // 結果順序固定（清單比對與 app id 計算不受目錄順序影響）
      for (const auto &m : manifests) {
        std::string txt;
        if (!read_text(m, &txt, 1u << 20)) {
          continue;
        }
        auto a = parse_app_manifest(txt);
        if (!a || !app_fully_installed(a->state_flags) || !ids.insert(a->app_id).second) {
          continue;
        }
        const fs::path rel = a->install_dir;
        a->install_dir = rel.empty() || rel.is_absolute() ? fs::path() : sa / "common" / rel;
        a->image = find_librarycache_image(lc, a->app_id, {"library_600x900", "library_capsule"});
        if (a->image.empty()) {
          a->image = find_librarycache_image(lc, a->app_id, {"header", "library_header"});
        }
        out.push_back(std::move(*a));
      }
    }
    return out;
  }

}  // namespace platf::linux_vr
