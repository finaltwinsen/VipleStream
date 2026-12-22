/**
 * @file src/vr/vr_render_scale.cpp
 * @brief VipleStream 2.0 §VR-RSCALE-AUTO：每 app 的算圖比例記憶與 session 黏著層（見 vr_render_scale.h）。
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
  #include <windows.h>
#endif

// lib includes
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/utf_utils.h"
#include "vr_bridge.h"
#include "vr_render_scale.h"

namespace fs = std::filesystem;
namespace pt = boost::property_tree;

namespace vr::rscale {
  namespace {
    struct entry_t: saved_t {
      std::string reason;
      std::string updated;
    };

    struct state_t {
      std::mutex mtx;
      bool loaded = false;
      std::map<std::string, entry_t> apps;
      bool dirty = false;

      std::string key;
      int base_pct = 100;
      int from_pct = 100;  ///< §VR-TILES-LEARN：使用者設的比例（沒有分塊目標時等於 base_pct）
      int eye_w = 0;  ///< §VR-TILES-LEARN：見 saved_t
      int applied_pct = 100;
      int next_pct = 100;
      bool auto_mode = true;
      bool active = false;
      uint8_t reason = reason_none;
      uint64_t seq = 0;
      path_e path = path_e::steamvr;  ///< §VR-RSCALE-RT：樣本從哪裡來；不是 steamvr 時 driver 的樣本一律不收
      bool paused = false;  ///< §VR-RSCALE-RT：這一場不量（或中途停止量）
      bool keep_probe = false;  ///< §VR-RSCALE-RT：這一場用的不是記住的比例：待確認的試升與等待時間原樣留給下一場
      controller_t ctl;
    };

    state_t g;

    std::string state_path() {
      const std::string &conf = config::sunshine.config_file;
      if (conf.empty()) {
        return {};
      }
      return (fs::path {conf}.parent_path() / "vr_render_scale.json").string();
    }

    std::string timestamp_text() {
      const std::time_t t = std::time(nullptr);
      std::tm tm {};
#if defined(_WIN32)
      localtime_s(&tm, &t);
#else
      localtime_r(&t, &tm);
#endif
      char buf[32];
      std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm);
      return buf;
    }

    /// 上限一定先夾到允許範圍；呼叫端傳進來的 base 已經套過 vr_render_target_max
    int clamp_to_base(int pct, int base) {
      base = normalize_pct(base);
      return std::clamp(pct, k_min_pct, base);
    }

    bool replace_file(const fs::path &tmp, const fs::path &path, std::error_code &ec) {
#ifdef _WIN32
      if (::MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ec.clear();
        return true;
      }
      ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
      return false;
#else
      fs::rename(tmp, path, ec);
      return !ec;
#endif
    }

    void load_locked() {
      if (g.loaded) {
        return;
      }
      g.loaded = true;
      const std::string path = state_path();
      if (path.empty() || !fs::exists(path)) {
        return;
      }
      try {
        pt::ptree root;
        pt::read_json(path, root);
        for (const auto &[key, child] : root.get_child("apps")) {
          entry_t e;
          e.pct = child.get<int>("pct", 100);
          e.base = child.get<int>("base", 100);
          e.from = child.get<int>("from", e.base);
          if (e.from < k_min_pct || e.from > e.base) {
            e.from = e.base;
          }
          e.eye_w = std::max(0, child.get<int>("eye_w", 0));
          e.reason = child.get<std::string>("reason", "");
          e.updated = child.get<std::string>("updated", "");
          e.probe_prev = child.get<int>("probe_prev", 0);
          e.up_wait_s = child.get<int>("up_wait_s", 0);
          if (e.probe_prev != 0 && (e.probe_prev < k_min_pct || e.probe_prev >= e.pct)) {
            e.probe_prev = 0;
          }
          e.up_wait_s = std::clamp(e.up_wait_s, 0, 3600);
          if (e.pct >= k_min_pct && e.pct <= k_max_pct && e.base >= k_min_pct && e.base <= k_max_pct) {
            g.apps[key] = e;
          }
        }
      } catch (const std::exception &e) {
        // §REVIEW-1205 U042#1：檔案解析不了（寫到一半、被改壞、少了 apps 區段）時表是空的，而這個函式仍算「已載入」，
        // 下一次存檔就把磁碟上那份蓋掉。先複製成 .bad 留底（只留最近一份），壞檔還能人工救回來。
        // （單一欄位的型別不對不會走到這裡：get<T>(key, 預設值) 轉不成時回預設值，不丟例外。）
        g.apps.clear();
        std::error_code ec;
        fs::copy_file(fs::path {path}, fs::path {path + ".bad"}, fs::copy_options::overwrite_existing, ec);
        BOOST_LOG(warning) << "[VIPLE-VR-RSCALE] could not read " << path << ": " << e.what() << " (starting from the configured scale"
                           << (ec ? ")" : "; the damaged file was copied to vr_render_scale.json.bad)");
      }
    }

    void save_locked() {
      if (!g.dirty) {
        return;
      }
      const std::string path = state_path();
      if (path.empty()) {
        g.dirty = false;
        return;
      }
      pt::ptree root;
      root.put("version", 1);
      pt::ptree apps;
      for (const auto &[key, e] : g.apps) {
        pt::ptree child;
        child.put("pct", e.pct);
        child.put("base", e.base);
        if (e.from != e.base) {
          child.put("from", e.from);
        }
        if (e.eye_w > 0) {
          child.put("eye_w", e.eye_w);
        }
        child.put("reason", e.reason);
        child.put("updated", e.updated);
        if (e.probe_prev > 0) {
          child.put("probe_prev", e.probe_prev);
        }
        if (e.up_wait_s > 0) {
          child.put("up_wait_s", e.up_wait_s);
        }
        apps.push_back(std::make_pair(key, child));
      }
      root.add_child("apps", apps);
      const fs::path p {path};
      fs::path tmp = p;
      tmp += ".tmp";
      try {
        {
          std::ofstream f(tmp, std::ios::trunc);
          if (!f) {
            throw std::runtime_error("cannot write " + tmp.string());
          }
          pt::write_json(f, root);
          f.flush();
          if (!f) {
            throw std::runtime_error("write failed: " + tmp.string());
          }
        }
        // §REVIEW-1215 R029：直接原子替換，不可先 remove 舊檔再 rename（中間失敗或當機就失去整份記憶檔）
        std::error_code ec;
        replace_file(tmp, p, ec);
        if (ec) {
          BOOST_LOG(warning) << "[VIPLE-VR-RSCALE] could not write " << path << ": " << utf_utils::errmsg(ec);
        } else {
          g.dirty = false;
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-VR-RSCALE] could not write " << path << ": " << e.what();
      }
    }

    /// §REVIEW-1203 #7：把控制器的試升狀態與等待時間寫回這款遊戲的紀錄（有變才標 dirty）。
    /// 沒有紀錄、也沒有要記的狀態時不建立新紀錄。
    void sync_probe_locked() {
      if (!g.auto_mode || g.keep_probe) {
        return;
      }
      const int probe_prev = g.ctl.pending_probe_prev_pct();
      const int64_t wait_s = g.ctl.up_wait_ns() / k_ns_per_s;
      const int up_wait_s = wait_s == g.ctl.config().up_wait_ns / k_ns_per_s ? 0 : (int) wait_s;
      auto it = g.apps.find(g.key);
      if (it == g.apps.end()) {
        if (probe_prev == 0 && up_wait_s == 0) {
          return;
        }
        it = g.apps.emplace(g.key, entry_t {{g.ctl.pct(), g.base_pct, g.from_pct, g.eye_w}, "", timestamp_text()}).first;
      }
      if (it->second.probe_prev != probe_prev || it->second.up_wait_s != up_wait_s) {
        it->second.probe_prev = probe_prev;
        it->second.up_wait_s = up_wait_s;
        g.dirty = true;
      }
    }

    /**
     * 開一場。forced_start > 0＝這一場的比例已經定了（§VR-RSCALE-RT：協商時照它算好了尺寸），照用；0＝照記憶決定。
     */
    int begin_locked(const std::string &app_key, path_e path, int base_pct, int forced_start, int target_hz, bool auto_mode, bool judge, const tiles_goal_t &tiles = {}) {
      load_locked();
      const int base = normalize_pct(base_pct);
      const int fresh = fresh_pct(base, tiles);  // §VR-TILES-LEARN：沒有紀錄時的起點
      g.key = app_key.empty() ? std::string {"unknown"} : memory_key(app_key, path, target_hz);
      g.path = path;
      g.paused = !judge;
      g.keep_probe = false;
      g.base_pct = base;
      g.from_pct = fresh;
      g.eye_w = tiles.eye_w;
      g.auto_mode = auto_mode;

      int start = fresh;
      uint8_t why = auto_mode ? reason_none : reason_fixed;
      int probe_prev = 0;
      int64_t up_wait_ns = 0;
      if (auto_mode) {
        auto it = g.apps.find(g.key);
        if (it != g.apps.end()) {
          // 使用者改了基準（vr_render_scale_pct）就重新學，避免舊的記憶和新上限打架；其他情況見 adopt_saved
          const saved_t saved = adopt_saved(it->second, base, tiles);
          if (saved != it->second) {
            if (saved.from != it->second.from || saved.pct != it->second.pct) {
              it->second.reason.clear();
              it->second.updated = timestamp_text();
            }
            static_cast<saved_t &>(it->second) = saved;
            g.dirty = true;
          }
          start = clamp_to_base(saved.pct, base);
          if (start != fresh) {
            why = start != saved.pct ? reason_clamped : reason_remembered;
          }
          probe_prev = saved.probe_prev;
          up_wait_ns = (int64_t) saved.up_wait_s * k_ns_per_s;
        }
      }
      if (forced_start > 0 && forced_start != start) {
        // 協商之後記憶變了（上一場收尾時才做的決策）：照實際套用的比例，試升的確認留給真的用那個比例的下一場
        start = clamp_to_base(forced_start, base);
        why = !auto_mode ? reason_fixed : start != fresh ? reason_remembered : reason_none;
        probe_prev = 0;
        g.keep_probe = auto_mode;
      }

      g.applied_pct = start;
      g.next_pct = start;
      g.reason = why;
      g.active = true;
      ++g.seq;
      g.ctl.reset(start, base, target_hz, 0);
      g.ctl.set_tiles_goal(tiles.from, tiles.min, tiles.goal);
      g.ctl.set_auto_enabled(auto_mode && judge);
      // §REVIEW-1203 #7：上一場升了一階的話，這一場（以新比例啟動）負責確認；退避的等待時間也跨場次保留
      g.ctl.carry_over(probe_prev, up_wait_ns);

      BOOST_LOG(info) << "[VIPLE-VR-RSCALE] session app=" << g.key << " base=" << base << "% start=" << start << "% target=" << target_hz
                      << "Hz mode=" << (auto_mode ? "auto" : "fixed") << " reason=" << reason_name(why)
                      << (g.ctl.pending_probe_prev_pct() ? std::string {" probe_from="} + std::to_string(g.ctl.pending_probe_prev_pct()) + "%" : std::string {})
                      << " path=" << path_name(path)
                      << (tiles.goal > 0 ? " tiles_goal=" + std::to_string(tiles.min) + "-" + std::to_string(tiles.goal) + "%" : std::string {}) << (judge ? "" : " (not measured: this launch was restarted on one GPU)");
      return start;
    }

    /// 給 log：較慢那張顯示卡每張多久（沒有量的路徑回空字串）
    std::string gpu_text(const window_t &w) {
      if (w.gpu_frames == 0) {
        return {};
      }
      char buf[96];
      std::snprintf(buf, sizeof buf, ", slower GPU %.1f ms of %.1f ms, slower eye L/R %u/%u", (double) w.gpu_avg_ns / 1e6, 1000.0 / g.ctl.target_hz(),
                    (unsigned) w.gpu_slower[0], (unsigned) w.gpu_slower[1]);
      return buf;
    }

    /// 給 log 的比例：permille → 一位小數的百分比
    double pct1(int permille) {
      return (double) permille / 10.0;
    }

    bool decide_locked(int64_t now_ns) {
      const auto d = g.ctl.tick(now_ns);
      if (!d) {
        return false;
      }
      if (d->action == action_e::not_gpu || d->action == action_e::no_room) {
        // §VR-RSCALE-RT：比例沒有變，只留一行說明為什麼不動
        BOOST_LOG(info) << "[VIPLE-VR-RSCALE] " << action_name(d->action) << " " << d->pct << "% (window: late " << pct1(d->window.late_permille) << "% missed "
                        << pct1(d->window.missed_permille) << "% submit " << pct1(d->window.submit_permille) << "%" << gpu_text(d->window)
                        << (d->action == action_e::not_gpu ? ") - frames are late but the GPU is mostly idle; a smaller render would not help" :
                                                             ") - the larger render would be too tight for one frame; staying");
        return false;
      }
      g.next_pct = d->pct;
      g.reason = (d->action == action_e::lower || d->action == action_e::tight) ? reason_down :
                 d->action == action_e::raise_                                  ? reason_up :
                 d->action == action_e::revert                                  ? reason_revert :
                 d->action == action_e::at_min                                  ? reason_at_min :
                                                                                  reason_none;
      ++g.seq;

      const auto &w = d->window;
      const char *tag = action_name(d->action);
      if (d->action == action_e::at_min) {
        BOOST_LOG(warning) << "[VIPLE-VR-RSCALE] " << tag << " " << d->pct << "% (window: late " << pct1(w.late_permille) << "% missed "
                           << pct1(w.missed_permille) << "% submit " << pct1(w.submit_permille)
                           << "%" << gpu_text(w) << ") - the server cannot hold the target; the client frame-rate auto is the next lever";
        return true;
      }

      BOOST_LOG(info) << "[VIPLE-VR-RSCALE] " << tag << " " << d->prev_pct << "% -> " << d->pct << "% (window: late " << pct1(w.late_permille)
                      << "% missed " << pct1(w.missed_permille) << "% submit " << pct1(w.submit_permille) << "%, target " << g.ctl.target_hz()
                      << "Hz" << gpu_text(w) << ") next launch" << (d->action == action_e::revert || (d->prev_pct > g.from_pct && d->pct < d->prev_pct) ? std::string {"; next raise waits "} + std::to_string(g.ctl.up_wait_ns() / k_ns_per_s) + "s" : std::string {});

      if (d->action != action_e::none) {
        g.keep_probe = false;  // 記憶改成這一場量到的結果，試升狀態跟著它走
        auto &e = g.apps[g.key];
        e.pct = d->pct;
        e.base = g.base_pct;
        e.from = g.from_pct;
        e.eye_w = g.eye_w;
        e.reason = tag;
        e.updated = timestamp_text();
        g.dirty = true;
        sync_probe_locked();
      }
      if (g.path == path_e::steamvr) {
        bridge::send_set_render_scale((uint32_t) d->pct);
      }
      return true;
    }
  }  // namespace

  int preview_pct(const std::string &app_key, int base_pct, const tiles_goal_t &tiles) {
    std::lock_guard lk(g.mtx);
    load_locked();
    const int base = clamp_to_base(base_pct, base_pct);
    const int fresh = fresh_pct(base, tiles);
    if (!config::vr.render_scale_auto || app_key.empty()) {
      return fresh;
    }
    const auto it = g.apps.find(app_key);
    if (it == g.apps.end()) {
      return fresh;
    }
    return clamp_to_base(adopt_saved(it->second, base, tiles).pct, base);
  }

  int base_pct_for(int eye_width) {
    return clamp_pct(eye_width, config::vr.render_scale_pct, config::vr.render_target_max);
  }

  int preview_pct_for(const std::string &app_key, int eye_width) {
    return preview_pct(app_key, base_pct_for(eye_width));
  }

  int begin_session(const std::string &app_key, int base_pct, int target_hz, bool auto_mode) {
    std::lock_guard lk(g.mtx);
    const int start = begin_locked(app_key, path_e::steamvr, base_pct, 0, target_hz, auto_mode, true);
    bridge::send_set_render_scale((uint32_t) start);
    return start;
  }

  void begin_runtime_session(const std::string &app_key, path_e path, int base_pct, int start_pct, int target_hz, bool auto_mode, bool judge, const tiles_goal_t &tiles) {
    std::lock_guard lk(g.mtx);
    begin_locked(app_key, path, base_pct, start_pct > 0 ? start_pct : base_pct, target_hz, auto_mode, judge, tiles);
  }

  void pause_runtime_session(const char *why) {
    std::lock_guard lk(g.mtx);
    if (!g.active || g.paused || g.path == path_e::steamvr) {
      return;
    }
    g.paused = true;
    g.ctl.set_auto_enabled(false);
    BOOST_LOG(info) << "[VIPLE-VR-RSCALE] paused app=" << g.key << " until the session ends: " << why;
  }

  void end_session() {
    std::lock_guard lk(g.mtx);
    if (!g.active) {
      return;
    }
    g.active = false;
    sync_probe_locked();
    g.ctl.stop();
    ++g.seq;
    save_locked();
    BOOST_LOG(info) << "[VIPLE-VR-RSCALE] session end app=" << g.key << " applied=" << g.applied_pct << "% next=" << g.next_pct << "%";
  }

  void observe_present(int64_t now_ns, int64_t missed_slots) {
    std::lock_guard lk(g.mtx);
    if (!g.active || g.path != path_e::steamvr) {
      return;
    }
    g.ctl.on_present(now_ns, missed_slots);
  }

  void observe_submit(int64_t now_ns) {
    std::lock_guard lk(g.mtx);
    if (!g.active || g.path != path_e::steamvr) {
      return;
    }
    g.ctl.on_submit(now_ns);
  }

  bool poll(int64_t now_ns) {
    std::lock_guard lk(g.mtx);
    if (!g.active || g.path != path_e::steamvr) {
      return false;  // §VR-RSCALE-RT：runtime 的場次由擷取執行緒自己收窗（時鐘不同）
    }
    return decide_locked(now_ns);
  }

  void feed_runtime(int64_t now_ns, sampler_t &sampler) {
    std::unique_lock lk(g.mtx, std::try_to_lock);
    if (!lk.owns_lock()) {
      return;
    }
    if (!g.active || g.path == path_e::steamvr) {
      (void) sampler.take();
      return;
    }
    g.ctl.on_batch(now_ns, sampler.take());
    if (!g.paused) {
      decide_locked(now_ns);
    }
  }

  void persist() {
    // §REVIEW-1215 SV-R029：不修——寫檔移到鎖外後，這裡和 end_session()（鎖內 save_locked）會同時寫同一個 .tmp，要再加一把寫檔鎖
    // 並處理「舊快照晚到蓋掉新內容」；持鎖寫檔只在比例變動的那一秒發生一次、延遲沒有量過，要在 Windows 的 VR 場次量 bridge 執行緒才知道值不值得
    std::lock_guard lk(g.mtx);
    save_locked();
  }

  snapshot_t snapshot() {
    std::lock_guard lk(g.mtx);
    snapshot_t s;
    s.applied_pct = (uint16_t) g.applied_pct;
    s.next_pct = (uint16_t) g.next_pct;
    s.base_pct = (uint16_t) g.base_pct;
    s.mode = g.auto_mode ? 0 : 1;
    s.reason = g.reason;
    s.seq = g.seq;
    s.active = g.active;
    return s;
  }

  void reset_for_test() {
    std::lock_guard lk(g.mtx);
    g.loaded = true;
    g.apps.clear();
    g.dirty = false;
    g.active = false;
    g.key.clear();
    g.base_pct = 100;
    g.from_pct = 100;
    g.eye_w = 0;
    g.applied_pct = 100;
    g.next_pct = 100;
    g.auto_mode = true;
    g.reason = reason_none;
    g.seq = 0;
    g.path = path_e::steamvr;
    g.paused = false;
    g.keep_probe = false;
  }

}  // namespace vr::rscale
