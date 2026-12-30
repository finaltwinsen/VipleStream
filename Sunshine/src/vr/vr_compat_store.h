/**
 * @file src/vr/vr_compat_store.h
 * @brief §VR-COMPAT（2026-12-09）相容性紀錄 vr_compat_state.json 的讀寫。只用標準函式庫與 nlohmann::json、
 *        不碰 log：server 與單元測試（tests/unit/test_vr_compat_store.cpp）直接 include。模型與規則在 vr_compat.h。
 *
 * 檔案（server 設定目錄，跟 vr_dualgpu_state.json、vr_padmode.json 同一層）：
 *   {"version": 1,
 *    "games": {"<appid>": {"name": "...", "buildid": "...", "prev_buildid": "...",
 *                          "last_ok": "runtime", "last_ok_version": "2.0.528", "last_ok_time": <unix 秒>,
 *                          "dual_ok_once": true,
 *                          "runtime_ok_once": true,
 *                          "failed": {"dual": {"reason": "...", "check": "second_gpu", "server_version": "...", "time": ..., "count": 1}},
 *                          "scan": {"buildid": "...", "server_version": "...", "verdict": "unsupported", "detail": "...", "time": ...},
 *                          "dual_auto": {"last_auto": "split", "records": [{"way": "one", "fps": 120.0, "sec": 70, "panel_hz": 144,
 *                                       "eye_px": 4665600, "lat_ms": 12.5, "time": 123,
 *                                       "fp": {"gpu0": "...", "gpu1": "...", "driver": "...", "rev": 2, "buildid": "...", "panel_hz": 144, "eye_w": 2160, "eye_h": 2160}}]}}}}
 * 讀檔時丟掉一律不算的失敗（failure_ignored()：速度、過熱、重複畫、故障注入、legacy），下一次寫檔就從檔案裡消失；舊版寫的
 * 單卡基準幀率（single_*）也不再讀。
 * §VR-DUAL-AUTO：第 4 期「自動」量測紀錄併進同一個欄位（dual_auto，版號仍是 1）。舊版主機讀新檔時不認得這個鍵、
 * 直接略過，不會壞掉；新版讀沒有這個鍵的舊檔就是沒有紀錄。壞掉的紀錄項目逐筆略過，不影響其他欄位。
 * 舊的一卡一眼失敗紀錄 vr_dualgpu_state.json（vr_dualgpu_state.h）：§DUAL-RULES 起不再併進來（不知道是哪個 build、哪一種失敗，
 * 拿它擋使用者的選擇沒有依據），只把舊檔改名成 .migrated 留作備份。
 * 網頁清除＝刪掉整款遊戲的紀錄（或全部）。
 */
#pragma once

// standard includes
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "vr_compat.h"
#include "vr_dualgpu_state.h"

namespace vr::compat {

  inline constexpr const char *kStoreFile = "vr_compat_state.json";
  inline constexpr int kStoreVersion = 1;
  /// 一款遊戲的字串欄位上限（檔案是 server 自己寫的，但手改壞掉也不要讓網頁或 log 爆掉）
  inline constexpr size_t kMaxField = 512;

  namespace store_detail {
    inline std::string str(const nlohmann::json &o, const char *key) {
      if (!o.is_object() || !o.contains(key) || !o[key].is_string()) {
        return {};
      }
      std::string s = o[key].get<std::string>();
      if (s.size() > kMaxField) {
        s.resize(kMaxField);
      }
      return s;
    }

    inline int64_t i64(const nlohmann::json &o, const char *key) {
      if (!o.is_object() || !o.contains(key) || !o[key].is_number_integer()) {
        return 0;
      }
      return o[key].get<int64_t>();
    }

    /// 浮點欄位（§VR-DUAL-AUTO 的 fps／sec／lat_ms）；不是數字回 fallback
    inline double dbl(const nlohmann::json &o, const char *key, double fallback = -1.0) {
      if (!o.is_object() || !o.contains(key) || !o[key].is_number()) {
        return fallback;
      }
      return o[key].get<double>();
    }

