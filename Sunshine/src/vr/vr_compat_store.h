/**
 * @file src/vr/vr_compat_store.h
 * @brief §VR-COMPAT（2026-12-09）相容性紀錄 vr_compat_state.json 的讀寫與舊紀錄移轉。只用標準函式庫與 nlohmann::json、
 *        不碰 log：server 與單元測試（tests/unit/test_vr_compat_store.cpp）直接 include。模型與規則在 vr_compat.h。
 *
 * 檔案（server 設定目錄，跟 vr_dualgpu_state.json、vr_padmode.json 同一層）：
 *   {"version": 1,
 *    "games": {"<appid>": {"name": "...", "buildid": "...", "prev_buildid": "...",
 *                          "last_ok": "runtime", "last_ok_version": "2.0.528", "last_ok_time": <unix 秒>,
 *                          "failed": {"dual": {"reason": "...", "check": "second_gpu", "server_version": "...", "time": ..., "count": 1}},
 *                          "scan": {"buildid": "...", "server_version": "...", "verdict": "unsupported", "detail": "...", "time": ...}}}}
 * 移轉：舊的一卡一眼失敗紀錄 vr_dualgpu_state.json（vr_dualgpu_state.h）每一筆變成 failed.dual，buildid 留空（不知道是哪個
 * build；第一次記結果時蓋上，之後遊戲更新才再試）。移轉完把舊檔改名成 .migrated（留作備份；降版的 server 讀不到它＝
 * 那些遊戲會再試一次一卡一眼）。兩個檔都在時（降版又升版）把舊檔的併進來，不蓋掉新檔已有的較新結果。
 * 網頁清除＝刪掉整款遊戲的紀錄（或全部）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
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

    inline uint32_t u32(const nlohmann::json &o, const char *key) {
      if (!o.is_object() || !o.contains(key) || !o[key].is_number_unsigned()) {
        return 0;
      }
      const uint64_t v = o[key].get<uint64_t>();
      return v > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(v);
    }

    inline double f64(const nlohmann::json &o, const char *key) {
      if (!o.is_object() || !o.contains(key) || !o[key].is_number()) {
        return 0.0;
      }
      const double v = o[key].get<double>();
      return (std::isfinite(v) && v >= 0.0) ? v : 0.0;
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
      r.single_fps = f64(g, "single_fps");
      r.single_fps_time = i64(g, "single_fps_time");
      r.single_target_fps = f64(g, "single_target_fps");
      {
        const std::string src = str(g, "single_source");
        if (src == "runtime" || src == "steamvr") {
          r.single_source = src;
        }
      }
      if (g.contains("single_samples") && g["single_samples"].is_array()) {
        for (const auto &item : g["single_samples"]) {
          if (!item.is_object()) {
            continue;
          }
          const double fps = f64(item, "fps");
          if (fps <= 0.0) {
            continue;
          }
          r.single_samples.push_back({fps, f64(item, "target_fps"), i64(item, "time")});
        }
        if (r.single_samples.size() > kMaxBaselineSamples) {
          r.single_samples.erase(r.single_samples.begin(), r.single_samples.end() - static_cast<std::ptrdiff_t>(kMaxBaselineSamples));
        }
      }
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
      }
      g["failed"] = std::move(failed);
      if (!r.scan.verdict.empty()) {
        g["scan"] = {{"buildid", r.scan.buildid}, {"server_version", r.scan.server_version}, {"verdict", r.scan.verdict}, {"detail", r.scan.detail}, {"time", r.scan.time}};
      }
      if (std::isfinite(r.single_fps) && r.single_fps > 0.0) {
        g["single_fps"] = r.single_fps;
        g["single_fps_time"] = r.single_fps_time;
        if (std::isfinite(r.single_target_fps) && r.single_target_fps > 0.0) {
          g["single_target_fps"] = r.single_target_fps;
        }
        if (!r.single_source.empty()) {
          g["single_source"] = r.single_source;
        }
        if (!r.single_samples.empty()) {
          nlohmann::json samples = nlohmann::json::array();
          for (const auto &sp : r.single_samples) {
            if (!std::isfinite(sp.fps) || sp.fps <= 0.0) {
              continue;
            }
            nlohmann::json sj = {{"fps", sp.fps}, {"time", sp.time}};
            if (std::isfinite(sp.target_fps) && sp.target_fps > 0.0) {
              sj["target_fps"] = sp.target_fps;
            }
            samples.push_back(std::move(sj));
          }
          if (!samples.empty()) {
            g["single_samples"] = std::move(samples);
          }
        }
      }
      games[std::to_string(id)] = std::move(g);
    }
    return {{"version", kStoreVersion}, {"games", std::move(games)}};
  }

  /// 舊的一卡一眼失敗紀錄併進來：每一筆變成 failed.dual。這款遊戲已經有 dual 的結果時，留時間較新的那一筆
  /// （次數取兩者較大）；buildid 不動（舊紀錄不知道是哪個 build）。回傳併進了幾筆
  inline int migrate_legacy(records_t &recs, const ::vr::dualgpu::failures_t &legacy) {
    int n = 0;
    for (const auto &[id, f] : legacy) {
      if (id == 0) {
        continue;
      }
      game_record_t &r = recs[id];
      step_result_t &d = r.failed[step_e::dual];
      const bool newer = f.time >= d.time;
      if (newer) {
        d.reason = f.reason.empty() ? std::string("one GPU per eye failed (record from an older server)") : f.reason;
        d.check = d.check.empty() ? std::string("legacy") : d.check;
        d.server_version = f.server_version;
        d.time = f.time;
      }
      d.count = std::max(d.count, f.count);
      if (r.last_ok == step_e::dual) {
        r.last_ok.reset();
        r.last_ok_version.clear();
        r.last_ok_time = 0;
      }
      ++n;
    }
    return n;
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
        *err = "cannot check " + path.string() + ": " + ec.message();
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
        *err = "cannot replace " + path.string() + ": " + ec.message();
      }
      return false;
    }
    return true;
  }

  struct migrate_result_t {
    bool done = false;  ///< 有舊檔、而且併進來並改名了
    int records = 0;
    std::string error;
  };

  /// dir 底下有舊的 vr_dualgpu_state.json 就併進 vr_compat_state.json 並把舊檔改名成 .migrated。可以重複呼叫（沒有舊檔就不做事）。
  /// 呼叫端要先拿 store_mutex()
  inline migrate_result_t migrate_legacy_file_locked(const std::filesystem::path &dir) {
    migrate_result_t m;
    const std::filesystem::path legacy = dir / ::vr::dualgpu::kStateFile;
    std::error_code ec;
    if (!std::filesystem::exists(legacy, ec)) {
      return m;
    }
    ::vr::dualgpu::failures_t old;
    std::string perr;
    bool legacy_io_error = false;
    if (!::vr::dualgpu::load_state(legacy, &old, &perr, &legacy_io_error)) {
      // §REVIEW-1215 R026：舊檔讀不到（權限／鎖檔）時保留原檔並回報錯誤，不可當成空資料改名
      if (legacy_io_error) {
        m.error = perr.empty() ? "cannot read " + legacy.string() : perr;
        return m;
      }
      old.clear();  // 壞掉的舊檔：沒東西可併，照樣改名（不要每次啟動都再讀一次）
    }
    const std::filesystem::path path = dir / kStoreFile;
    records_t recs;
    std::string err;
    bool store_io_error = false;
    if (!load_store(path, &recs, &err, &store_io_error)) {
      // §REVIEW-1215 R026：新檔讀不到時不覆寫、不改名舊檔；只有內容壞掉才從舊檔重建
      if (store_io_error) {
        m.error = err.empty() ? "cannot read " + path.string() : err;
        return m;
      }
      recs.clear();
    }
    m.records = migrate_legacy(recs, old);
    if (m.records > 0 && !save_store(path, recs, &err)) {
      m.error = err;
      return m;  // 沒寫成：舊檔留著，下次再試
    }
    std::filesystem::path backup = legacy;
    backup += ".migrated";
    std::filesystem::remove(backup, ec);
    std::filesystem::rename(legacy, backup, ec);
    if (ec) {
      m.error = "cannot rename " + legacy.string() + ": " + ec.message();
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
