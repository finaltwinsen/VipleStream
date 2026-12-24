/**
 * @file src/vr/vr_compat.cpp
 * @brief §VR-COMPAT（2026-12-09）相容性階梯在 server 裡的部分（說明在 vr_compat_host.h、docs/specs/vr_compat_ladder.md）。
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cstdlib>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>
#include <vector>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "vr_compat_host.h"
#include "vr_compat_store.h"
#include "vr_orchestrator.h"  // §DUAL-CONSIST-FOV：場次 FOV（current_params）
#include "vr_win_game_probe.h"  // §AUTO-ALL：scan_anticheat（檔名規則兩個平台共用）
#if defined(_WIN32)
  #include "src/platform/windows/vr_win_user.h"
#elif defined(__linux__)
  #include "src/platform/linux/vr_linux_steam.h"
#endif

using namespace std::literals;
namespace fs = std::filesystem;

namespace vr::compat {
  namespace {
    std::mutex g_build_mtx;
    std::map<uint32_t, std::string> g_buildids;

    std::atomic<int64_t> g_luma_first_ns {0};
    std::atomic<int64_t> g_luma_last_ns {0};
    std::atomic<int64_t> g_luma_log_ns {0};
    std::atomic<bool> g_luma_bright {false};

    // §VR-DUAL-CONSIST：兩眼一致性的狀態（取樣在任何執行緒；編排器只讀）
    std::mutex g_consist_mtx;
    consist_tracker_t g_consist;
    bool g_consist_available = false;
    consist_status_e g_consist_last = consist_status_e::ok;
    double g_consist_last_ratio = 0.0;
    double g_consist_last_corr = 0.0;
    // §REVIEW-1215 R026：場次代號（reset 時遞增）；排隊／背景工作寫回前要比對，避免舊場次污染新場次
    std::atomic<uint64_t> g_dual_epoch {0};
    // §REVIEW-1215 R026：regular 比對的 future 由 g_regular_mtx 保護，任何執行緒都可呼叫 note_dual_thumbs()
    std::mutex g_regular_mtx;
    std::future<void> g_regular_job;

    // §DUAL-CONSIST-BURST（2026-12-14）：開場逐幀抽樣。每對都要比（不能像 2 秒那條「上一個還在跑就跳過」），
    // 所以排進一條背景執行緒依序做；佇列滿（64 對）就跳過並計數。結果只進 g_burst，不碰 g_consist。
    struct burst_job_t {
      thumb_t l {}, r {};
      uint64_t tick = 0;
      int64_t t_ms = 0;
      bool summary = false;  ///< 窗口結束：印摘要
      uint64_t epoch = 0;  ///< §REVIEW-1215 R026：建立時的場次代號
    };
    // §REVIEW-1215 SV-R026：這三個改成刻意不解構（new 出來不 delete）。burst_worker 是 detach 的執行緒、永遠等在 g_burst_cv 上，
    // 行程結束解構靜態物件時 ~condition_variable（pthread_cond_destroy）會等所有等待者離開而卡住，佇列被解構後醒來也是 UB
    std::mutex &g_burst_mtx = *new std::mutex;
    std::condition_variable &g_burst_cv = *new std::condition_variable;
    std::deque<burst_job_t> &g_burst_q = *new std::deque<burst_job_t>;
    bool g_burst_thr = false;
    consist_burst_stats_t g_burst;
    consist_clear_t g_consist_clear;  ///< §DUAL-CONSIST-CLEARED（持 g_consist_mtx）
    eye_freeze_tracker_t g_consist_freeze;  ///< §DUAL-CONSIST-FOV：一眼停格（只餵 2 秒一次的樣本；持 g_consist_mtx）
    // §DUAL-CONSIST-FOV：場次 FOV 換算出來的位移中心，每個場次代號查一次（查到才記；查不到下次再問）
    std::mutex g_consist_fov_mtx;
    uint64_t g_consist_fov_epoch = ~0ull;
    int g_consist_fov_center = 0;
    bool g_consist_fov_linear = true;
    eye_jump_tracker_t g_burst_jump;  ///< §DUAL-CONSIST-JUMP：只在 burst_worker 執行緒用（reset 時持 g_burst_mtx）
    int64_t g_burst_t0_ms = -1;

    int64_t steady_ns() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int64_t steady_ms() {
      return steady_ns() / 1000000;
    }

    int64_t unix_now() {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    /// 讀使用者可寫的檔案：Windows 走主控台使用者身分＋reparse 檢查（vr_win_user.h）；Linux server 本來就是那個使用者。
    /// cap 以內讀整個檔；tail＝超過 cap 時讀尾端。回 false＝讀不到或不安全
    bool read_user_bytes(const fs::path &p, size_t cap, bool tail, std::string &out) {
      out.clear();
#if defined(_WIN32)
      namespace wu = ::vr::platform::win_user;
      const wu::read_e r = tail ? wu::read_console_user_file_tail(p, cap, out) : wu::read_console_user_file(p, cap, out);
      return r == wu::read_e::ok;
#else
      std::error_code ec;
      if (!fs::is_regular_file(fs::symlink_status(p, ec)) || ec) {
        return false;
      }
      std::ifstream f(p, std::ios::binary);
      if (!f) {
        return false;
      }
      f.seekg(0, std::ios::end);
      const std::streamoff size = f.tellg();
      if (size < 0) {
        return false;
      }
      std::streamoff from = 0;
      if (static_cast<uint64_t>(size) > cap) {
        if (!tail) {
          return false;
        }
        from = size - static_cast<std::streamoff>(cap);
      }
      f.seekg(from, std::ios::beg);
      out.resize(static_cast<size_t>(size - from));
      f.read(out.data(), static_cast<std::streamsize>(out.size()));
      out.resize(static_cast<size_t>(std::max<std::streamsize>(f.gcount(), 0)));
      return true;
#endif
    }

    std::string path_str(const fs::path &p) {
#if defined(_WIN32)
      const auto u8 = p.u8string();
      return std::string(u8.begin(), u8.end());
#else
      return p.string();
#endif
    }

    /// 轉換層 log 的候選路徑
    std::vector<fs::path> shim_log_paths() {
      std::vector<fs::path> out;
#if defined(_WIN32)
      if (const auto lad = ::vr::platform::win_user::local_appdata()) {
        out.push_back(*lad / L"OpenComposite" / L"logs" / L"opencomposite.log");
      }
#elif defined(__linux__)
      if (const char *x = std::getenv("XDG_STATE_HOME"); x && *x == '/') {
        out.push_back(fs::path(x) / "xrizer" / "xrizer.txt");
      }
      if (const char *h = std::getenv("HOME"); h && *h == '/') {
        const fs::path p = fs::path(h) / ".local" / "state" / "xrizer" / "xrizer.txt";
        if (std::find(out.begin(), out.end(), p) == out.end()) {
          out.push_back(p);
        }
      }
#endif
      return out;
    }

    constexpr size_t kShimLogCap = 4u << 20;
    constexpr size_t kShimHead = 256;

    struct shim_base_t {
      fs::path path;
      std::string head;  ///< begin() 時檔案的前 256 位元組（轉換層重寫檔案時會不同）
      size_t size = 0;
    };

    std::mutex g_shim_mtx;
    std::vector<shim_base_t> g_shim_base;  ///< 只在編排執行緒用；鎖只是保險
  }  // namespace

  fs::path store_path() {
    return platf::appdata() / kStoreFile;
  }

  std::string server_version() {
#ifdef PROJECT_VERSION
    return PROJECT_VERSION;
#else
    return {};
#endif
  }

  void retire_legacy_records() {
    const migrate_result_t m = retire_legacy_file(platf::appdata());
    if (m.done) {
      BOOST_LOG(info) << "[VIPLE-VR-COMPAT] old one-GPU-per-eye failure records (" << ::vr::dualgpu::kStateFile << ") are no longer used; kept as "
                      << ::vr::dualgpu::kStateFile << ".migrated";
    } else if (!m.error.empty()) {
      BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << m.error << " (will retry at the next start)";
    }
  }

  // ── buildid ────────────────────────────────────────────────────────────

  void note_buildid(uint32_t appid, const std::string &buildid) {
    if (appid == 0 || buildid.empty() || buildid.size() > 20) {
      return;
    }
    std::lock_guard lk(g_build_mtx);
    auto &cur = g_buildids[appid];
    if (cur != buildid) {
      if (!cur.empty()) {
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] appid=" << appid << " Steam build changed " << cur << " -> " << buildid;
      }
      cur = buildid;
    }
  }

  std::string cached_buildid(uint32_t appid) {
    std::lock_guard lk(g_build_mtx);
    const auto it = g_buildids.find(appid);
    return it == g_buildids.end() ? std::string() : it->second;
  }

  app_info_t app_info(uint32_t appid, const fs::path &install_dir_hint) {
    app_info_t a;
    if (appid == 0) {
      return a;
    }
    a.install_dir = install_dir_hint;
#if defined(__linux__)
    if (a.install_dir.empty()) {
      const auto root = platf::linux_vr::find_steam_root_from_env();
      if (!root.empty()) {
        const std::string id = std::to_string(appid);
        for (const auto &app : platf::linux_vr::scan_steam_apps(root)) {
          if (app.app_id == id) {
            a.install_dir = app.install_dir;
            a.buildid = app.buildid;
            break;
          }
        }
      }
    }
#endif
    if (a.buildid.empty() && !a.install_dir.empty() && a.install_dir.has_parent_path()) {
      // <收藏庫>/steamapps/common/<目錄> → <收藏庫>/steamapps/appmanifest_<appid>.acf
      const fs::path manifest = a.install_dir.parent_path().parent_path() / ("appmanifest_" + std::to_string(appid) + ".acf");
      std::string text;
      if (read_user_bytes(manifest, 1u << 20, false, text)) {
        a.buildid = acf_buildid(text);
      }
    }
    note_buildid(appid, a.buildid);
    return a;
  }

#if defined(__linux__)
  bool linux_auto_dual_allowed(uint32_t appid, std::string *why, uint8_t *code) {
    namespace gp = ::vr::win_game_probe;
    struct entry_t {
      std::string buildid;
      gp::anticheat_e result = gp::anticheat_e::unknown;
    };
    static std::mutex mtx;
    static std::map<uint32_t, entry_t> cache;

    gp::anticheat_e r = gp::anticheat_e::unknown;
    bool hit = false;
    if (const std::string build = cached_buildid(appid); !build.empty()) {
      std::lock_guard lk(mtx);
      if (const auto it = cache.find(appid); it != cache.end() && it->second.buildid == build) {
        r = it->second.result;
        hit = true;
      }
    }
    if (!hit) {
      const int64_t t0 = steady_ms();
      const app_info_t a = app_info(appid, {});
      r = gp::scan_anticheat(a.install_dir);
      BOOST_LOG(info) << "[VIPLE-VR-COMPAT] anti-cheat scan appid=" << appid << " build=" << (a.buildid.empty() ? std::string("?") : a.buildid) << " result="
                      << (r == gp::anticheat_e::none ? "none" : r == gp::anticheat_e::found ? "found" : r == gp::anticheat_e::too_large ? "too_large" : "unknown") << " ms=" << steady_ms() - t0;
      if (!a.buildid.empty() && r != gp::anticheat_e::unknown) {  // 讀不到的下次再看
        std::lock_guard lk(mtx);
        cache[appid] = {a.buildid, r};
      }
    }
    if (r == gp::anticheat_e::none) {
      return true;
    }
    if (why) {
      *why = r == gp::anticheat_e::found ? "the game ships anti-cheat; automatic does not load the dual-GPU layer into it" :
                                           "cannot tell whether the game ships anti-cheat (its install folder is unreadable or too large); choose On to use two GPUs";
    }
    if (code) {
      *code = r == gp::anticheat_e::found ? VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT : VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
    }
    return false;
  }
#endif

  // ── 協商 ───────────────────────────────────────────────────────────────

  lookup_t lookup(uint32_t appid) {
    lookup_t l;
    l.server_version = server_version();
    if (appid == 0) {
      return l;
    }
    l.buildid = cached_buildid(appid);
    l.dxvk = dxvk_id();  // §VR-DXVK：換了 DXVK 的 d3d11_share 紀錄不擋
    l.has_record = find_record(store_path(), appid, &l.record);
    return l;
  }

  void log_choice(uint32_t appid, const lookup_t &l, const choice_t &c, const char *applied) {
    std::string failed;
    if (l.has_record) {
      for (const auto &[s, f] : l.record.failed) {
        failed += failed.empty() ? "" : ",";
        failed += step_name(s);
      }
    }
    BOOST_LOG(info) << "[VIPLE-VR-COMPAT] ladder appid=" << appid << " build=" << (l.buildid.empty() ? "?"s : l.buildid)
                    << " record=" << (l.has_record ? "build " + (l.record.buildid.empty() ? "?"s : l.record.buildid) + " failed=[" + failed + "]" +
                                                       (l.record.last_ok ? " last_ok="s + step_name(*l.record.last_ok) : ""s) :
                                                     "none"s)
                    << " choice=" << (c.any ? step_name(c.step) : "none") << (c.floor_forced ? " (floor, every step failed before)" : "")
                    << (c.retry_new_build ? " (new build: retrying)" : "") << " applied=" << applied << " reason=" << c.reason
                    << (c.skipped.empty() ? ""s : " skipped=[" + c.skipped + "]");
  }

  // ── 編排器記結果 ────────────────────────────────────────────────────────

  void record_failure(uint32_t appid, const std::string &name, step_e step, const std::string &buildid, const std::string &check, const std::string &reason) {
    if (appid == 0) {
      return;
    }
    const std::string ver = server_version();
    const std::string dxvk = check == kCheckD3d11Share ? dxvk_id() : std::string();
    std::string err;
    bool reset = false;
    const bool ok = update_record(store_path(), appid, [&](game_record_t &r) {
      if (!name.empty()) {
        r.name = name;
      }
      reset = new_build(r, buildid);
      note_failure(r, step, buildid, reason, check, ver, unix_now());
      if (check == kCheckD3d11Share) {
        if (const auto it = r.failed.find(step); it != r.failed.end()) {
          it->second.dxvk = dxvk;  // §VR-DXVK：換了 DXVK 就自動失效（dxvk_stale）
        }
      }
    }, &err);
    BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] failure recorded appid=" << appid << " step=" << step_name(step) << " build=" << (buildid.empty() ? "?"s : buildid)
                       << " check=" << check << " reason=" << reason << (reset ? " (new build: earlier results cleared)" : "")
                       << (ok ? ""s : " - could not save: " + err);
  }

  void record_ok(uint32_t appid, const std::string &name, step_e step, const std::string &buildid) {
    if (appid == 0) {
      return;
    }
    const std::string ver = server_version();
    std::string err;
    bool reset = false;
    const bool ok = update_record(store_path(), appid, [&](game_record_t &r) {
      if (!name.empty()) {
        r.name = name;
      }
      reset = new_build(r, buildid);
      note_ok(r, step, buildid, ver, unix_now());
    }, &err);
    BOOST_LOG(info) << "[VIPLE-VR-COMPAT] works appid=" << appid << " step=" << step_name(step) << " build=" << (buildid.empty() ? "?"s : buildid)
                    << (reset ? " (new build: earlier results cleared)" : "") << (ok ? ""s : " - could not save: " + err);
  }

  void record_scan(uint32_t appid, const std::string &buildid, const iface_verdict_t &v) {
    if (appid == 0) {
      return;
    }
    const std::string ver = server_version();
    std::string err;
    const bool ok = update_record(store_path(), appid, [&](game_record_t &r) {
      r.scan.buildid = buildid.empty() ? r.buildid : buildid;
      r.scan.server_version = ver;
      r.scan.verdict = v.verdict;
      r.scan.detail = v.detail.size() > kMaxField ? v.detail.substr(0, kMaxField) : v.detail;
      r.scan.time = unix_now();
    }, &err);
    if (!ok) {
      BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] could not save the interface scan of appid=" << appid << ": " << err;
    }
  }

  // ── 亮度 ───────────────────────────────────────────────────────────────

  void note_frame_luma(int mean_y, int max_y, bool full_range) {
    if (mean_y < 0 || max_y < 0) {
      return;
    }
    const int64_t now = steady_ns();
    int64_t zero = 0;
    g_luma_first_ns.compare_exchange_strong(zero, now, std::memory_order_relaxed);
    g_luma_last_ns.store(now, std::memory_order_relaxed);
    const bool dark = luma_dark(max_y, full_range);
    if (!dark) {
      g_luma_bright.store(true, std::memory_order_relaxed);
    }
    int64_t prev_log = g_luma_log_ns.load(std::memory_order_relaxed);
    if (prev_log == 0 || now - prev_log >= 10LL * 1000 * 1000 * 1000) {
      if (g_luma_log_ns.compare_exchange_strong(prev_log, now, std::memory_order_relaxed)) {
        BOOST_LOG(debug) << "[VIPLE-VR-COMPAT] luma mean=" << mean_y << " max=" << max_y << " range=" << (full_range ? "full" : "limited")
                         << " dark=" << (dark ? 1 : 0);
      }
    }
  }

  void reset_luma() {
    g_luma_first_ns.store(0);
    g_luma_last_ns.store(0);
    g_luma_log_ns.store(0);
    g_luma_bright.store(false);
  }

  luma_state_t luma_state() {
    luma_state_t s;
    const int64_t first = g_luma_first_ns.load(std::memory_order_relaxed);
    const int64_t last = g_luma_last_ns.load(std::memory_order_relaxed);
    s.available = first != 0;
    s.bright_seen = g_luma_bright.load(std::memory_order_relaxed);
    s.dark_ms = !s.available || s.bright_seen ? -1 : (last - first) / 1000000;
    return s;
  }

  // ── §VR-DUAL-CONSIST：兩眼一致性 ──────────────────────────────────────────

  consist_limits_t dual_consist_limits() {
    consist_limits_t lim {};
    lim.min_ratio = ::config::vr.dual_consist_min_ratio;
    lim.min_corr = ::config::vr.dual_consist_min_corr;
    lim.warn_after = ::config::vr.dual_consist_warn_after;
    if (!(lim.min_ratio > 0.05 && lim.min_ratio < 1.0)) {
      lim.min_ratio = consist_limits_t {}.min_ratio;
    }
    if (!(lim.min_corr > 0.0 && lim.min_corr <= 1.0)) {
      lim.min_corr = consist_limits_t {}.min_corr;
    }
    // 舊的區塊 p25 只記錄（正常一卡一眼會低到 0.01）；判定改用梯度區塊相關，門檻是固定 0.25，
    // 不跟著 min_corr 走（min_corr 0.50 的 0.6 倍是 0.30，C3 實測太嚴）。
    lim.min_block_corr = lim.min_corr * 0.6;
    return lim;
  }

  namespace {
    /// §DUAL-CONSIST-FOV：比對用的門檻＝dual_consist_limits()＋這一場的位移中心（由場次 FOV 算無限遠視差）。
    /// 拿不到 FOV（沒有場次、FOV 全 0）時 shift_centered 維持 false，搜尋範圍照舊 ±shift_range。
    /// 會拿編排器的鎖：只能在沒有持 g_consist_mtx／g_burst_mtx 的地方呼叫，也不可以從 reset_dual_consist() 呼叫。
    consist_limits_t session_consist_limits(uint64_t epoch) {
      consist_limits_t lim = dual_consist_limits();
      int center = 0;
      bool linear = true;
      bool have = false;
      {
        std::lock_guard lk(g_consist_fov_mtx);
        if (g_consist_fov_epoch == epoch) {
          center = g_consist_fov_center;
          linear = g_consist_fov_linear;
          have = true;
        }
      }
      if (!have) {
        const auto params = ::vr::orchestrator::current_params();
        if (params && infinity_shift_from_fov(params->fov, center)) {
          // 注視點變形或分塊時縮圖不是整眼的線性畫面，FOV 換算的中心只當參考：與舊的 ±shift_range 取聯集
          linear = params->fovea == 100 && params->tile_w <= 0;
          have = true;
          bool first = false;
          {
            std::lock_guard lk(g_consist_fov_mtx);
            first = g_consist_fov_epoch != epoch;
            g_consist_fov_epoch = epoch;
            g_consist_fov_center = center;
            g_consist_fov_linear = linear;
          }
          if (first) {
            consist_limits_t shown = lim;
            shown.shift_centered = true;
            shown.shift_center = center;
            shown.shift_keep_range = !linear;
            int lo = 0;
            int hi = 0;
            consist_shift_window(shown, lo, hi);
            BOOST_LOG(info) << "[VIPLE-DUAL-CONSIST] shift window: center=" << center << " search=" << lo << ".." << hi
                            << (linear ? " (from session FOV)" : " (from session FOV, foveated/tiled: union with the default range)");
          }
        }
      }
      if (have) {
        lim.shift_centered = true;
        lim.shift_center = center;
        lim.shift_keep_range = !linear;
      }
      return lim;
    }

    void burst_worker() {
      for (;;) {
        burst_job_t j;
        {
          std::unique_lock lk(g_burst_mtx);
          g_burst_cv.wait(lk, [] {
            return !g_burst_q.empty();
          });
          j = std::move(g_burst_q.front());
          g_burst_q.pop_front();
        }
        // §REVIEW-1215 R026：reset 之後才被取出的舊場次工作直接丟棄
        if (j.epoch != g_dual_epoch.load(std::memory_order_acquire)) {
          continue;
        }
        if (j.summary) {
          std::lock_guard lk(g_burst_mtx);
          if (j.epoch != g_dual_epoch.load(std::memory_order_acquire)) {
            continue;
          }
          if (g_burst.samples && !g_burst.reported) {
            g_burst.reported = true;
            BOOST_LOG(info) << format_burst_summary(g_burst, 20.0);
          }
          continue;
        }
        const consist_limits_t lim = session_consist_limits(j.epoch);  // §DUAL-CONSIST-FOV
        const consist_compare_t cmp = compare_thumbs(j.l, j.r, lim);
        eye_jump_t jump;
        const consist_sample_t s = consist_sample_from(cmp, j.t_ms);  // unsure 不算不一致
        std::lock_guard lk(g_burst_mtx);
        if (j.epoch != g_dual_epoch.load(std::memory_order_acquire)) {
          continue;  // §REVIEW-1215 R026：比對期間已 reset，舊場次結果丟棄
        }
        jump = g_burst_jump.push(j.l, j.r, j.tick);  // §DUAL-CONSIST-JUMP
        if (g_burst.reported) {
          continue;  // 已經印過摘要（新的場次會 reset）
        }
        if (g_burst_t0_ms < 0) {
          g_burst_t0_ms = j.t_ms;
        }
        g_burst.note(s, j.tick);
        if (!s.ok) {
          BOOST_LOG(info) << format_burst_sample(s, j.tick, j.t_ms - g_burst_t0_ms);
        }
        if (jump.found) {
          g_burst.note_jump(jump.tick);
          BOOST_LOG(info) << format_eye_jump(jump, j.t_ms - g_burst_t0_ms);
        }
      }
    }

    void burst_push(burst_job_t &&j) {
      std::lock_guard lk(g_burst_mtx);
      if (!j.summary && g_burst_q.size() >= 64) {
        g_burst.skipped++;
        return;
      }
      if (!g_burst_thr) {
        try {
          std::thread(burst_worker).detach();
          g_burst_thr = true;
        } catch (...) {
          return;
        }
      }
      g_burst_q.push_back(std::move(j));
      g_burst_cv.notify_one();
    }
  }  // namespace

  void note_dual_thumbs(const thumb_t &left, const thumb_t &right, double thumb_ms, uint64_t tick, bool regular, bool burst) {
    // §REVIEW-1215 R026：整次呼叫共用同一個場次代號，reset 之後才完成的工作會被丟棄
    const uint64_t epoch = g_dual_epoch.load(std::memory_order_acquire);
    if (burst) {
      burst_job_t j;
      j.l = left;
      j.r = right;
      j.tick = tick;
      j.t_ms = steady_ms();
      j.epoch = epoch;
      burst_push(std::move(j));
    } else {
      bool want_summary = false;
      {
        std::lock_guard lk(g_burst_mtx);
        want_summary = g_burst.samples > 0 && !g_burst.reported;
      }
      if (want_summary) {
        burst_job_t j;
        j.summary = true;
        j.epoch = epoch;
        burst_push(std::move(j));
      }
    }
    if (!regular) {
      return;
    }
    // 比對（21 個水平位移的相關係數）放到背景執行緒，不佔轉換／編碼那條執行緒；上一個還在跑就跳過這一組
    // §REVIEW-1215 R026：future 改由 g_regular_mtx 保護，get() 與背景工作都包 try/catch，任何執行緒可安全呼叫
    std::lock_guard lk(g_regular_mtx);
    if (g_regular_job.valid() && g_regular_job.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
      return;
    }
    if (g_regular_job.valid()) {
      try {
        g_regular_job.get();
      } catch (...) {
        // 上一組背景工作失敗：忽略，不影響這一組
      }
    }
    try {
      g_regular_job = std::async(std::launch::async, [left, right, thumb_ms, epoch] {
        try {
          const consist_limits_t lim = session_consist_limits(epoch);  // §DUAL-CONSIST-FOV
          const consist_compare_t cmp = compare_thumbs(left, right, lim);
          consist_sample_t s = consist_sample_from(cmp, steady_ms(), thumb_ms);

          std::lock_guard lk(g_consist_mtx);
          // §REVIEW-1215 R026：reset 之後舊場次的結果不可寫進新場次
          if (epoch != g_dual_epoch.load(std::memory_order_acquire)) {
            return;
          }
          // §DUAL-CONSIST-FOV：一眼停格（連續 3 個樣本完全相同、另一眼有變化）；沒有別的原因時狀態改成 one_eye_frozen
          consist_apply_freeze(s, g_consist_freeze.push(left, right));
          g_consist_available = true;
          g_consist_last = s.status;
          g_consist_last_ratio = cmp.ratio;
          g_consist_last_corr = cmp.corr;
          const consist_tick_t t = g_consist.on_sample(s, lim);
          if (!s.ok || s.unsure) {  // §DUAL-CONSIST-FOV：不確定的樣本也印在 info（離線重算要用）
            BOOST_LOG(info) << format_consist_sample(s, t.bad_streak);
          } else if (::config::vr.dual_consist_log_samples) {
            BOOST_LOG(info) << format_consist_sample(s, t.bad_streak);
          } else {
            BOOST_LOG(debug) << format_consist_sample(s, t.bad_streak);
          }
          if (t.log_warning) {
            BOOST_LOG(warning) << format_consist_warning(s, t.bad_streak, g_consist.warnings);
          }
          if (t.log_drift) {  // §DUAL-CONSIST-DRIFT：server 的 dual_side_tasks_t 看到 drifts 增加會請驅動層核對
            BOOST_LOG(info) << format_consist_drift(t.drift, g_consist.drift.fires, g_consist.drift.gap_ms);
          }
          if (t.log_summary) {
            BOOST_LOG(info) << format_consist_summary(t.window, g_consist.warnings);
          }
        } catch (...) {
          // 背景比對／記錄例外不可存進 future，避免下次呼叫未捕捉重拋
        }
      });
    } catch (...) {
      // 背景工作建立失敗（資源不足）：這一組就跳過，不影響串流
    }
  }

  void reset_dual_consist() {
    // §REVIEW-1215 R026：遞增場次代號並清空 burst 佇列，讓舊場次排隊／執行中的工作不能寫進新場次
    g_dual_epoch.fetch_add(1, std::memory_order_acq_rel);
    {
      std::lock_guard bl(g_burst_mtx);  // §DUAL-CONSIST-BURST：新場次重新統計開場
      g_burst_q.clear();
      g_burst = consist_burst_stats_t {};
      g_burst_t0_ms = -1;
      g_burst_jump.reset();
    }
    std::lock_guard lk(g_consist_mtx);
    g_consist.reset();
    g_consist_freeze.reset();
    g_consist_clear = {};
    g_consist_available = false;
    g_consist_last = consist_status_e::ok;
    g_consist_last_ratio = 0.0;
    g_consist_last_corr = 0.0;
  }

  void note_dual_verify(bool same, bool second_wrong) {
    std::lock_guard lk(g_consist_mtx);
    g_consist_clear.on_verify(same, second_wrong, g_consist.warnings);
  }

  consist_state_t dual_consist_state() {
    std::lock_guard lk(g_consist_mtx);
    consist_state_t s;
    s.available = g_consist_available;
    s.samples = g_consist.samples;
    s.bad_samples = g_consist.bad_samples;
    s.warnings = g_consist.warnings;
    s.drifts = g_consist.drift.fires;
    s.any_bad = g_consist.any_bad;
    s.any_warning = g_consist.any_warning;
    s.cleared = g_consist_clear.cleared(g_consist.warnings);
    s.verified_wrong = g_consist_clear.verified_wrong;
    s.last = g_consist_last;
    s.last_ratio = g_consist_last_ratio;
    s.last_corr = g_consist_last_corr;
    return s;
  }

  // ── 轉換層 log ─────────────────────────────────────────────────────────

  const char *shim_watch_t::shim_name() const {
#if defined(_WIN32)
    return "OpenComposite";
#else
    return "xrizer";
#endif
  }

  void shim_watch_t::begin() {
    on_ = true;
    reported_ = false;
    unknown_.clear();
    last_poll_ms_ = 0;
    since_ = fs::file_time_type::clock::now() - 2s;
    std::lock_guard lk(g_shim_mtx);
    g_shim_base.clear();
    for (const auto &p : shim_log_paths()) {
      shim_base_t b;
      b.path = p;
      std::string text;
      if (read_user_bytes(p, kShimLogCap, false, text)) {
        b.size = text.size();
        b.head = text.substr(0, kShimHead);
      }
      g_shim_base.push_back(std::move(b));
    }
  }

  bool shim_watch_t::poll(shim_verdict_t *v) {
    if (!on_ || reported_) {
      return false;
    }
    const int64_t now = steady_ms();
    if (now - last_poll_ms_ < 1000) {
      return false;
    }
    last_poll_ms_ = now;
    std::lock_guard lk(g_shim_mtx);
    for (const auto &b : g_shim_base) {
      std::error_code ec;
      const auto mt = fs::last_write_time(b.path, ec);
      if (ec || mt < since_) {
        continue;  // 這一次啟動沒寫過
      }
      std::string text;
      if (!read_user_bytes(b.path, kShimLogCap, false, text) && !read_user_bytes(b.path, kShimLogCap, true, text)) {
        continue;
      }
      // 轉換層重寫了檔案（開頭不同）＝整份都是這一次的；開頭一樣＝接在後面寫，只看 begin() 之後多出來的
      std::string_view fresh(text);
      if (text.size() >= b.size && !b.head.empty() && text.compare(0, b.head.size(), b.head) == 0) {
        fresh.remove_prefix(b.size);
      }
      const shim_report_t r = parse_shim_log(fresh);
      if (r.ignored_other_process > ignored_other_) {
        ignored_other_ = r.ignored_other_process;
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] " << shim_name()
                        << " refused a non-game process (unsupported apptype, e.g. a Steam background process) - not counted as the game failing";
      }
      const shim_verdict_t sv = judge_shim(r, shim_name());
      if (!sv.unknown_list.empty() && sv.unknown_list != unknown_) {
        unknown_ = sv.unknown_list;
        BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << shim_name() << " reports interfaces it does not implement: " << unknown_ << " (" << path_str(b.path) << ")";
      }
      if (sv.fail) {
        reported_ = true;
        if (v) {
          *v = sv;
        }
        return true;
      }
    }
    return false;
  }

  // ── DXVK 的 log（§VR-DXVK）──────────────────────────────────────────────

  std::string dxvk_id() {
#if defined(_WIN32)
    namespace wu = ::vr::platform::win_user;
    const fs::path p = wu::server_install_dir() / L"vr" / L"dxvk" / L"SOURCE.txt";
    std::string text;
    if (wu::read_console_user_file(p, 64u * 1024u, text) != wu::read_e::ok) {
      return {};
    }
    return dxvk_id_from_source(text);
#else
    return {};
#endif
  }

  namespace {
    constexpr size_t kDxvkReadCap = 1u << 20;  ///< 每次最多讀 1 MiB（遊戲的 log 可到十幾 MB；沒讀完的下一秒接著讀）
  }  // namespace

  void dxvk_watch_t::begin(const fs::path &log_path) {
    path_ = log_path;
    partial_.clear();
    counts_ = {};
    offset_ = 0;
    last_poll_ms_ = 0;
    on_ = !log_path.empty();
#if defined(_WIN32)
    if (on_) {
      // 送出啟動前的長度：之前留下的內容不算這一次（遊戲啟動時 DXVK 會重寫檔案，那時長度變短、從頭讀）
      namespace wu = ::vr::platform::win_user;
      std::string ignored;
      uint64_t size = 0;
      bool restarted = false;
      if (wu::read_console_user_file_from(log_path, UINT64_MAX, 0, ignored, &size, &restarted) == wu::read_e::ok) {
        offset_ = size;
      }
    }
#else
    on_ = false;
#endif
  }

  bool dxvk_watch_t::read_new() {
#if defined(_WIN32)
    namespace wu = ::vr::platform::win_user;
    std::string text;
    uint64_t size = 0;
    bool restarted = false;
    if (wu::read_console_user_file_from(path_, offset_, kDxvkReadCap, text, &size, &restarted) != wu::read_e::ok) {
      return false;  // 還沒有檔案、或不安全：不讀
    }
    const dxvk_share_counts_t before = counts_;
    if (restarted) {
      // 檔案變短＝重寫了（遊戲重開）：換了一個行程，次數從頭算
      partial_.clear();
      counts_ = {};
      offset_ = 0;
    }
    offset_ += text.size();
    std::string buf = std::move(partial_);
    buf += text;
    const size_t used = parse_dxvk_share_log(buf, counts_);
    partial_ = buf.substr(used);
    if (partial_.size() > 64u * 1024u) {
      partial_.clear();  // 沒有換行的超長內容不累積
    }
    return before.open_failed != counts_.open_failed || before.export_failed != counts_.export_failed || before.opened_ok != counts_.opened_ok;
#else
    return false;
#endif
  }

  bool dxvk_watch_t::poll(dxvk_share_counts_t *c) {
    if (!on_) {
      return false;
    }
    const int64_t now = steady_ms();
    if (now - last_poll_ms_ < 1000) {
      return false;
    }
    last_poll_ms_ = now;
    const bool changed = read_new();
    if (changed) {
      BOOST_LOG(info) << "[VIPLE-VR-DXVK] shared textures: export failed=" << counts_.export_failed << " open failed=" << counts_.open_failed
                      << " opened in-process=" << counts_.opened_ok;
    }
    if (c) {
      *c = counts_;
    }
    return changed;
  }

  void dxvk_watch_t::final_read() {
    if (!on_) {
      return;
    }
    if (read_new()) {
      BOOST_LOG(info) << "[VIPLE-VR-DXVK] shared textures at the end: export failed=" << counts_.export_failed << " open failed=" << counts_.open_failed
                      << " opened in-process=" << counts_.opened_ok;
    }
    on_ = false;
  }

  // ── 介面掃描 ───────────────────────────────────────────────────────────

  namespace {
    /// 轉換層本體（server 自己安裝目錄裡的檔）整份讀入後抽介面；用大小預留空間，避免 stringstream 逐段複製
    void scan_shim_ifaces(const fs::path &shim_binary, iface_map_t &shim) {
      std::ifstream f(shim_binary, std::ios::binary);
      if (!f) {
        return;
      }
      f.seekg(0, std::ios::end);
      const std::streamoff size = f.tellg();
      if (size > 0) {
        f.seekg(0, std::ios::beg);
        std::string bytes(static_cast<size_t>(size), '\0');
        f.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<size_t>(std::max<std::streamsize>(f.gcount(), 0)));
        extract_ifaces(bytes, shim);
        return;
      }
      if (size == 0) {
        return;
      }
      // 不是可 seek 的檔（例：特殊裝置檔）：照舊整份讀
      f.clear();
      f.seekg(0, std::ios::beg);
      std::stringstream ss;
      ss << f.rdbuf();
      const std::string bytes = ss.str();
      extract_ifaces(bytes, shim);
    }

    /// 遊戲檔的讀取（§VR-SCAN-BACKGROUND）：Windows 走主控台使用者身分＋reparse 檢查，再一次餵一大塊給串流掃描；
    /// 其餘平台用 std::ifstream 分塊讀（同樣先檢查不是符號連結）。cancel 在區塊之間檢查。
    bool read_scan_file(const fs::path &p, uint64_t cap, const scan_feed_fn &feed, const std::atomic<bool> *cancel) {
#if defined(_WIN32)
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        return false;
      }
      std::string bytes;
      if (!read_user_bytes(p, static_cast<size_t>(cap), false, bytes)) {
        return false;
      }
      for (size_t off = 0; off < bytes.size(); off += kScanStreamChunk) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          return false;
        }
        const std::string_view view(bytes.data() + off, std::min(kScanStreamChunk, bytes.size() - off));
        if (!feed(view)) {
          break;
        }
      }
      return true;
#else
      return default_scan_read_file(p, cap, feed, cancel);
#endif
    }
  }  // namespace

  iface_verdict_t scan_game(const fs::path &install_dir, const fs::path &shim_binary, std::string *files, scan_stats_t *stats, const std::atomic<bool> *cancel) {
    if (stats) {
      *stats = scan_stats_t {};
    }
    iface_map_t shim;
    if (!(cancel && cancel->load(std::memory_order_relaxed))) {
      scan_shim_ifaces(shim_binary, shim);
    }
    return scan_game_with_reader(install_dir, shim, read_scan_file, files, stats, cancel);
  }

}  // namespace vr::compat
