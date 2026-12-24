/**
 * @file src/vr/vr_compat_host.h
 * @brief §VR-COMPAT（2026-12-09）相容性階梯在 server 裡的部分：紀錄檔的位置與移轉、buildid 快取、協商時查紀錄、
 *        編排器記結果、擷取端的亮度取樣、轉換層 log 的監看、開場前的介面掃描。規則（純函式）在 vr_compat.h／vr_compat_health.h、
 *        檔案格式在 vr_compat_store.h、設計在 docs/specs/vr_compat_ladder.md。
 *
 * 執行緒：
 *   - lookup()、cached_buildid() 給協商（HTTP 執行緒）：只讀 server 自己設定目錄裡的紀錄檔與記憶體，不讀使用者可寫的檔案
 *   - linux_auto_dual_allowed() 給協商（HTTP 執行緒）：會列遊戲資料夾的檔名（不讀內容），每個 build 一次
 *   - note_buildid() 由 Steam 清單的背景重建（編排器的維護）與編排器呼叫
 *   - record_*()、shim_watch_t、scan_game()、read_app_buildid() 在編排執行緒上（後兩者讀使用者可寫的 Steam／遊戲檔案）；
 *     §VR-SCAN-BACKGROUND 起 scan_game() 與 record_scan() 也會由背景掃描執行緒呼叫（紀錄檔本身有 store_mutex）
 *   - note_frame_luma() 任何執行緒（擷取或編碼端；目前還沒有呼叫端，見設計文件「亮度取樣的掛點」）
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

// local includes
#include "vr_compat.h"
#include "vr_compat_health.h"
#include "vr_dual_consist.h"
#include "vr_scan_files.h"

namespace vr::compat {

  /// <server 設定目錄>/vr_compat_state.json
  std::filesystem::path store_path();

  /// 這個 server 的版號（PROJECT_VERSION；沒有＝空）
  std::string server_version();

  /// 最早的一卡一眼失敗紀錄（vr_dualgpu_state.json）不再使用：改名留作備份。server 啟動時呼叫一次（重複呼叫無害）
  void retire_legacy_records();

  // ── buildid ──────────────────────────────────────────────────────────────

  /// 記下一款遊戲目前的 Steam buildid（appmanifest 的 "buildid"）。空字串不記
  void note_buildid(uint32_t appid, const std::string &buildid);
  /// 記憶體裡的值（沒有＝空：協商照紀錄原樣）
  std::string cached_buildid(uint32_t appid);

  // ── 協商（HTTP 執行緒）──────────────────────────────────────────────────

  struct lookup_t {
    bool has_record = false;
    game_record_t record;
    std::string buildid;  ///< cached_buildid()
    std::string server_version;
    std::string dxvk;  ///< §VR-DXVK：dxvk_id()

    /// client_on＝client 的雙顯卡設定是「啟用」
    ladder_ctx_t ctx(bool client_on) const {
      return ladder_ctx_t {has_record ? &record : nullptr, buildid, server_version, client_on, dxvk};
    }
  };

  lookup_t lookup(uint32_t appid);

  /// 協商的結果記一行 [VIPLE-VR-COMPAT] ladder ...
  void log_choice(uint32_t appid, const lookup_t &l, const choice_t &c, const char *applied);

  // ── 編排器記結果（編排執行緒）──────────────────────────────────────────

  void record_failure(uint32_t appid, const std::string &name, step_e step, const std::string &buildid, const std::string &check, const std::string &reason);
  void record_ok(uint32_t appid, const std::string &name, step_e step, const std::string &buildid);
  void record_scan(uint32_t appid, const std::string &buildid, const iface_verdict_t &v);

  // ── 擷取端的亮度取樣 ─────────────────────────────────────────────────────

  /// 一張擷取幀的亮度取樣（Y，0–255）。任何執行緒；很便宜（atomic）
  void note_frame_luma(int mean_y, int max_y, bool full_range = false);

  struct luma_state_t {
    bool available = false;  ///< reset 之後收過取樣
    bool bright_seen = false;
    int64_t dark_ms = -1;  ///< 第一個取樣起一直黑了多久（看過不黑的＝-1）
  };

  void reset_luma();
  luma_state_t luma_state();

  // ── §VR-DUAL-CONSIST：兩眼一致性（擷取／編碼端取樣，任何執行緒）────────────

  /// 一組左右眼縮圖（64×64，見 vr_dual_consist.h）。thumb_ms＝這一組取樣的成本（毫秒，只做記錄）。
  /// §DUAL-CONSIST-BURST：tick＝擷取的幀號；regular＝2 秒排程的那一對（進一致性判定）；burst＝開場逐幀窗口的那一對
  /// （只進開場統計與 log）。兩者可以同時成立。
  void note_dual_thumbs(const thumb_t &left, const thumb_t &right, double thumb_ms = 0.0, uint64_t tick = 0, bool regular = true, bool burst = false);

  struct consist_state_t {
    bool available = false;    ///< reset 之後收過樣本
    uint32_t samples = 0;
    uint32_t bad_samples = 0;
    uint32_t warnings = 0;
    uint32_t drifts = 0;       ///< §DUAL-CONSIST-DRIFT：「比這一場先前明顯變差」成立過幾次（consist_drift_t::fires）
    bool any_bad = false;      ///< 至少一次不一致（consist=warn）
    bool any_warning = false;  ///< 至少一次「連續 N 次不一致」（consist=bad）
    bool cleared = false;      ///< 那些警告之後驅動層核對為相同（consist=cleared，見 consist_clear_t）
    bool verified_wrong = false;  ///< 連續兩次驅動層核對確認第二張卡畫錯（consist=bad）
    consist_status_e last = consist_status_e::ok;
    double last_ratio = 0.0;
    double last_corr = 0.0;
  };

  void reset_dual_consist();
  /// 驅動層核對第二張卡的結論（viple_vr_ipc::VerifyOutcome）。沒有警告時收到的「相同」不會預先排除之後的警告
  void note_dual_verify(bool same, bool second_wrong);
  consist_state_t dual_consist_state();
  /// 目前使用的門檻（給 log／測試）
  consist_limits_t dual_consist_limits();

  // ── 轉換層 log（編排執行緒）─────────────────────────────────────────────

  /// 監看這一次啟動的轉換層 log（Windows：主控台使用者的 OpenComposite log；Linux：xrizer.txt）。begin() 在送出啟動之前
  /// 呼叫；poll() 最多每秒讀一次，只看修改時間在 begin() 之後的檔（轉換層每次啟動會重寫檔案）
  class shim_watch_t {
  public:
    void begin();
    /// 新的判斷（fail 第一次成立時回 true；*v 放判斷）。沒有新東西回 false
    bool poll(shim_verdict_t *v);
    /// 目前看到的不認得的介面（失敗原因用；可空）
    const std::string &unknown_list() const {
      return unknown_;
    }

    const char *shim_name() const;

  private:
    std::filesystem::file_time_type since_ {};
    int64_t last_poll_ms_ = 0;
    bool on_ = false;
    bool reported_ = false;
    std::string unknown_;
    int ignored_other_ = 0;  ///< §VR-OC-APPTYPE：已經記過幾次「別的行程的中止」（每次輪詢都重讀，只在變多時記一行）
  };

  // ── DXVK 的 log（§VR-DXVK；編排執行緒）──────────────────────────────────

  /// 隨附 DXVK 的識別（vr\dxvk\SOURCE.txt 第一行的版本，例：3.1.1-viple1）。Windows 以外、或讀不到時回空
  std::string dxvk_id();

  /// 監看這一次啟動的 <exe>_d3d11.log（DXVK 寫在遊戲 exe 旁）。begin() 在送出啟動之前呼叫（記下目前的長度，之前的不算）；
  /// poll() 最多每秒讀一次、從上次的位置接著讀（每次最多 1 MiB，檔案變短＝遊戲重開、重寫了，從頭讀、次數歸零）；
  /// final_read() 在收場、guard 刪檔之前再讀一次。log 只記次數，不抄內容。Windows 以外沒有作用
  class dxvk_watch_t {
  public:
    void begin(const std::filesystem::path &log_path);
    /// 次數變了回 true（*c 放目前的累計）
    bool poll(dxvk_share_counts_t *c);
    /// 收場前最後讀一次（不受每秒的限制）；之後就不再讀
    void final_read();
    const dxvk_share_counts_t &counts() const {
      return counts_;
    }
    bool on() const {
      return on_;
    }

  private:
    bool read_new();

    std::filesystem::path path_;
    uint64_t offset_ = 0;
    std::string partial_;  ///< 上次讀到斷在行中的尾巴
    dxvk_share_counts_t counts_ {};
    int64_t last_poll_ms_ = 0;
    bool on_ = false;
  };

  // ── 開場前的介面掃描（編排執行緒；讀使用者可寫的遊戲檔案）───────────────

  /// 遊戲安裝目錄裡會有 OpenVR 介面字串的檔案（vr_compat_health.h 的 scan_candidate）＋轉換層本體，比對一次。
  /// 上限：深度 6、讀 32 個檔、每檔 128 MiB、合計 512 MiB。*files 放讀了哪些（log 用）；stats 放讀了多少；
  /// cancel 非空時在各檔／各區塊間檢查並可中途結束（服務停止用）。
  iface_verdict_t scan_game(const std::filesystem::path &install_dir, const std::filesystem::path &shim_binary, std::string *files,
                            scan_stats_t *stats = nullptr, const std::atomic<bool> *cancel = nullptr);

  struct app_info_t {
    std::filesystem::path install_dir;
    std::string buildid;
  };

  /// 這款遊戲的安裝目錄與 buildid（編排執行緒）。install_dir_hint＝已經知道的安裝目錄（<收藏庫>/steamapps/common/<目錄>；
  /// appmanifest 在 <收藏庫>/steamapps/appmanifest_<appid>.acf）；空的時候 Linux 掃一次收藏庫（Windows 回空）。
  /// 讀到的 buildid 順便記進快取（note_buildid）
  app_info_t app_info(uint32_t appid, const std::filesystem::path &install_dir_hint);

#if defined(__linux__)
  /// §AUTO-ALL：「自動」要對沒有已知設定的遊戲用兩張卡之前（協商，HTTP 執行緒）：遊戲資料夾有沒有反作弊。false＝不用兩張卡，
  /// *why／*code 放原因；讀不到資料夾（說不出有沒有）也回 false。結果照 (appid, buildid) 記在記憶體，同一個 build 只列一次檔名
  bool linux_auto_dual_allowed(uint32_t appid, std::string *why, uint8_t *code);
#endif

}  // namespace vr::compat
