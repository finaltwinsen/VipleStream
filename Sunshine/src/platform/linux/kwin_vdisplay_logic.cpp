/**
 * @file src/platform/linux/kwin_vdisplay_logic.cpp
 * @brief §LINUX-VDISP：KWin 虛擬螢幕的純邏輯。說明見標頭。
 */
#include "kwin_vdisplay_logic.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

#include <nlohmann/json.hpp>

#include "src/fruc_display_rate.h"

namespace kwin_vdisplay::logic {

  namespace {
    using json = nlohmann::json;

    void set_err(std::string *err, std::string what) {
      if (err) {
        *err = std::move(what);
      }
    }

    int get_int(const json &j, const char *key, int def = 0) {
      auto it = j.find(key);
      if (it == j.end()) {
        return def;
      }
      if (it->is_number()) {
        return static_cast<int>(std::lround(it->get<double>()));
      }
      if (it->is_string()) {
        try {
          return std::stoi(it->get<std::string>());
        } catch (...) {
          return def;
        }
      }
      return def;
    }

    double get_double(const json &j, const char *key, double def = 0.0) {
      auto it = j.find(key);
      if (it == j.end() || !it->is_number()) {
        return def;
      }
      return it->get<double>();
    }

    bool get_bool(const json &j, const char *key, bool def = false) {
      auto it = j.find(key);
      if (it == j.end() || !it->is_boolean()) {
        return def;
      }
      return it->get<bool>();
    }

    std::string get_string(const json &j, const char *key, std::string def = {}) {
      // §REVIEW-1215 R007：value() 對「存在但型別不是字串」的欄位會丟 type_error；先檢查型別，壞資料就當沒有。
      auto it = j.find(key);
      if (it == j.end() || !it->is_string()) {
        return def;
      }
      return it->get<std::string>();
    }

    std::string id_string(const json &v) {
      if (v.is_string()) {
        return v.get<std::string>();
      }
      if (v.is_number_integer()) {
        return std::to_string(v.get<long long>());
      }
      return {};
    }

    std::string fmt_double(double v) {
      // kscreen-doctor 的縮放參數：整數就不帶小數點（scale.1），否則最多三位小數（scale.1.25）
      if (std::fabs(v - std::round(v)) < 1e-6) {
        return std::to_string(static_cast<long long>(std::llround(v)));
      }
      auto s = std::format("{:.3f}", v);
      while (!s.empty() && s.back() == '0') {
        s.pop_back();
      }
      return s;
    }

    bool same_scale(double a, double b) {
      return std::fabs(a - b) < 0.01;
    }
  }  // namespace

  std::string virtual_output_name() {
    return std::string {k_virtual_prefix} + std::string {k_virtual_name};
  }

  bool is_virtual(const output_t &o) {
    return o.name.starts_with(k_virtual_prefix);
  }