    inline uint32_t u32(const nlohmann::json &o, const char *key) {
      if (!o.is_object() || !o.contains(key) || !o[key].is_number_unsigned()) {
        return 0;
      }
      const uint64_t v = o[key].get<uint64_t>();
      return v > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(v);
    }

    inline bool appid_key(const std::string &k, uint32_t *id) {
      char *end = nullptr;
      const unsigned long v = std::strtoul(k.c_str(), &end, 10);
      if (k.empty() || k.size() > 10 || !end || *end != '\0' || v == 0 || v > 0xffffffffUL) {
        return false;
      }
      *id = static_cast<uint32_t>(v);
      return true;
    }
  }  // namespace store_detail

  /// §VR-DUAL-AUTO：解析一款遊戲的 dual_auto 欄位。壞掉的項目逐筆略過；同方式只留最近三場（fold 的規則），
  /// 指紋不同的舊筆在 fold 時清掉，順序照檔案裡的（最舊在前）。
  inline void parse_dual_records(const nlohmann::json &g, ::vr::dualgpu::game_records_t *out) {
    using namespace store_detail;
    out->clear();
    if (!g.contains("dual_auto") || !g["dual_auto"].is_object()) {
      return;
    }
    const auto &da = g["dual_auto"];
    if (da.contains("last_auto") && da["last_auto"].is_string()) {
      const std::string s = da["last_auto"].get<std::string>();
      if (s == "one" || s == "split" || s == "offload") {
        out->has_last_auto = true;
        out->last_auto = s == "split" ? ::vr::dualgpu::way_e::split : s == "offload" ? ::vr::dualgpu::way_e::offload : ::vr::dualgpu::way_e::one;
      }
    }
    if (!da.contains("records") || !da["records"].is_array()) {
      return;
    }
    for (const auto &it : da["records"]) {
      if (!it.is_object() || !it.contains("fp") || !it["fp"].is_object()) {
        continue;
      }
      const std::string way_s = str(it, "way");
      ::vr::dualgpu::record_t r;
      if (way_s == "split") {
        r.way = ::vr::dualgpu::way_e::split;
      } else if (way_s == "offload") {
        r.way = ::vr::dualgpu::way_e::offload;
      } else if (way_s == "one") {
        r.way = ::vr::dualgpu::way_e::one;
      } else {
        continue;
      }
      const auto &f = it["fp"];
      r.fp.gpu0 = str(f, "gpu0");
      r.fp.gpu1 = str(f, "gpu1");
      r.fp.driver = str(f, "driver");
      r.fp.method_rev = f.contains("rev") && f["rev"].is_number_integer() ? f["rev"].get<int>() : 0;
      r.fp.buildid = str(f, "buildid");
      r.fp.panel_hz = static_cast<int>(i64(f, "panel_hz"));
      r.fp.eye_w = static_cast<int>(i64(f, "eye_w"));
      r.fp.eye_h = static_cast<int>(i64(f, "eye_h"));
      r.sample_sec = dbl(it, "sec", 0.0);
      r.fps = dbl(it, "fps", 0.0);
      r.panel_hz = r.fp.panel_hz > 0 ? r.fp.panel_hz : static_cast<int>(i64(it, "panel_hz"));
      r.eye_pixels = static_cast<uint64_t>(i64(it, "eye_px"));
      r.latency_p95_ms = dbl(it, "lat_ms", -1.0);
      r.from_on = it.contains("from_on") && it["from_on"].is_boolean() && it["from_on"].get<bool>();
      r.time = i64(it, "time");
      if (!r.valid()) {
        continue;
      }
      out->fold(r);
    }
  }

