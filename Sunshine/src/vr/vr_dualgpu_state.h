/**
 * @file src/vr/vr_dualgpu_state.h
 * @brief §VR-DUALGPU B5（2026-12-07）一卡一眼的本機失敗紀錄 vr_dualgpu_state.json，與開發用的故障注入設定。
 *
 * 失敗紀錄（server 設定目錄，和 vr_padmode.json 同一層）：
 *   {"<appid>": {"result": "failed", "reason": "...", "server_version": "2.0.464", "time": <unix 秒>, "count": <次數>}}
 * 一款遊戲在一卡一眼場次中出錯（layer 中途停分眼、第二張卡 Xid、第二條擷取連線 2 秒沒有幀）就記一筆，下一場協商時
 * 一律單卡（vr_dualgpu_decision.h 的 failed_before）。白名單遊戲失敗也照記。server 升版時不自動清（失敗多半是遊戲或
 * 驅動），網頁 VR 分頁列出並可清除（單筆或全部）。
 *
 * 這個檔只用標準函式庫與 nlohmann::json，不碰 log：server 與 tests/linux_vr 都直接 include。
 *
 * §VR-COMPAT（2026-12-09）：失敗紀錄改由相容性紀錄 vr_compat_state.json 管（vr_compat_store.h，以 appid＋Steam buildid 記
 * 每一步的結果）。server 啟動時把這個舊檔改名成 .migrated（§DUAL-RULES 起內容不再併過去），不再讀寫它；下面的讀寫函式只剩
 * 既有的測試在用。故障注入與第二條擷取停送的判斷照舊在這裡。
 */
#pragma once

// standard includes
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

// lib includes
#include <nlohmann/json.hpp>

#ifndef VIPLE_VR_LINUX_STANDALONE
  #include "src/utf_utils.h"
#endif

namespace vr::dualgpu {

  inline std::string fmt_ec(const std::error_code &ec) {
#ifdef VIPLE_VR_LINUX_STANDALONE
    std::string msg = ec.message();
    while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' ' || msg.back() == '\t')) {
      msg.pop_back();
    }
    std::string out = std::string(ec.category().name()) + ":" + std::to_string(ec.value());
    if (!msg.empty()) {
      out.push_back(' ');
      out += msg;
    }
    return out;
#else
    return utf_utils::errmsg(ec);
