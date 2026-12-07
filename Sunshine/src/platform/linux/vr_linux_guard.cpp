/**
 * @file src/platform/linux/vr_linux_guard.cpp
 * @brief §VR-GUARD（Linux）：場次期間切換 OpenXR／OpenVR／Vulkan layer 的家目錄設定檔，結束還原。規則見標頭。
 */
// standard includes
#include "src/platform/linux/vr_linux_guard.h"

#include "src/platform/linux/vr_linux_log.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <system_error>

// lib includes
#include <nlohmann/json.hpp>

// platform includes
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace platf::linux_vr {

  namespace {
    constexpr int kMarkerVersion = 1;

    struct orig_t {
      std::string kind;  ///< absent／file／symlink
      std::string content;  ///< kind＝file
      std::string link;  ///< kind＝symlink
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
      o.kind = "file";
      std::ifstream in(p, std::ios::binary);
      std::ostringstream ss;
      ss << in.rdbuf();
      o.content = ss.str();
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

    /// 暫存檔＋rename。路徑本身是符號連結時，換掉的是連結（不寫到它指的檔）
    bool write_atomic(const fs::path &p, const std::string &data, std::string *err) {
      std::error_code ec;
      fs::create_directories(p.parent_path(), ec);
      if (ec) {
        *err = "mkdir " + p.parent_path().string() + ": " + ec.message();
        return false;
      }
      const fs::path tmp = p.string() + ".viple-tmp." + std::to_string(::getpid());
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
          *err = "open " + tmp.string();
          return false;
        }
        out << data;
        out.flush();
        if (!out) {
          *err = "write " + tmp.string();
          out.close();
          fs::remove(tmp, ec);
          return false;
        }
      }
      fs::rename(tmp, p, ec);
      if (ec) {
        *err = "rename " + tmp.string() + ": " + ec.message();
        fs::remove(tmp, ec);
        return false;
      }
      return true;
    }

    json entry_json(const fs::path &path, const orig_t &o, const std::string &written) {
      return json {{"path", path.string()}, {"orig", o.kind}, {"content", o.content}, {"link", o.link}, {"written", written}};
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
          fs::path dir = r.path.parent_path();
          for (int up = 0; up < 2 && !dir.empty(); ++up, dir = dir.parent_path()) {
            std::error_code dec;
            if (!fs::is_directory(dir, dec) || !fs::is_empty(dir, dec) || !fs::remove(dir, dec)) {
              break;
            }
          }
        }
      } else if (kind == "symlink") {
        fs::remove(r.path, ec);
        if (!ec) {
          fs::create_symlink(e.value("link", std::string()), r.path, ec);
        }
        r.action = ec ? "failed" : "relinked";
        r.detail = ec ? ec.message() : e.value("link", std::string());
      } else {
        const bool ok = write_atomic(r.path, e.value("content", std::string()), &err);
        r.action = ok ? "restored" : "failed";
        r.detail = err;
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

    const fs::path xr = guard_openxr_path(paths);
    plans.push_back({xr, snapshot(xr), guard_openxr_json(targets.runtime_so)});

    const fs::path vr = guard_openvr_path(paths);
    plan_t vp {vr, snapshot(vr), {}};
    std::string base;
    if (vp.orig.kind != "absent") {
      read_all(vr, &base);  // 符號連結就讀它指的檔（Steam 的安裝有時把整個 openvr 目錄連到別處）
    }
    std::string err;
    if (!guard_openvr_json(base, targets.xrizer_dir, &vp.data, &err)) {
      res.error = err;
      return res;
    }
    plans.push_back(std::move(vp));

    if (!targets.layer_so.empty()) {
      const fs::path lm = guard_layer_manifest_path(paths);
      plans.push_back({lm, snapshot(lm), guard_layer_manifest_json(targets.layer_so, targets.steam_appid)});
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

    for (size_t i = 0; i < plans.size(); ++i) {
      if (!write_atomic(plans[i].path, plans[i].data, &err)) {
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

  bool is_vr_runtime_process(const std::string &comm) {
    std::string c = comm;
    while (!c.empty() && (c.back() == '\n' || c.back() == ' ')) {
      c.pop_back();
    }
    // vrserver／vrcompositor 是 SteamVR（vrcompositor 的 comm 會被截成 15 字元以內，仍是全名）；
    // monado-service、wivrn-server 是 Linux 上另外兩套常見的 OpenXR runtime
    static const char *const kNames[] = {"vrserver", "vrcompositor", "vrmonitor", "monado-service", "wivrn-server"};
    for (const char *n : kNames) {
      if (c == n) {
        return true;
      }
    }
    return false;
  }

  bool other_vr_runtime_running(std::string *who) {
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
      while (!comm.empty() && (comm.back() == '\n' || comm.back() == ' ')) {
        comm.pop_back();
      }
      if (who) {
        *who = comm + "(" + name + ")";
      }
      return true;
    }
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
      fs::rename(tmp, to, ec);
      if (ec) {
        fs::remove(tmp, ec);
        *err = "rename " + to.string() + ": " + ec.message();
        return false;
      }
      return true;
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