  /// 解析檔案內容。壞掉的項目略過；整份不是物件、或沒有 games 物件回 false（*out 清空）
  inline bool parse_store(const std::string &text, records_t *out, std::string *err = nullptr) {
    using namespace store_detail;
    out->clear();
    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("games") || !j["games"].is_object()) {
      if (err) {
        *err = "not a compatibility record file";
      }
      return false;
    }
    for (auto it = j["games"].begin(); it != j["games"].end(); ++it) {
      uint32_t id = 0;
      if (!appid_key(it.key(), &id) || !it.value().is_object()) {
        continue;
      }
      const auto &g = it.value();
      game_record_t r;
      r.name = str(g, "name");
      r.buildid = str(g, "buildid");
      r.prev_buildid = str(g, "prev_buildid");
      if (const auto s = parse_step(str(g, "last_ok"))) {
        r.last_ok = *s;
      }
      r.last_ok_version = str(g, "last_ok_version");
      r.last_ok_time = i64(g, "last_ok_time");
      if (g.contains("failed") && g["failed"].is_object()) {
        for (auto f = g["failed"].begin(); f != g["failed"].end(); ++f) {
          const auto s = parse_step(f.key());
          if (!s || !f.value().is_object()) {
            continue;
          }
          step_result_t sr;
          sr.reason = str(f.value(), "reason");
          sr.check = str(f.value(), "check");
          sr.server_version = str(f.value(), "server_version");
          sr.time = i64(f.value(), "time");
          sr.count = u32(f.value(), "count");
          sr.dxvk = str(f.value(), "dxvk");  // §VR-DXVK（2.1.28）：舊檔沒有＝空
          if (failure_ignored(sr)) {
            continue;
          }
          r.failed[*s] = std::move(sr);
        }
      }
      if (g.contains("scan") && g["scan"].is_object()) {
        const auto &s = g["scan"];
        r.scan.buildid = str(s, "buildid");
        r.scan.server_version = str(s, "server_version");
        r.scan.verdict = str(s, "verdict");
        r.scan.detail = str(s, "detail");
        r.scan.time = i64(s, "time");
      }
      parse_dual_records(g, &r.dual_records);  // §VR-DUAL-AUTO（舊檔沒有這個欄位＝空）
      // 這個欄位之前的檔案沒有它：最近可用的那一步就是 dual 時當作成功過
      r.dual_ok_once = r.last_ok == step_e::dual || (g.contains("dual_ok_once") && g["dual_ok_once"].is_boolean() && g["dual_ok_once"].get<bool>());
      r.runtime_ok_once = r.dual_ok_once || r.last_ok == step_e::runtime || (g.contains("runtime_ok_once") && g["runtime_ok_once"].is_boolean() && g["runtime_ok_once"].get<bool>());
      (*out)[id] = std::move(r);
    }
    return true;
  }

  inline nlohmann::json store_json(const records_t &recs) {
    nlohmann::json games = nlohmann::json::object();
    for (const auto &[id, r] : recs) {
      nlohmann::json g = {{"name", r.name}, {"buildid", r.buildid}, {"prev_buildid", r.prev_buildid}};
      g["last_ok"] = r.last_ok ? step_name(*r.last_ok) : "";
      g["last_ok_version"] = r.last_ok_version;
      g["last_ok_time"] = r.last_ok_time;
      nlohmann::json failed = nlohmann::json::object();
      for (const auto &[s, f] : r.failed) {
        failed[step_name(s)] = {{"reason", f.reason}, {"check", f.check}, {"server_version", f.server_version}, {"time", f.time}, {"count", f.count}};
        if (!f.dxvk.empty()) {
          failed[step_name(s)]["dxvk"] = f.dxvk;  // §VR-DXVK：只有 d3d11_share 帶
        }
      }
      g["failed"] = std::move(failed);
      if (!r.scan.verdict.empty()) {
        g["scan"] = {{"buildid", r.scan.buildid}, {"server_version", r.scan.server_version}, {"verdict", r.scan.verdict}, {"detail", r.scan.detail}, {"time", r.scan.time}};
      }
      if (r.dual_ok_once) {
        g["dual_ok_once"] = true;
      }
      if (r.runtime_ok_once) {
        g["runtime_ok_once"] = true;
      }
      // §VR-DUAL-AUTO：量測紀錄（版號不升，舊版主機略過這個鍵）。沒有紀錄就不寫這個欄位，
      // 讓還沒有量測的遊戲紀錄跟以前逐字相同。
      if (!r.dual_records.history[0].empty() || !r.dual_records.history[1].empty() || !r.dual_records.history[2].empty() ||
          r.dual_records.has_last_auto) {
        nlohmann::json da = nlohmann::json::object();
        if (r.dual_records.has_last_auto) {
          da["last_auto"] = ::vr::dualgpu::way_name(r.dual_records.last_auto);
        }
        nlohmann::json arr = nlohmann::json::array();
        for (const auto &h : r.dual_records.history) {
          for (const auto &rec : h) {
            nlohmann::json j = {{"way", ::vr::dualgpu::way_name(rec.way)},
                                {"fps", rec.fps},
                                {"sec", rec.sample_sec},
                                {"panel_hz", rec.panel_hz},
                                {"eye_px", static_cast<int64_t>(rec.eye_pixels)},
                                {"time", rec.time},
                                {"fp",
                                 {{"gpu0", rec.fp.gpu0},
                                  {"gpu1", rec.fp.gpu1},
                                  {"driver", rec.fp.driver}, {"rev", rec.fp.method_rev},
                                  {"buildid", rec.fp.buildid},
                                  {"panel_hz", rec.fp.panel_hz},
                                  {"eye_w", rec.fp.eye_w},
                                  {"eye_h", rec.fp.eye_h}}}};
            if (rec.latency_p95_ms >= 0.0) {
              j["lat_ms"] = rec.latency_p95_ms;
            }
            if (rec.from_on) {
              j["from_on"] = true;
            }
            arr.push_back(std::move(j));
          }
        }
        da["records"] = std::move(arr);
        g["dual_auto"] = std::move(da);
      }
      games[std::to_string(id)] = std::move(g);
    }
    return {{"version", kStoreVersion}, {"games", std::move(games)}};
  }

  // ── 檔案（整個行程一把鎖；每次都重讀：網頁清除或手改之後立刻生效）──────────

  inline std::mutex &store_mutex() {
    static std::mutex m;
    return m;
  }

  /// 讀檔。檔案不存在＝空的紀錄、回 true；壞掉或開檔失敗回 false（*out 空的；io_error 指出是否為開檔／讀取失敗）
  inline bool load_store(const std::filesystem::path &path, records_t *out, std::string *err = nullptr, bool *io_error = nullptr) {
    if (io_error) {
      *io_error = false;
    }
    out->clear();
    // §REVIEW-1215 R026：先用 exists 區分「檔案不存在」和「檔案存在但開不起來」（權限、鎖檔、目錄）
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
      if (err) {
        *err = "cannot check " + path.string() + ": " + ::vr::dualgpu::fmt_ec(ec);
      }
      if (io_error) {
        *io_error = true;
      }
      return false;
    }
    if (!exists) {
      return true;
    }
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
      if (err) {
        *err = "not a regular file: " + path.string();
      }
      if (io_error) {
        *io_error = true;
      }
      return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
      if (err) {
        *err = "cannot open " + path.string();
      }
      if (io_error) {
        *io_error = true;
      }
      return false;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    if (f.bad()) {
      if (err) {
        *err = "read failed: " + path.string();
      }
      if (io_error) {
        *io_error = true;
      }
      return false;
    }
    return parse_store(ss.str(), out, err);
  }

  /// 寫檔（先寫 .tmp 再換名）
  inline bool save_store(const std::filesystem::path &path, const records_t &recs, std::string *err = nullptr) {
    std::error_code ec;
    if (path.has_parent_path()) {
      std::filesystem::create_directories(path.parent_path(), ec);
    }
    const std::filesystem::path tmp = path.string() + ".tmp";
    {
      std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
      if (!f) {
        if (err) {
          *err = "cannot write " + tmp.string();
        }
        return false;
      }
      f << store_json(recs).dump(2);
      if (!f) {
        if (err) {
          *err = "write failed: " + tmp.string();
        }
        return false;
      }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
      if (err) {
        *err = "cannot replace " + path.string() + ": " + ::vr::dualgpu::fmt_ec(ec);
      }
      return false;
    }
    return true;
  }

  struct migrate_result_t {
    bool done = false;  ///< 有舊檔、而且改名了
    std::string error;
  };

  /// dir 底下有舊的 vr_dualgpu_state.json 就改名成 .migrated（內容不併，見檔頭）。可以重複呼叫（沒有舊檔就不做事）
  inline migrate_result_t retire_legacy_file(const std::filesystem::path &dir) {
    migrate_result_t m;
    const std::filesystem::path legacy = dir / ::vr::dualgpu::kStateFile;
    std::error_code ec;
    if (!std::filesystem::exists(legacy, ec)) {
      return m;
    }
    std::filesystem::path backup = legacy;
    backup += ".migrated";
    std::filesystem::remove(backup, ec);
    std::filesystem::rename(legacy, backup, ec);
    if (ec) {
      m.error = "cannot rename " + legacy.string() + ": " + ::vr::dualgpu::fmt_ec(ec);
      return m;
    }
    m.done = true;
    return m;
  }

  /// 讀一款遊戲的紀錄（沒有回 false）
  inline bool find_record(const std::filesystem::path &path, uint32_t appid, game_record_t *out) {
    if (appid == 0) {
      return false;
    }
    std::lock_guard lk(store_mutex());
    records_t recs;
    load_store(path, &recs);
    const auto it = recs.find(appid);
    if (it == recs.end()) {
      return false;
    }
    if (out) {
      *out = it->second;
    }
    return true;
  }

  /// 讀改寫一款遊戲的紀錄（fn 改 game_record_t）。檔案壞掉就從空的開始
  template<class F>
  inline bool update_record(const std::filesystem::path &path, uint32_t appid, F &&fn, std::string *err = nullptr) {
    if (appid == 0) {
      if (err) {
        *err = "no appid";
      }
      return false;
    }
    std::lock_guard lk(store_mutex());
    records_t recs;
    std::string lerr;
    bool io_error = false;
    if (!load_store(path, &recs, &lerr, &io_error)) {
      // §REVIEW-1215 R026：開檔失敗不可當成空紀錄寫回（會抹掉其他遊戲）；只有內容壞掉才從頭開始
      if (io_error) {
        if (err) {
          *err = lerr;
        }
        return false;
      }
      recs.clear();
    }
    fn(recs[appid]);
    return save_store(path, recs, err);
  }

  /// 清除一款（appid）或全部（appid＝0）。回傳清掉幾款；寫檔失敗回 -1
  inline int clear_records(const std::filesystem::path &path, uint32_t appid, std::string *err = nullptr) {
    std::lock_guard lk(store_mutex());
    records_t recs;
    load_store(path, &recs);
    int n = 0;
    if (appid == 0) {
      n = static_cast<int>(recs.size());
      recs.clear();
    } else {
      n = static_cast<int>(recs.erase(appid));
    }
    if (n == 0) {
      return 0;
    }
    return save_store(path, recs, err) ? n : -1;
  }

  inline records_t all_records(const std::filesystem::path &path) {
    std::lock_guard lk(store_mutex());
    records_t recs;
    load_store(path, &recs);
    return recs;
  }

}  // namespace vr::compat