  std::optional<std::vector<output_t>> parse_kscreen_json(std::string_view text, std::string *err) {
    // §REVIEW-1215 R007：整個 parser（不只 json::parse）都包在 try/catch，任何欄位型別例外都只回失敗不讓行程終止。
    try {
      json root = json::parse(text);
      if (!root.is_object() || !root.contains("outputs") || !root["outputs"].is_array()) {
        set_err(err, "no outputs array");
        return std::nullopt;
      }

      std::vector<output_t> out;
      for (const auto &jo : root["outputs"]) {
        if (!jo.is_object()) {
          continue;
        }
        output_t o;
        o.id = get_int(jo, "id");
        o.name = get_string(jo, "name");
        o.connected = get_bool(jo, "connected");
        // KWin 的虛擬輸出不支援停用（kscreen-doctor 顯示 "disable unsupported"），JSON 裡沒有 "enabled"：
        // 接著的就當開著（實測 KWin 6.8.4）
        o.enabled = get_bool(jo, "enabled", o.connected);
        if (auto it = jo.find("currentModeId"); it != jo.end()) {
          o.mode_id = id_string(*it);
        }
        if (auto it = jo.find("pos"); it != jo.end() && it->is_object()) {
          o.x = get_int(*it, "x");
          o.y = get_int(*it, "y");
        }
        o.priority = get_int(jo, "priority");
        o.scale = get_double(jo, "scale", 1.0);
        if (o.scale <= 0.0) {
          o.scale = 1.0;
        }
        if (auto it = jo.find("modes"); it != jo.end() && it->is_array()) {
          for (const auto &jm : *it) {
            if (!jm.is_object()) {
              continue;
            }
            mode_t m;
            if (auto id = jm.find("id"); id != jm.end()) {
              m.id = id_string(*id);
            }
            m.hz = get_double(jm, "refreshRate");
            if (auto sz = jm.find("size"); sz != jm.end() && sz->is_object()) {
              m.width = get_int(*sz, "width");
              m.height = get_int(*sz, "height");
            }
            if (!m.id.empty()) {
              o.modes.push_back(std::move(m));
            }
          }
        }
        // 目前模式的大小與更新率從模式清單查；查不到就退回 "size"（目前模式的像素大小）
        if (auto it = std::find_if(o.modes.begin(), o.modes.end(), [&](const mode_t &m) {
              return m.id == o.mode_id;
            });
            it != o.modes.end()) {
          o.width = it->width;
          o.height = it->height;
          o.hz = it->hz;
        } else if (auto sz = jo.find("size"); sz != jo.end() && sz->is_object()) {
          o.width = get_int(*sz, "width");
          o.height = get_int(*sz, "height");
        }
        if (o.name.empty()) {
          continue;
        }
        out.push_back(std::move(o));
      }
      return out;
    } catch (const std::exception &e) {
      set_err(err, std::string {"json parse: "} + e.what());
      return std::nullopt;
    }
  }

  const output_t *find_output(const std::vector<output_t> &outputs, std::string_view name) {
    for (const auto &o : outputs) {
      if (o.name == name) {
        return &o;
      }
    }
    return nullptr;
  }

  bool refresh_matches(double actual, double requested) {
    if (actual <= 0.0 || requested <= 0.0) {
      return false;
    }
    return std::fabs(actual - requested) <= requested * 0.005;
  }

  std::optional<std::string> find_mode(const output_t &o, int width, int height, double hz) {
    const mode_t *best = nullptr;
    double best_diff = std::numeric_limits<double>::max();
    for (const auto &m : o.modes) {
      if (m.width != width || m.height != height || !refresh_matches(m.hz, hz)) {
        continue;
      }
      const double diff = std::fabs(m.hz - hz);
      if (diff < best_diff) {
        best = &m;
        best_diff = diff;
      }
    }
    if (!best) {
      return std::nullopt;
    }
    return best->id;
  }

  std::string custom_mode_arg(std::string_view output, int width, int height, double hz) {
    const long long mhz = std::llround(hz * 1000.0);
    return std::format("output.{}.addCustomMode.{}.{}.{}.reduced", output, width, height, mhz);
  }

  marker_t snapshot(const std::vector<output_t> &outputs, long pid, std::int64_t now) {
    marker_t m;
    m.pid = pid;
    m.created = now;
    for (const auto &o : outputs) {
      if (is_virtual(o) || !o.connected) {
        continue;
      }
      saved_output_t s;
      s.name = o.name;
      s.enabled = o.enabled;
      s.width = o.width;
      s.height = o.height;
      s.hz = o.hz;
      s.x = o.x;
      s.y = o.y;
      s.priority = o.priority;
      s.scale = o.scale;
      m.outputs.push_back(std::move(s));
    }
    return m;
  }

  std::string serialize_marker(const marker_t &m) {
    json j;
    j["version"] = m.version;
    j["pid"] = m.pid;
    j["created"] = m.created;
    j["outputs"] = json::array();
    for (const auto &s : m.outputs) {
      j["outputs"].push_back({
        {"name", s.name},
        {"enabled", s.enabled},
        {"width", s.width},
        {"height", s.height},
        {"hz", s.hz},
        {"x", s.x},
        {"y", s.y},
        {"priority", s.priority},
        {"scale", s.scale},
      });
    }
    return j.dump(2) + "\n";
  }