#endif
  }

  /// 檔名（放在 platf::appdata() 底下）
  inline constexpr const char *kStateFile = "vr_dualgpu_state.json";

  struct failure_t {
    std::string result = "failed";
    std::string reason;
    std::string server_version;  ///< 最近一次失敗時的 server 版號
    int64_t time = 0;  ///< 最近一次失敗（unix 秒）
    uint32_t count = 0;  ///< 累計失敗次數
  };

  using failures_t = std::map<uint32_t, failure_t>;

  /// 解析檔案內容。壞掉的項目略過；整份不是 JSON 物件回 false（*out 清空）
  inline bool parse_state(const std::string &text, failures_t *out, std::string *err = nullptr) {
    out->clear();
    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
      if (err) {
        *err = "not a JSON object";
      }
      return false;
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
      char *end = nullptr;
      const unsigned long id = std::strtoul(it.key().c_str(), &end, 10);
      if (it.key().empty() || !end || *end != '\0' || id == 0 || id > 0xffffffffUL || !it.value().is_object()) {
        continue;
      }
      const auto &v = it.value();
      failure_t f;
      if (v.contains("result") && v["result"].is_string()) {
        f.result = v["result"].get<std::string>();
      }
      if (v.contains("reason") && v["reason"].is_string()) {
        f.reason = v["reason"].get<std::string>();
      }
      if (v.contains("server_version") && v["server_version"].is_string()) {
        f.server_version = v["server_version"].get<std::string>();
      }
      if (v.contains("time") && v["time"].is_number_integer()) {
        f.time = v["time"].get<int64_t>();
      }
      if (v.contains("count") && v["count"].is_number_unsigned()) {
        f.count = v["count"].get<uint32_t>();
      }
      (*out)[(uint32_t) id] = std::move(f);
    }
    return true;
  }

  inline nlohmann::json state_json(const failures_t &s) {
    nlohmann::json j = nlohmann::json::object();
    for (const auto &[id, f] : s) {
      j[std::to_string(id)] = {{"result", f.result}, {"reason", f.reason}, {"server_version", f.server_version}, {"time", f.time}, {"count", f.count}};
    }
    return j;
  }

  /// 記一次失敗：沒有就新增、有就更新原因／版號／時間並把次數加一
  inline void record_failure(failures_t &s, uint32_t appid, const std::string &reason, const std::string &server_version, int64_t now) {
    failure_t &f = s[appid];
    f.result = "failed";
    f.reason = reason;
    f.server_version = server_version;
    f.time = now;
    f.count = f.count + 1;
  }

  // ── 檔案（整個行程一把鎖；每次都重讀：使用者手改或網頁清除之後立刻生效）──────────

  inline std::mutex &state_mutex() {
    static std::mutex m;
    return m;
  }

  /// 讀檔。檔案不存在＝空的紀錄、回 true；內容壞掉或開檔失敗回 false（*out 空的；io_error 指出是否為開檔／讀取失敗）
  inline bool load_state(const std::filesystem::path &path, failures_t *out, std::string *err = nullptr, bool *io_error = nullptr) {
    if (io_error) {
      *io_error = false;
    }
    out->clear();
    // §REVIEW-1215 R026：先用 exists 區分「檔案不存在」和「檔案存在但開不起來」（權限、鎖檔、目錄）
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
      if (err) {
        *err = "cannot check " + path.string() + ": " + fmt_ec(ec);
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
    std::ifstream f(path);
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
    return parse_state(ss.str(), out, err);
  }

  /// 寫檔（先寫 .tmp 再換名）
  inline bool save_state(const std::filesystem::path &path, const failures_t &s, std::string *err = nullptr) {
    std::error_code ec;
    if (path.has_parent_path()) {
      std::filesystem::create_directories(path.parent_path(), ec);
    }
    const std::string tmp = path.string() + ".tmp";
    {
      std::ofstream f(tmp, std::ios::trunc);
      if (!f) {
        if (err) {
          *err = "cannot write " + tmp;
        }
        return false;
      }
      f << state_json(s).dump(2);
      if (!f) {
        if (err) {
          *err = "write failed: " + tmp;
        }
        return false;
      }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
      if (err) {
        *err = "cannot replace " + path.string() + ": " + fmt_ec(ec);
      }
      return false;
    }
    return true;
  }

  /// 這款遊戲有沒有失敗紀錄；有的話 *out 放那一筆
  inline bool find_failure(const std::filesystem::path &path, uint32_t appid, failure_t *out = nullptr) {
    if (appid == 0) {
      return false;
    }
    std::lock_guard lk(state_mutex());
    failures_t s;
    load_state(path, &s);
    const auto it = s.find(appid);
    if (it == s.end()) {
      return false;
    }
    if (out) {
      *out = it->second;
    }
    return true;
  }

  inline bool store_failure(const std::filesystem::path &path, uint32_t appid, const std::string &reason, const std::string &server_version, int64_t now,
                            std::string *err = nullptr) {
    if (appid == 0) {
      if (err) {
        *err = "no appid";
      }
      return false;
    }
    std::lock_guard lk(state_mutex());
    failures_t s;
    std::string perr;
    bool io_error = false;
    if (!load_state(path, &s, &perr, &io_error)) {
      // §REVIEW-1215 R026：開檔失敗不可當成空紀錄覆寫；只有內容壞掉才從頭來
      if (io_error) {
        if (err) {
          *err = perr;
        }
        return false;
      }
      s.clear();
    }
    record_failure(s, appid, reason, server_version, now);
    return save_state(path, s, err);
  }

  /// 清除一筆（appid）或全部（appid＝0）。回傳清掉幾筆；寫檔失敗回 -1
  inline int clear_failures(const std::filesystem::path &path, uint32_t appid, std::string *err = nullptr) {
    std::lock_guard lk(state_mutex());
    failures_t s;
    load_state(path, &s);
    int n = 0;
    if (appid == 0) {
      n = (int) s.size();
      s.clear();
    } else {
      n = (int) s.erase(appid);
    }
    if (n == 0) {
      return 0;
    }
    return save_state(path, s, err) ? n : -1;
  }

  inline failures_t all_failures(const std::filesystem::path &path) {
    std::lock_guard lk(state_mutex());
    failures_t s;
    load_state(path, &s);
    return s;
  }

  // ── 開發用的故障注入（sunshine.conf 的 vr_dual_gpu_dev_fault；正式使用不要設）────────
  //   degrade:<秒>  layer 分眼開始後 <秒> 秒自己停分眼（驗「畫面不斷、兩條擷取都轉到第一張卡」）
  //   stall:<秒>    layer 分眼開始後 <秒> 秒停止送擷取幀（驗「擷取連線 2 秒沒有幀」的後備判斷）
  //   badeye:<秒>   分眼開始後 <秒> 秒起，第二張卡的右眼每 3 筆 draw 少 1 筆（驗 §DUAL-VERIFY 抓得到第二張卡畫錯、畫面不斷）
  //   bblank:<秒>／bfreeze:<秒>  §DUAL-VERIFY-HARD：之後核對看到的第二張卡右眼是整片單色／凍在同一張（只改核對的縮圖，頭盔畫面不變；
  //                 驗「明確故障才停分眼」：連續兩輪後改由第一張卡畫兩眼）
  //   stale:<秒>    分眼開始後 <秒> 秒起，核對時第一張卡的右眼每 3 筆 draw 少 1 筆（頭盔的畫面不受影響；驗不會誤判成第二張卡畫錯）
  //   blost:<秒>    §DUAL-BFAIL：第二張卡的提交與等待從那時起都回裝置遺失（驗「不等第二張卡、第一張卡當場接手」）
  //   bhang:<秒>    §DUAL-BFAIL：第二張卡有一筆永遠做不完；balloc:<秒>  在第二張卡配置記憶體都失敗
  //   stopcmd:<秒>  §DUAL-BFAIL：server 在 ACTIVE 之後 <秒> 秒送 StopSplit（原因 DevInjected）給 layer（驗 server 要求停分眼的整條路；
  //                 layer 那邊不用設定，dev_fault_layer_line 回空字串）
  //   gpu:<秒>      server 在 ACTIVE 之後 <秒> 秒當成第二張卡收到一個 Xid（不真的讓驅動出錯）

  struct dev_fault_t {
    enum class kind_e {
      none,
      degrade,
      stall,
      badeye,
      stale,
      bblank,
      bfreeze,
      blost,
      bhang,
      balloc,
      gpu,
      stopcmd,
    } kind = kind_e::none;

    int after_s = 0;
  };

  inline dev_fault_t parse_dev_fault(std::string_view v) {
    dev_fault_t f;
    const size_t colon = v.find(':');
    const std::string_view name = v.substr(0, colon);
    int secs = 10;
    if (colon != std::string_view::npos) {
      const std::string num(v.substr(colon + 1));
      char *end = nullptr;
      const long n = std::strtol(num.c_str(), &end, 10);
      if (num.empty() || !end || *end != '\0' || n < 0 || n > 3600) {
        return f;
      }
      secs = (int) n;
    }
    if (name == "degrade") {
      f.kind = dev_fault_t::kind_e::degrade;
    } else if (name == "stall") {
      f.kind = dev_fault_t::kind_e::stall;
    } else if (name == "badeye") {
      f.kind = dev_fault_t::kind_e::badeye;
    } else if (name == "stale") {
      f.kind = dev_fault_t::kind_e::stale;
    } else if (name == "bblank") {
      f.kind = dev_fault_t::kind_e::bblank;
    } else if (name == "bfreeze") {
      f.kind = dev_fault_t::kind_e::bfreeze;
    } else if (name == "blost") {
      f.kind = dev_fault_t::kind_e::blost;
    } else if (name == "bhang") {
      f.kind = dev_fault_t::kind_e::bhang;
    } else if (name == "balloc") {
      f.kind = dev_fault_t::kind_e::balloc;
    } else if (name == "gpu") {
      f.kind = dev_fault_t::kind_e::gpu;
    } else if (name == "stopcmd") {
      f.kind = dev_fault_t::kind_e::stopcmd;
    } else {
      return f;
    }
    f.after_s = secs;
    return f;
  }

  /// §DUAL-RING-EARLY：這一場每眼的算圖尺寸，附在下發給 layer 的設定後面（VIPLE_MIRROR_EYE_PX=<寬>x<高>）。layer 在兩張卡還空著
  /// 的時候照它把擷取影像先建好——等到第一幀才建，遊戲把顯示記憶體用滿時會配不到。設定是空的（不掛 layer）、尺寸無效、
  /// 或加上去會超過 max_len（超過的話整份設定都送不出去）就回空字串
  inline std::string eye_px_layer_line(const std::string &profile, uint32_t w, uint32_t h, size_t max_len) {
    if (profile.empty() || w < 256 || h < 256 || w > 8192 || h > 8192) {
      return {};
    }
    std::string line = "VIPLE_MIRROR_EYE_PX=" + std::to_string(w) + "x" + std::to_string(h) + "\n";
    if (profile.size() + line.size() > max_len) {
      return {};
    }
    return line;
  }

  /// layer 那一邊的注入（degrade／stall／badeye／stale／blost／bhang／balloc）要附加到下發給 layer 的設定：VIPLE_MIRROR_DEV_FAULT=<原字串>。
  /// gpu 與 stopcmd 由 server 自己做，回空字串
  inline std::string dev_fault_layer_line(const dev_fault_t &f) {
    if (f.kind == dev_fault_t::kind_e::degrade) {
      return "VIPLE_MIRROR_DEV_FAULT=degrade:" + std::to_string(f.after_s) + "\n";
    }
    if (f.kind == dev_fault_t::kind_e::stall) {
      return "VIPLE_MIRROR_DEV_FAULT=stall:" + std::to_string(f.after_s) + "\n";
    }
    if (f.kind == dev_fault_t::kind_e::badeye) {
      return "VIPLE_MIRROR_DEV_FAULT=badeye:" + std::to_string(f.after_s) + "\n";
    }
    if (f.kind == dev_fault_t::kind_e::stale) {
      return "VIPLE_MIRROR_DEV_FAULT=stale:" + std::to_string(f.after_s) + "\n";
    }
    if (f.kind == dev_fault_t::kind_e::bblank) {
      return "VIPLE_MIRROR_DEV_FAULT=bblank:" + std::to_string(f.after_s) + "\n";
    }
    if (f.kind == dev_fault_t::kind_e::bfreeze) {
      // 凍住的那張是注入後第一次核對抓的，要等下一次核對才拿舊畫面比：定期核對縮成 20 秒（開場 8 秒、第二輪 5 秒）
      return "VIPLE_MIRROR_DEV_FAULT=bfreeze:" + std::to_string(f.after_s) + "\nVIPLE_MIRROR_VERIFY_SCHED=8000:20000:5000\n";
    }
    if (f.kind == dev_fault_t::kind_e::blost || f.kind == dev_fault_t::kind_e::bhang || f.kind == dev_fault_t::kind_e::balloc) {
      const char *n = f.kind == dev_fault_t::kind_e::blost ? "blost" : f.kind == dev_fault_t::kind_e::bhang ? "bhang" : "balloc";
      return std::string("VIPLE_MIRROR_DEV_FAULT=") + n + ':' + std::to_string(f.after_s) + "\n";
    }
    return {};
  }

  // ── 第二條擷取連線沒有幀的後備判斷（純函式）─────────────────────────────

  inline constexpr int64_t kCaptureStallMs = 2000;
  /// 這一眼要先穩定送過這麼久才開始看：遊戲剛接上時的載入畫面會停送好幾秒（12-07 實機：接上後 4 秒停了 3 秒），
  /// 不能算成第二張卡出錯
  inline constexpr int64_t kCaptureWarmupMs = 8000;

  /// 另一眼（第一張卡）最近一幀在這個時間內才算「還在送」
  inline constexpr int64_t kCaptureOtherFreshMs = 500;

  /// 遊戲行程還在、這一眼已經穩定送了 8 秒以上、已經超過 2 秒沒有新的幀，而且另一眼還在送 → true（第二張卡那一眼單獨停了）。
  /// age_ms 是 capture_frame_age_ms()、streamed_ms 是 capture_streamed_ms()（-1＝還沒收到過）；
  /// other_age_ms 是第一張卡那一眼的 capture_frame_age_ms()。兩眼一起停不在這裡判：多半是遊戲在載入，分不出是不是第二張卡的錯，
  /// 由 vr_compat_health.h 的 judge_frames_stalled() 以 kBothEyesIdleMs 判一次（§DUAL-RULES；原本這裡另有一個 30 秒，
  /// 兩處各判一次，而且會把遊戲自己停住記成第二張卡出錯）。
  inline bool capture_stalled(bool game_alive, int64_t age_ms, int64_t streamed_ms, int64_t other_age_ms) {
    const bool other_alive = other_age_ms >= 0 && other_age_ms < kCaptureOtherFreshMs;
    return game_alive && other_alive && streamed_ms >= kCaptureWarmupMs && age_ms >= kCaptureStallMs;
  }

}  // namespace vr::dualgpu
