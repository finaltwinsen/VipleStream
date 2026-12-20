/**
 * @file src/platform/linux/vr_linux_guard.cpp
 * @brief §VR-GUARD（Linux）：場次期間切換 OpenXR／OpenVR／Vulkan layer 的家目錄設定檔，結束還原。規則見標頭。
 */
// standard includes
#include "src/platform/linux/vr_linux_guard.h"

#include "src/platform/linux/vr_linux_log.h"
#include "src/platform/linux/vr_linux_steam.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>

// lib includes
#include <nlohmann/json.hpp>

// platform includes
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_pidfd_open
  #define __NR_pidfd_open 434
#endif
#ifndef __NR_pidfd_send_signal
  #define __NR_pidfd_send_signal 424
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace platf::linux_vr {

  namespace {
    constexpr int kMarkerVersion = 1;

    struct orig_t {
      std::string kind;  ///< absent／file／symlink
      std::string content;  ///< kind＝file
      std::string link;  ///< kind＝symlink
      unsigned int mode = 0644;  ///< kind＝file 原本的權限位元（§REVIEW-1215 R009：還原時要寫回原權限）
    };

    orig_t snapshot(const fs::path &p) {
      orig_t o;
      std::error_code ec;
      const fs::file_status st = fs::symlink_status(p, ec);
      if (ec || !fs::exists(st)) {
        o.kind = "absent";
        return o;
      }
      if (fs::is_symlink(st)) {
        o.kind = "symlink";
        o.link = fs::read_symlink(p, ec).string();
        return o;
      }
      // §REVIEW-1213 M23：原本不看開檔成功與否。檔案在但讀不到（例：以前用 sudo 跑過、留下 root:root 0600）時內容是空字串、
      // kind 仍是 file：標記檔記成「原本是空檔」，收場還原時把使用者的設定截成 0 位元組（還回報 restored）；
      // 下一場又因為 0 位元組被當成殘留刪掉。讀不到就標成 unreadable，guard_switch 直接失敗、什麼都不改。
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        o.kind = "unreadable";
        return o;
      }
      std::ostringstream ss;
      ss << in.rdbuf();
      if (in.bad()) {
        o.kind = "unreadable";
        return o;
      }
      o.kind = "file";
      o.content = ss.str();
      // §REVIEW-1215 R009：write_atomic 固定建 0644，不記原本權限的話還原會把使用者的 0600／0660 改掉
      struct stat sb {};
      if (::stat(p.c_str(), &sb) == 0) {
        o.mode = static_cast<unsigned int>(sb.st_mode & 07777);
      }
      return o;
    }

    /// 讀內容（符號連結就讀它指到的檔）；讀不到回 false
    bool read_all(const fs::path &p, std::string *out) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return false;
      }
      std::ostringstream ss;
      ss << in.rdbuf();
      *out = ss.str();
      return true;
    }

    bool fsync_fd(int fd, const fs::path &p, std::string *err) {
      while (::fsync(fd) < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (err) {
          *err = "fsync " + p.string() + ": " + std::strerror(errno);
        }
        return false;
      }
      return true;
    }

    bool fsync_dir(const fs::path &dir, std::string *err) {
      if (dir.empty()) {
        return true;
      }
      const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (dfd < 0) {
        if (err) {
          *err = "open dir " + dir.string() + ": " + std::strerror(errno);
        }
        return false;
      }
      const bool ok = fsync_fd(dfd, dir, err);
      ::close(dfd);
      return ok;
    }

    /// 寫暫存檔 → fsync(檔) → rename → fsync(目錄)。路徑本身是符號連結時，換掉的是連結（不寫到它指的檔）
    /// mode 是套用到暫存檔的權限位元（預設 0644）。§REVIEW-1215 R009：原本固定 0644，還原會改掉原權限。
    bool write_atomic(const fs::path &p, const std::string &data, std::string *err, unsigned int mode = 0644) {
      std::error_code ec;
      fs::create_directories(p.parent_path(), ec);
      if (ec) {
        *err = "mkdir " + p.parent_path().string() + ": " + ec.message();
        return false;
      }
      const fs::path tmp = p.string() + ".viple-tmp." + std::to_string(::getpid());
      fs::remove(tmp, ec);
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
      if (fd < 0) {
        *err = "open " + tmp.string() + ": " + std::strerror(errno);
        return false;
      }
      size_t off = 0;
      while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          *err = "write " + tmp.string() + ": " + std::strerror(errno);
          ::close(fd);
          fs::remove(tmp, ec);
          return false;
        }
        off += (size_t) n;
      }
      if (::fchmod(fd, static_cast<mode_t>(mode & 07777u)) != 0) {
        *err = "fchmod " + tmp.string() + ": " + std::strerror(errno);
        ::close(fd);
        fs::remove(tmp, ec);
        return false;
      }
      if (!fsync_fd(fd, tmp, err)) {
        ::close(fd);
        fs::remove(tmp, ec);
        return false;
      }
      if (::close(fd) < 0) {
        *err = "close " + tmp.string() + ": " + std::strerror(errno);
        fs::remove(tmp, ec);
        return false;
      }
      fs::rename(tmp, p, ec);
      if (ec) {
        *err = "rename " + tmp.string() + ": " + ec.message();
        fs::remove(tmp, ec);
        return false;
      }
      return fsync_dir(p.parent_path(), err);
    }

    void remove_empty_parents(const fs::path &file_path, int max_levels) {
      fs::path dir = file_path.parent_path();
      for (int up = 0; up < max_levels && !dir.empty(); ++up, dir = dir.parent_path()) {
        std::error_code dec;
        if (!fs::is_directory(dir, dec) || !fs::is_empty(dir, dec) || !fs::remove(dir, dec)) {
          break;
        }
      }
    }

    std::string json_str(const json &j, const char *key) {
      const auto it = j.find(key);
      return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
    }

    bool is_path_under(const fs::path &p, const fs::path &root) {
      if (p.empty() || root.empty()) {
        return false;
      }
      std::vector<std::string> pc, rc;
      for (const auto &part : p.lexically_normal()) {
        const std::string s = part.string();
        if (!s.empty() && s != ".") {
          pc.push_back(s);
        }
      }
      for (const auto &part : root.lexically_normal()) {
        const std::string s = part.string();
        if (!s.empty() && s != ".") {
          rc.push_back(s);
        }
      }
      if (rc.empty() || pc.size() < rc.size()) {
        return false;
      }
      for (size_t i = 0; i < rc.size(); ++i) {
        if (pc[i] != rc[i]) {
          return false;
        }
      }
      return true;
    }

    bool is_our_vr_path(const std::string &raw, const fs::path &our_vr_root, const fs::path &target_exact, const char *exact_filename) {
      if (raw.empty()) {
        return false;
      }
      const fs::path p = fs::path(raw).lexically_normal();
      if (is_path_under(p, our_vr_root)) {
        return true;
      }
      if (!target_exact.empty() && p == target_exact.lexically_normal()) {
        return true;
      }
      if (exact_filename && p.filename() == exact_filename) {
        // §REVIEW-1213 M23：原本只要檔名相同（任何目錄下的 libviple_openxr.so）就算殘留，使用者自己建的同名 runtime 會被
        // 當成殘留、收場時整個 json 被刪掉。只認兩種：我們的部署目錄形狀（…/viplestream/vr/…，data_home 換過的舊部署），
        // 或指到的檔已經不在（舊版、AppImage 的暫時掛載點）。
        bool deploy_layout = false;
        std::string prev;
        for (const auto &part : p.parent_path()) {
          if (prev == "viplestream" && part == "vr") {
            deploy_layout = true;
            break;
          }
          prev = part.string();
        }
        if (deploy_layout) {
          return true;
        }
        std::error_code ec;
        const bool present = fs::exists(p, ec);
        return !ec && !present;
      }
      return false;
    }

    bool is_manifest_leftover(const orig_t &o, const char *section, const fs::path &our_vr_root, const fs::path &target_exact, const char *exact_filename, std::string *why) {
      if (o.kind != "file") {
        return false;
      }
      if (o.content.empty()) {
        *why = "0-byte file";
        return true;
      }
      const json j = json::parse(o.content, nullptr, false);
      if (j.is_discarded() || !j.is_object()) {
        *why = "unparsable JSON";
        return true;
      }
      const auto it = j.find(section);
      if (it != j.end() && it->is_object()) {
        const std::string lib = json_str(*it, "library_path");
        if (is_our_vr_path(lib, our_vr_root, target_exact, exact_filename)) {
          *why = "points at " + lib;
          return true;
        }
      }
      return false;
    }

    fs::path find_steamvr_runtime(const guard_paths_t &paths) {
      const fs::path steam_root = find_steam_root(paths.home, paths.data_home);
      if (steam_root.empty()) {
        return {};
      }
      std::string vdf;
      if (!read_all(steam_root / "steamapps" / "libraryfolders.vdf", &vdf)) {
        read_all(steam_root / "config" / "libraryfolders.vdf", &vdf);
      }
      for (const fs::path &lib : parse_library_folders(vdf, steam_root)) {
        std::string acf;
        if (!read_all(lib / "steamapps" / "appmanifest_250820.acf", &acf)) {
          continue;
        }
        const auto app = parse_app_manifest(acf);
        if (!app || !app_fully_installed(app->state_flags) || app->install_dir.empty() || app->install_dir.is_absolute()) {
          continue;
        }
        const std::string dir_str = app->install_dir.string();
        if (dir_str.find('/') != std::string::npos || dir_str.find("..") != std::string::npos) {
          continue;
        }
        const fs::path cand = lib / "steamapps" / "common" / app->install_dir;
        std::error_code ec;
        if (fs::is_directory(cand, ec)) {
          return cand;
        }
      }
      return {};
    }

    json entry_json(const fs::path &path, const orig_t &o, const std::string &written) {
      return json {{"path", path.string()}, {"orig", o.kind}, {"content", o.content}, {"link", o.link}, {"written", written}, {"mode", o.mode}};
    }

    /// 還原一個檔（標記檔裡的一筆）
    guard_file_result_t restore_one(const json &e) {
      guard_file_result_t r;
      r.path = e.value("path", std::string());
      const std::string kind = e.value("orig", std::string());
      const std::string written = e.value("written", std::string());
      std::error_code ec;
      const fs::file_status st = fs::symlink_status(r.path, ec);
      if (ec || !fs::exists(st)) {
        r.action = "skipped-missing";
        r.detail = "our file is gone; leaving it";
        return r;
      }
      std::string now;
      if (fs::is_symlink(st) || !read_all(r.path, &now) || now != written) {
        r.action = "skipped-changed";
        r.detail = "changed since the session started; leaving it";
        return r;
      }
      std::string err;
      if (kind == "absent") {
        fs::remove(r.path, ec);
        r.action = ec ? "failed" : "removed";
        r.detail = ec ? ec.message() : "";
        if (!ec) {
          // 原本沒有這個檔：切換時建的目錄（openxr/1、openxr、vulkan/implicit_layer.d…）空了就一起收掉，往上最多兩層。
          // fs::remove 對非空目錄不動，使用者原本就有東西的目錄不受影響（12-07 端到端 F6）
          remove_empty_parents(r.path, 2);
          fsync_dir(r.path.parent_path(), nullptr);
        }
      } else if (kind == "symlink") {
        fs::remove(r.path, ec);
        if (!ec) {
          fs::create_symlink(e.value("link", std::string()), r.path, ec);
        }
        if (!ec) {
          fsync_dir(r.path.parent_path(), nullptr);
        }
        r.action = ec ? "failed" : "relinked";
        r.detail = ec ? ec.message() : e.value("link", std::string());
      } else if (kind == "file" && e.contains("content") && e["content"].is_string()) {
        unsigned int mode = 0644;  // 舊版標記檔沒有 mode：照原本行為 0644
        if (e.contains("mode") && e["mode"].is_number_unsigned()) {
          mode = e["mode"].get<unsigned int>() & 07777u;
        }
        const bool ok = write_atomic(r.path, e["content"].get<std::string>(), &err, mode);
        r.action = ok ? "restored" : "failed";
        r.detail = err;
      } else {
        // §REVIEW-1213 M23：標記檔裡沒有原內容（或種類不認得）時不要寫空字串蓋掉，留著並記下來
        r.action = "failed";
        r.detail = "marker entry has no original content (orig=" + kind + "); leaving the file";
      }
      return r;
    }

    std::string env_or(const char *name) {
      const char *v = std::getenv(name);
      return v && *v ? std::string(v) : std::string();
    }
  }  // namespace

  guard_paths_t guard_paths_t::from_env(const fs::path &state_dir) {
    guard_paths_t p;
    const std::string home = env_or("HOME");
    const std::string xc = env_or("XDG_CONFIG_HOME");
    const std::string xd = env_or("XDG_DATA_HOME");
    p.config_home = !xc.empty() ? fs::path(xc) : fs::path(home) / ".config";
    p.data_home = !xd.empty() ? fs::path(xd) : fs::path(home) / ".local" / "share";
    p.marker = state_dir / "vr_guard.json";
    p.home = home;
    return p;
  }

  fs::path guard_openxr_path(const guard_paths_t &p) {
    return p.config_home / "openxr" / "1" / "active_runtime.json";
  }

  fs::path guard_openvr_path(const guard_paths_t &p) {
    return p.config_home / "openvr" / "openvrpaths.vrpath";
  }

  fs::path guard_layer_manifest_path(const guard_paths_t &p) {
    return p.data_home / "vulkan" / "implicit_layer.d" / "VkLayer_viple_dualgpu.json";
  }

  fs::path guard_loader_settings_path(const guard_paths_t &p) {
    // 容器裡沒有 XDG_CONFIG_HOME、HOME 是共用的：loader 讀 $HOME/.config/vulkan/loader_settings.d（1.4.363 實測）
    return p.config_home / "vulkan" / "loader_settings.d" / "vk_loader_settings.json";
  }

  std::string guard_loader_settings_json(const std::vector<std::pair<std::string, fs::path>> &overlay) {
    json layers = json::array();
    for (const auto &[name, manifest] : overlay) {
      // loader 用 name＋library_path 比對；path 指家目錄裡 Steam 自己的 manifest（容器裡也讀得到，pressure-vessel 匯入的副本 library_path 相同）
      layers.push_back({{"control", "off"}, {"name", name}, {"path", manifest.string()}, {"treat_as_implicit_manifest", true}});
    }
    // 沒列到的 layer（一卡一眼 layer、fossilize、NVIDIA 的）照 loader 原本的找法與順序；少了這一筆它們全都不會載入
    layers.push_back({{"control", "unordered_layer_location"}});
    const json j = {{"file_format_version", "1.0.0"}, {"settings", {{"layers", layers}}}};
    return j.dump(2) + "\n";
  }

  std::string guard_openxr_json(const fs::path &runtime_so) {
    const json j = {{"file_format_version", "1.0.0"}, {"runtime", {{"name", "VipleStream VR"}, {"library_path", runtime_so.string()}}}};
    return j.dump(2) + "\n";
  }

  std::string guard_layer_manifest_json(const fs::path &layer_so, uint32_t steam_appid) {
    json layer = {
      {"name", "VK_LAYER_VIPLE_dualgpu"},
      {"type", "GLOBAL"},
      {"library_path", layer_so.string()},
      {"api_version", "1.3.0"},
      {"implementation_version", "2"},
      {"description", "VipleStream dual-GPU layer: one eye per graphics card (only during a VipleStream VR session)"},
      // implicit layer 一定要有 disable_environment：使用者或開發時的緊急關閉
      {"disable_environment", {{"VIPLE_VR_LAYER_DISABLE", "1"}}},
    };
    if (steam_appid != 0) {
      // Steam 對它開的遊戲整棵行程都設 SteamAppId：只有這一場的遊戲會載入（layer 另外還會跟 server 核對一次）
      layer["enable_environment"] = {{"SteamAppId", std::to_string(steam_appid)}};
    }
    const json j = {{"file_format_version", "1.2.0"}, {"layer", layer}};
    return j.dump(2) + "\n";
  }

  bool guard_openvr_json(const std::string &original, const fs::path &xrizer_dir, std::string *out, std::string *err) {
    json j;
    if (original.find_first_not_of(" \t\r\n") == std::string::npos) {
      // 不存在（或空檔）：照 vrpathreg 的格式建一份
      j = {{"config", json::array()}, {"external_drivers", nullptr}, {"jsonid", "vrpathreg"}, {"log", json::array()}, {"version", 1}};
    } else {
      j = json::parse(original, nullptr, false);
      if (j.is_discarded() || !j.is_object()) {
        if (err) {
          *err = "openvrpaths.vrpath is not a JSON object; not touching it";
        }
        return false;
      }
    }
    j["runtime"] = json::array({xrizer_dir.string()});
    *out = j.dump(1, '\t') + "\n";
    return true;
  }

  bool guard_pending(const guard_paths_t &paths) {
    std::error_code ec;
    return fs::exists(paths.marker, ec);
  }

  guard_result_t guard_restore(const guard_paths_t &paths) {
    guard_result_t res;
    std::string text;
    if (!guard_pending(paths)) {
      res.ok = true;
      return res;
    }
    if (!read_all(paths.marker, &text)) {
      res.error = "cannot read " + paths.marker.string();
      return res;
    }
    const json m = json::parse(text, nullptr, false);
    if (m.is_discarded() || !m.is_object() || !m.contains("entries") || !m["entries"].is_array()) {
      res.error = "marker " + paths.marker.string() + " is damaged; leaving the files as they are";
      BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << res.error;
      std::error_code ec;
      fs::rename(paths.marker, paths.marker.string() + ".damaged", ec);
      return res;
    }
    bool all_ok = true;
    // 反向還原（後改的先還）
    const json &entries = m["entries"];
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
      guard_file_result_t r = restore_one(*it);
      all_ok = all_ok && r.action != "failed";
      BOOST_LOG(info) << "[VIPLE-VR-GUARD] restore " << r.path.string() << " result=" << r.action << (r.detail.empty() ? "" : " (" + r.detail + ")");
      res.files.push_back(std::move(r));
    }
    std::error_code ec;
    if (all_ok) {
      fs::remove(paths.marker, ec);
    }
    res.ok = all_ok;
    if (!all_ok) {
      res.error = "some files could not be restored; the marker is kept for the next start";
    }
    return res;
  }

  guard_result_t guard_switch(const guard_paths_t &paths, const guard_targets_t &targets) {
    guard_result_t res;
    if (guard_pending(paths)) {
      const guard_result_t prev = guard_restore(paths);
      if (!prev.ok) {
        res.error = "previous session's files are not restored: " + prev.error;
        return res;
      }
    }
    if (targets.runtime_so.empty() || targets.xrizer_dir.empty()) {
      res.error = "runtime or xrizer path missing";
      return res;
    }

    struct plan_t {
      fs::path path;
      orig_t orig;
      std::string data;
    };
    std::vector<plan_t> plans;
    const fs::path our_vr_root = paths.data_home / "viplestream" / "vr";
    std::string leftover_why;

    const fs::path xr = guard_openxr_path(paths);
    orig_t xo = snapshot(xr);
    if (is_manifest_leftover(xo, "runtime", our_vr_root, targets.runtime_so, kVrRuntimeFile, &leftover_why)) {
      BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << xr.string() << " looked like a leftover from an earlier session (" << leftover_why << "); treating as absent";
      xo.kind = "absent";
      xo.content.clear();
      xo.link.clear();
    }
    plans.push_back({xr, std::move(xo), guard_openxr_json(targets.runtime_so)});

    const fs::path vr = guard_openvr_path(paths);
    plan_t vp {vr, snapshot(vr), {}};
    std::string base;
    // 符號連結就讀它指的檔（Steam 的安裝有時把整個 openvr 目錄連到別處）
    // §REVIEW-1213 M23：一般檔讀不到就不切換（原本忽略回傳值，用空內容重建 openvrpaths.vrpath）。
    // 符號連結指到不存在的檔照舊（當成空的重建，收場時重新連回去）。
    if (vp.orig.kind != "absent" && !read_all(vr, &base) && vp.orig.kind == "file") {
      res.error = "cannot read " + vr.string() + "; not switching";
      return res;
    }
    if (vp.orig.kind == "file") {
      json vj = json::parse(vp.orig.content, nullptr, false);
      if (!vj.is_discarded() && vj.is_object() && vj.contains("runtime") && vj["runtime"].is_array()) {
        bool had_ours = false;
        json kept = json::array();
        for (const auto &item : vj["runtime"]) {
          if (item.is_string() && is_our_vr_path(item.get<std::string>(), our_vr_root, targets.xrizer_dir, nullptr)) {
            had_ours = true;
          } else {
            kept.push_back(item);
          }
        }
        if (had_ours) {
          std::string treated;
          if (!kept.empty()) {
            vj["runtime"] = std::move(kept);
            treated = "the vrpath with our runtime entry removed";
          } else if (const fs::path steamvr = find_steamvr_runtime(paths); !steamvr.empty()) {
            vj["runtime"] = json::array({steamvr.string()});
            treated = "reset to SteamVR runtime (" + steamvr.string() + ")";
          } else {
            vj["runtime"] = json::array();
            treated = "the vrpath with our runtime entry removed";
          }
          BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << vr.string() << " looked like a leftover from an earlier session; treating as " << treated;
          vp.orig.content = vj.dump(1, '\t') + "\n";
          base = vp.orig.content;
        }
      }
    }
    std::string err;
    if (!guard_openvr_json(base, targets.xrizer_dir, &vp.data, &err)) {
      res.error = err;
      return res;
    }
    plans.push_back(std::move(vp));

    const fs::path lm = guard_layer_manifest_path(paths);
    bool remove_stale_lm = false;
    if (!targets.layer_so.empty()) {
      orig_t lo = snapshot(lm);
      if (is_manifest_leftover(lo, "layer", our_vr_root, targets.layer_so, kVrLayerFile, &leftover_why)) {
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << lm.string() << " looked like a leftover from an earlier session (" << leftover_why << "); treating as absent";
        lo.kind = "absent";
        lo.content.clear();
        lo.link.clear();
      }
      plans.push_back({lm, std::move(lo), guard_layer_manifest_json(targets.layer_so, targets.steam_appid)});
    } else {
      const orig_t lo = snapshot(lm);
      if (is_manifest_leftover(lo, "layer", our_vr_root, targets.layer_so, kVrLayerFile, &leftover_why)) {
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << lm.string() << " looked like a leftover from an earlier session (" << leftover_why << "); treating as absent";
        remove_stale_lm = true;
      }
    }

    // §VR-OVERLAY-OFF：Steam overlay 的 Vulkan layer 在開場的 present 裡等 gameoverlayui 等到卡死（標頭）。單卡也會卡，不綁 layer_so
    if (targets.steam_overlay_off && targets.steam_appid != 0) {
      const fs::path layer_dir = paths.data_home / "vulkan" / "implicit_layer.d";
      std::vector<std::pair<std::string, fs::path>> overlay;
      for (const auto &[name, file] : {std::pair {"VK_LAYER_VALVE_steam_overlay_64", "steamoverlay_x86_64.json"},
                                       std::pair {"VK_LAYER_VALVE_steam_overlay_32", "steamoverlay_i386.json"}}) {
        std::error_code ec;
        if (fs::is_regular_file(layer_dir / file, ec)) {
          overlay.emplace_back(name, layer_dir / file);
        }
      }
      const fs::path ls = guard_loader_settings_path(paths);
      orig_t lo = snapshot(ls);
      if (overlay.empty()) {
        BOOST_LOG(info) << "[VIPLE-VR-GUARD] no Steam overlay layer manifest in " << layer_dir.string() << "; loader settings not needed";
      } else {
        const std::string desired = guard_loader_settings_json(overlay);
        if (lo.kind == "file" && lo.content == desired) {
          BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << ls.string() << " looked like a leftover from an earlier session; treating as absent";
          lo.kind = "absent";
          lo.content.clear();
        }
        if (lo.kind != "absent") {
          // 使用者自己的（vkconfig 寫的）設定檔：不覆蓋，overlay 照舊載入（可能在開場卡住）
          BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << ls.string() << " already exists; leaving it - the Steam overlay stays in the game";
        } else {
          plans.push_back({ls, std::move(lo), desired});
        }
      }
    }

    // §REVIEW-1213 M23：任何一個原檔讀不到就整個不切換（不寫標記檔、不改任何檔）
    for (const plan_t &p : plans) {
      if (p.orig.kind == "unreadable") {
        res.error = "cannot read " + p.path.string() + "; not switching";
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << res.error;
        return res;
      }
    }

    // 先寫標記檔，之後才改設定檔（中途當掉，下次啟動也知道要還原什麼）
    json m = {{"version", kMarkerVersion}, {"entries", json::array()}};
    for (const plan_t &p : plans) {
      m["entries"].push_back(entry_json(p.path, p.orig, p.data));
    }
    if (!write_atomic(paths.marker, m.dump(1) + "\n", &err)) {
      res.error = "cannot write marker: " + err;
      return res;
    }

    if (remove_stale_lm) {
      std::error_code ec;
      fs::remove(lm, ec);
      if (!ec) {
        remove_empty_parents(lm, 2);
        fsync_dir(lm.parent_path(), nullptr);
      }
    }

    for (size_t i = 0; i < plans.size(); ++i) {
      const unsigned int mode = plans[i].orig.kind == "file" ? plans[i].orig.mode : 0644u;
      if (!write_atomic(plans[i].path, plans[i].data, &err, mode)) {
        res.error = "cannot write " + plans[i].path.string() + ": " + err;
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] " << res.error << "; rolling back";
        // 標記檔裡還沒寫到的那幾筆內容和現在的不同，restore_one 會跳過它們，只還原已經寫的
        guard_restore(paths);
        return res;
      }
      res.files.push_back({plans[i].path, "written", plans[i].orig.kind});
      BOOST_LOG(info) << "[VIPLE-VR-GUARD] switch " << plans[i].path.string() << " (was " << plans[i].orig.kind << ")";
    }
    res.ok = true;
    return res;
  }

  // ── 衝突 ──────────────────────────────────────────────────────────

  namespace {
    std::string_view trim_comm_view(std::string_view comm) {
      while (!comm.empty() && (comm.back() == '\n' || comm.back() == ' ')) {
        comm.remove_suffix(1);
      }
      return comm;
    }

    int64_t proc_age_ms(const fs::path &proc_dir) {
      std::string stat_text;
      if (!read_all(proc_dir / "stat", &stat_text)) {
        return -1;
      }
      uint64_t start_ticks = 0;
      if (!parse_proc_stat_starttime(stat_text, &start_ticks)) {
        return -1;
      }
      const long clk_tck = ::sysconf(_SC_CLK_TCK);
      if (clk_tck <= 0) {
        return -1;
      }
      struct timespec ts {};
      if (::clock_gettime(CLOCK_BOOTTIME, &ts) != 0 && ::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return -1;
      }
      const uint64_t now_ms = static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec / 1000000L);
      const uint64_t hz = static_cast<uint64_t>(clk_tck);
      const uint64_t start_ms = (start_ticks / hz) * 1000u + ((start_ticks % hz) * 1000u) / hz;
      if (now_ms < start_ms) {
        return -1;
      }
      const uint64_t diff = now_ms - start_ms;
      const uint64_t cap = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
      return static_cast<int64_t>(diff > cap ? cap : diff);
    }

    std::string pick_runtime_who(other_runtime_kind_e kind, const std::vector<runtime_proc_t> &procs) {
      auto fmt = [](const runtime_proc_t &p) {
        return p.comm + "(" + std::to_string(p.pid) + ")";
      };
      if (kind == other_runtime_kind_e::steamvr_in_use) {
        for (const auto &p : procs) {
          if (is_vrcompositor_comm(p.comm)) {
            return fmt(p);
          }
        }
      } else if (kind == other_runtime_kind_e::other) {
        for (const auto &p : procs) {
          if (p.comm == "monado-service" || p.comm == "wivrn-server") {
            return fmt(p);
          }
        }
      } else if (kind == other_runtime_kind_e::steamvr_idle) {
        for (const auto &p : procs) {
          if (p.comm == "vrmonitor") {
            return fmt(p);
          }
        }
        for (const auto &p : procs) {
          if (p.comm == "vrserver") {
            return fmt(p);
          }
        }
      }
      return procs.empty() ? std::string() : fmt(procs.front());
    }

    bool signal_runtime_proc(pid_t pid, uid_t uid, std::string_view expected_comm, int sig) {
      if (pid <= 0) {
        return false;
      }
      const fs::path dir = fs::path("/proc") / std::to_string(pid);
      const int fd = static_cast<int>(::syscall(__NR_pidfd_open, pid, 0));
      const int open_err = fd < 0 ? errno : 0;
      std::string status;
      std::string comm;
      bool match = false;
      if (read_all(dir / "status", &status) && read_all(dir / "comm", &comm)) {
        const size_t u = status.find("\nUid:");
        if (u != std::string::npos && static_cast<uid_t>(std::strtoul(status.c_str() + u + 5, nullptr, 10)) == uid &&
            trim_comm_view(comm) == expected_comm) {
          match = true;
        }
      }
      if (!match) {
        if (fd >= 0) {
          ::close(fd);
        }
        return false;
      }
      if (fd >= 0) {
        const long r = ::syscall(__NR_pidfd_send_signal, fd, sig, nullptr, 0);
        ::close(fd);
        return r == 0;
      }
      if (open_err == ENOSYS) {
        return ::kill(pid, sig) == 0;
      }
      return false;
    }

    bool has_steamvr_proc(const std::vector<runtime_proc_t> &procs) {
      for (const auto &p : procs) {
        if (p.comm == "vrmonitor" || p.comm == "vrserver" || is_vrcompositor_comm(p.comm)) {
          return true;
        }
      }
      return false;
    }
  }  // namespace

  bool is_vrcompositor_comm(std::string_view comm) {
    // 用字首比：ALVR 的正式版把 Valve 的程式改名成 vrcompositor.real 再由自己的 wrapper 執行，/proc/<pid>/comm 最多 15 個字元，
    // 看到的是「vrcompositor.re」。完全相等才算的話，有人正用 ALVR 在玩也會被當成「SteamVR 開著但沒有頭盔」而關掉。
    return trim_comm_view(comm).starts_with("vrcompositor");
  }

  bool is_vr_runtime_process(const std::string &comm) {
    const std::string_view c = trim_comm_view(comm);
    if (is_vrcompositor_comm(c)) {
      return true;
    }
    // vrserver／vrcompositor 是 SteamVR；monado-service、wivrn-server 是 Linux 上另外兩套常見的 OpenXR runtime
    static const char *const kNames[] = {"vrserver", "vrmonitor", "monado-service", "wivrn-server"};
    for (const char *n : kNames) {
      if (c == n) {
        return true;
      }
    }
    return false;
  }

  other_runtime_kind_e classify_other_runtime(const std::vector<runtime_proc_t> &procs) {
    bool has_idle = false;
    bool has_other = false;
    for (const auto &p : procs) {
      const std::string_view c = trim_comm_view(p.comm);
      if (is_vrcompositor_comm(c)) {
        return other_runtime_kind_e::steamvr_in_use;
      }
      if (c == "monado-service" || c == "wivrn-server") {
        has_other = true;
      } else if (c == "vrserver" || c == "vrmonitor") {
        has_idle = true;
      }
    }
    if (has_other) {
      return other_runtime_kind_e::other;
    }
    if (has_idle) {
      return other_runtime_kind_e::steamvr_idle;
    }
    return other_runtime_kind_e::none;
  }

  int64_t steamvr_idle_age_ms(const std::vector<runtime_proc_t> &procs) {
    auto min_age_for = [&](std::string_view target) {
      int64_t best = -1;
      for (const auto &p : procs) {
        if (trim_comm_view(p.comm) == target && p.age_ms >= 0 && (best < 0 || p.age_ms < best)) {
          best = p.age_ms;
        }
      }
      return best;
    };
    const int64_t svr = min_age_for("vrserver");
    if (svr >= 0) {
      return svr;
    }
    return min_age_for("vrmonitor");
  }

  bool parse_proc_stat_starttime(std::string_view stat, uint64_t *ticks_out) {
    const size_t rp = stat.rfind(')');
    if (rp == std::string_view::npos) {
      return false;
    }
    size_t pos = rp + 1;
    // ')' 之後第 1 欄是 state（整行第 3 欄），starttime 是整行第 22 欄＝這裡的第 20 欄（0-based index 19）
    for (int field = 0; field < 20; ++field) {
      while (pos < stat.size() && (stat[pos] == ' ' || stat[pos] == '\t' || stat[pos] == '\r' || stat[pos] == '\n')) {
        ++pos;
      }
      if (pos >= stat.size()) {
        return false;
      }
      const size_t start = pos;
      while (pos < stat.size() && stat[pos] != ' ' && stat[pos] != '\t' && stat[pos] != '\r' && stat[pos] != '\n') {
        ++pos;
      }
      if (field == 19) {
        uint64_t v = 0;
        for (size_t i = start; i < pos; ++i) {
          const char ch = stat[i];
          if (ch < '0' || ch > '9') {
            return false;
          }
          v = v * 10u + static_cast<uint64_t>(ch - '0');
        }
        if (ticks_out) {
          *ticks_out = v;
        }
        return true;
      }
    }
    return false;
  }

  other_runtime_t other_vr_runtime_status() {
    other_runtime_t out;
    const uid_t me = ::getuid();
    std::error_code ec;
    for (auto it = fs::directory_iterator("/proc", ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) {
        continue;
      }
      std::string comm;
      if (!read_all(it->path() / "comm", &comm) || !is_vr_runtime_process(comm)) {
        continue;
      }
      // 只看自己的行程（別的帳號的 SteamVR 不影響這個帳號的設定檔）
      std::string status;
      if (!read_all(it->path() / "status", &status)) {
        continue;
      }
      const size_t u = status.find("\nUid:");
      if (u == std::string::npos || (uid_t) std::strtoul(status.c_str() + u + 5, nullptr, 10) != me) {
        continue;
      }
      runtime_proc_t rp;
      rp.pid = static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10));
      rp.comm = std::string(trim_comm_view(comm));
      rp.age_ms = proc_age_ms(it->path());
      out.procs.push_back(std::move(rp));
    }
    out.kind = classify_other_runtime(out.procs);
    if (out.kind != other_runtime_kind_e::none) {
      out.who = pick_runtime_who(out.kind, out.procs);
    }
    return out;
  }

  bool other_vr_runtime_running(std::string *who) {
    const other_runtime_t rt = other_vr_runtime_status();
    if (rt.kind == other_runtime_kind_e::none) {
      return false;
    }
    if (who) {
      *who = rt.who;
    }
    return true;
  }

  bool close_idle_steamvr(int64_t *elapsed_ms_out, std::string *who_out, const std::function<bool()> &stop_requested) {
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    auto set_elapsed = [&]() {
      if (elapsed_ms_out) {
        *elapsed_ms_out = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
      }
    };
    other_runtime_t rt = other_vr_runtime_status();
    if (rt.kind == other_runtime_kind_e::steamvr_in_use) {
      if (who_out) {
        *who_out = rt.who;
      }
      set_elapsed();
      return false;
    }
    if (!has_steamvr_proc(rt.procs)) {
      set_elapsed();
      return true;
    }
    const uid_t me = ::getuid();
    bool sent_monitor = false;
    for (const auto &p : rt.procs) {
      if (p.comm == "vrmonitor") {
        sent_monitor = signal_runtime_proc(p.pid, me, "vrmonitor", SIGTERM) || sent_monitor;
      }
    }
    if (!sent_monitor) {
      for (const auto &p : rt.procs) {
        if (p.comm == "vrserver") {
          signal_runtime_proc(p.pid, me, "vrserver", SIGTERM);
        }
      }
    }
    const auto deadline = t0 + std::chrono::seconds(8);
    while (clock::now() < deadline) {
      if (stop_requested && stop_requested()) {
        set_elapsed();
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      rt = other_vr_runtime_status();
      if (rt.kind == other_runtime_kind_e::steamvr_in_use) {
        if (who_out) {
          *who_out = rt.who;
        }
        set_elapsed();
        return false;
      }
      if (!has_steamvr_proc(rt.procs)) {
        set_elapsed();
        return true;
      }
    }
    if (who_out) {
      *who_out = rt.who;
    }
    set_elapsed();
    return false;
  }

  // ── 部署 ──────────────────────────────────────────────────────────

  fs::path server_exe_dir() {
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) {
      return {};
    }
    buf[n] = '\0';
    return fs::path(buf).parent_path();
  }

  fs::path find_vr_ptx(const fs::path &exe_dir) {
    if (exe_dir.empty()) {
      return {};
    }
    const fs::path cands[] = {exe_dir, exe_dir / "vr", exe_dir / ".." / "lib" / "viplestream" / "vr", exe_dir / ".." / "lib" / "vr"};
    for (const fs::path &c : cands) {
      std::error_code ec;
      if (fs::is_regular_file(c / kVrPtxFile, ec)) {
        const fs::path n = fs::weakly_canonical(c / kVrPtxFile, ec);
        return ec ? c / kVrPtxFile : n;
      }
    }
    return {};
  }

  fs::path find_vr_assets(const fs::path &exe_dir, std::string *why) {
    if (exe_dir.empty()) {
      // §REVIEW-1215 R009：比照 find_vr_ptx；exe_dir 空時候選會變成相對路徑，相對於目前工作目錄找檔
      if (why) {
        *why = "server executable directory is unknown";
      }
      return {};
    }
    const fs::path cands[] = {exe_dir / "vr", exe_dir / ".." / "lib" / "viplestream" / "vr", exe_dir / ".." / "lib" / "vr"};
    std::string seen;
    for (const fs::path &c : cands) {
      std::error_code ec;
      const fs::path n = fs::weakly_canonical(c, ec);
      const fs::path d = ec ? c : n;
      if (fs::is_regular_file(d / kVrRuntimeFile, ec) && fs::is_regular_file(d / kVrXrizerClient, ec)) {
        return d;
      }
      seen += (seen.empty() ? "" : ", ") + d.string();
    }
    if (why) {
      *why = "no " + std::string(kVrRuntimeFile) + " + " + kVrXrizerClient + " in " + seen;
    }
    return {};
  }

  namespace {
    bool same_content(const fs::path &a, const fs::path &b) {
      std::error_code ec;
      if (!fs::is_regular_file(a, ec) || !fs::is_regular_file(b, ec) || fs::file_size(a, ec) != fs::file_size(b, ec)) {
        return false;
      }
      std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
      char ba[65536], bb[65536];
      while (fa && fb) {
        fa.read(ba, sizeof(ba));
        fb.read(bb, sizeof(bb));
        if (fa.gcount() != fb.gcount() || std::memcmp(ba, bb, (size_t) fa.gcount()) != 0) {
          return false;
        }
      }
      return fa.eof() && fb.eof();
    }

    /// 一個檔：一樣就跳過，不一樣就暫存檔＋rename，複製後核對
    bool deploy_file(const fs::path &from, const fs::path &to, std::string *err) {
      std::error_code ec;
      if (fs::is_symlink(from, ec)) {
        *err = "refusing symlink " + from.string();
        return false;
      }
      if (same_content(from, to)) {
        return true;
      }
      fs::create_directories(to.parent_path(), ec);
      const fs::path tmp = to.string() + ".viple-tmp." + std::to_string(::getpid());
      fs::copy_file(from, tmp, fs::copy_options::overwrite_existing, ec);
      if (ec) {
        *err = "copy " + from.string() + ": " + ec.message();
        return false;
      }
      fs::permissions(tmp, fs::status(from).permissions(), ec);
      if (!same_content(from, tmp)) {
        fs::remove(tmp, ec);
        *err = "verify failed for " + to.string();
        return false;
      }
      const int fd = ::open(tmp.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
      if (fd < 0) {
        fs::remove(tmp, ec);
        *err = "open " + tmp.string() + ": " + std::strerror(errno);
        return false;
      }
      const bool synced = fsync_fd(fd, tmp, err);
      ::close(fd);
      if (!synced) {
        fs::remove(tmp, ec);
        return false;
      }
      fs::rename(tmp, to, ec);
      if (ec) {
        fs::remove(tmp, ec);
        *err = "rename " + to.string() + ": " + ec.message();
        return false;
      }
      return fsync_dir(to.parent_path(), err);
    }
  }  // namespace

  bool deploy_vr_assets(const fs::path &src, const fs::path &dest_root, const std::string &version, bool want_layer, guard_targets_t *out, std::string *err) {
    const fs::path dst = dest_root / (version.empty() ? std::string("current") : version);
    std::string e;
    if (!deploy_file(src / kVrRuntimeFile, dst / kVrRuntimeFile, &e)) {
      *err = e;
      return false;
    }
    // xrizer：整個目錄（執行檔＋授權文字）
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(src / kVrXrizerDir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (it->is_symlink(ec)) {
        *err = "refusing symlink " + it->path().string();
        return false;
      }
      if (!it->is_regular_file(ec)) {
        continue;
      }
      const fs::path rel = fs::relative(it->path(), src, ec);
      if (ec || !deploy_file(it->path(), dst / rel, &e)) {
        *err = ec ? ec.message() : e;
        return false;
      }
    }
    if (ec) {
      *err = "read " + (src / kVrXrizerDir).string() + ": " + ec.message();
      return false;
    }
    out->runtime_so = dst / kVrRuntimeFile;
    out->xrizer_dir = dst / kVrXrizerDir;
    out->layer_so.clear();
    if (want_layer && fs::is_regular_file(src / kVrLayerFile, ec)) {
      if (!deploy_file(src / kVrLayerFile, dst / kVrLayerFile, &e)) {
        *err = e;
        return false;
      }
      out->layer_so = dst / kVrLayerFile;
    }
    return true;
  }

}  // namespace platf::linux_vr