  std::optional<marker_t> parse_marker(std::string_view text, std::string *err) {
    // §REVIEW-1215 R007：同上，欄位型別錯誤或格式異常只回失敗；startup_recover 才不會因壞標記檔讓 server 崩潰。
    try {
      json j = json::parse(text);
      if (!j.is_object() || !j.contains("outputs") || !j["outputs"].is_array()) {
        set_err(err, "no outputs array");
        return std::nullopt;
      }
      marker_t m;
      m.version = get_int(j, "version", 1);
      if (m.version != 1) {
        set_err(err, std::format("unsupported marker version {}", m.version));
        return std::nullopt;
      }
      if (auto it = j.find("pid"); it != j.end() && it->is_number_integer()) {
        m.pid = it->get<long>();
      }
      if (auto it = j.find("created"); it != j.end() && it->is_number_integer()) {
        m.created = it->get<std::int64_t>();
      }
      for (const auto &jo : j["outputs"]) {
        if (!jo.is_object()) {
          continue;
        }
        saved_output_t s;
        s.name = get_string(jo, "name");
        if (s.name.empty()) {
          continue;
        }
        s.enabled = get_bool(jo, "enabled");
        s.width = get_int(jo, "width");
        s.height = get_int(jo, "height");
        s.hz = get_double(jo, "hz");
        s.x = get_int(jo, "x");
        s.y = get_int(jo, "y");
        s.priority = get_int(jo, "priority");
        s.scale = get_double(jo, "scale", 1.0);
        if (s.scale <= 0.0) {
          s.scale = 1.0;
        }
        m.outputs.push_back(std::move(s));
      }
      return m;
    } catch (const std::exception &e) {
      set_err(err, std::string {"json parse: "} + e.what());
      return std::nullopt;
    }
  }

  bool marker_has_enabled_output(const marker_t &m) {
    return std::any_of(m.outputs.begin(), m.outputs.end(), [](const saved_output_t &s) {
      return s.enabled && !s.name.starts_with(k_virtual_prefix);
    });
  }

  std::vector<std::string> restore_args(const marker_t &m, const std::vector<output_t> &current) {
    std::vector<std::string> args;
    for (const auto &s : m.outputs) {
      if (!s.enabled || s.name.starts_with(k_virtual_prefix)) {
        continue;
      }
      const auto *cur = find_output(current, s.name);
      if (!cur || !cur->connected) {
        continue;  // 已經拔掉的螢幕沒辦法恢復
      }
      const std::string p = "output." + s.name + ".";
      std::vector<std::string> mine;
      if (!cur->enabled) {
        mine.push_back(p + "enable");
      }
      const bool mode_same = cur->width == s.width && cur->height == s.height &&
                             (s.hz <= 0.0 || std::fabs(cur->hz - s.hz) < 0.01);
      if (!mode_same && s.width > 0 && s.height > 0) {
        if (auto id = find_mode(*cur, s.width, s.height, s.hz)) {
          mine.push_back(p + "mode." + *id);
        }
      }
      if (cur->x != s.x || cur->y != s.y) {
        mine.push_back(p + std::format("position.{},{}", s.x, s.y));
      }
      if (s.priority > 0 && cur->priority != s.priority) {
        mine.push_back(p + std::format("priority.{}", s.priority));
      }
      if (!same_scale(cur->scale, s.scale)) {
        mine.push_back(p + "scale." + fmt_double(s.scale));
      }
      // 只要有任何一項要改，就整組帶上 enable（kscreen-doctor 一次套用，對已開的輸出 enable 是無害的）
      if (!mine.empty() && cur->enabled) {
        mine.insert(mine.begin(), p + "enable");
      }
      args.insert(args.end(), mine.begin(), mine.end());
    }
    return args;
  }

  std::vector<std::string> watchdog_args(const marker_t &m) {
    std::vector<std::string> args;
    for (const auto &s : m.outputs) {
      if (!s.enabled || s.name.starts_with(k_virtual_prefix)) {
        continue;
      }
      const std::string p = "output." + s.name + ".";
      args.push_back(p + "enable");
      args.push_back(p + std::format("position.{},{}", s.x, s.y));
      if (s.priority > 0) {
        args.push_back(p + std::format("priority.{}", s.priority));
      }
    }
    return args;
  }

  bool restored(const marker_t &m, const std::vector<output_t> &current) {
    if (!restore_args(m, current).empty()) {
      return false;
    }
    bool any_enabled_expected = false;
    bool any_enabled_now = false;
    for (const auto &s : m.outputs) {
      if (!s.enabled || s.name.starts_with(k_virtual_prefix)) {
        continue;
      }
      const auto *cur = find_output(current, s.name);
      if (!cur || !cur->connected) {
        continue;
      }
      any_enabled_expected = true;
      any_enabled_now = any_enabled_now || cur->enabled;
    }
    return !any_enabled_expected || any_enabled_now;
  }

  std::vector<std::string> exclusive_args(const std::vector<output_t> &current, std::string_view vname) {
    std::vector<std::string> args;
    const auto *v = find_output(current, vname);
    if (!v) {
      return args;
    }
    const std::string vp = "output." + v->name + ".";
    if (!v->enabled) {
      args.push_back(vp + "enable");
    }
    if (v->priority != 1) {
      args.push_back(vp + "priority.1");
    }
    if (v->x != 0 || v->y != 0) {
      args.push_back(vp + "position.0,0");
    }
    for (const auto &o : current) {
      if (o.name == vname || !o.enabled) {
        continue;
      }
      args.push_back("output." + o.name + ".disable");
    }
    return args;
  }

  bool exclusive_ok(const std::vector<output_t> &current, std::string_view vname) {
    const auto *v = find_output(current, vname);
    if (!v || !v->enabled) {
      return false;
    }
    return std::none_of(current.begin(), current.end(), [&](const output_t &o) {
      return o.name != vname && o.enabled;
    });
  }

  std::optional<geometry_t> virtual_geometry(const std::vector<output_t> &current, std::string_view vname) {
    const auto *v = find_output(current, vname);
    if (!v || !v->enabled || v->width <= 0 || v->height <= 0) {
      return std::nullopt;
    }
    int min_x = std::numeric_limits<int>::max();
    int min_y = std::numeric_limits<int>::max();
    int max_x = std::numeric_limits<int>::min();
    int max_y = std::numeric_limits<int>::min();
    for (const auto &o : current) {
      if (!o.enabled || o.width <= 0 || o.height <= 0) {
        continue;
      }
      // 桌面座標是邏輯像素：模式大小除以縮放
      const int lw = static_cast<int>(std::lround(o.width / o.scale));
      const int lh = static_cast<int>(std::lround(o.height / o.scale));
      min_x = std::min(min_x, o.x);
      min_y = std::min(min_y, o.y);
      max_x = std::max(max_x, o.x + lw);
      max_y = std::max(max_y, o.y + lh);
    }
    geometry_t g;
    g.offset_x = v->x - min_x;
    g.offset_y = v->y - min_y;
    g.env_width = max_x - min_x;
    g.env_height = max_y - min_y;
    g.width = v->width;
    g.height = v->height;
    return g;
  }

  bool matches_assumed_layout(const geometry_t &geo, int width, int height) {
    return geo.width == width && geo.height == height && geo.offset_x == 0 && geo.offset_y == 0 &&
           geo.env_width == width && geo.env_height == height;
  }

  double requested_hz(int framerate, int framerate_x100) {
    if (framerate_x100 > 0) {
      return framerate_x100 / 100.0;
    }
    return framerate > 0 ? static_cast<double>(framerate) : 60.0;
  }

  double display_hz(int framerate, int framerate_x100, bool server_assisted_fruc, bool triple) {
    const double hz = requested_hz(framerate, framerate_x100);
    return hz * fruc_display_rate::multiplier(hz, server_assisted_fruc, triple);
  }

}  // namespace kwin_vdisplay::logic
