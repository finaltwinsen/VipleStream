/**
 * @file src/vr/vr_compat.h
 * @brief §VR-COMPAT（2026-12-09）PCVR 遊戲啟動的相容性階梯：純邏輯——階梯的三個步驟、每款遊戲（appid＋Steam buildid）的紀錄、
 *        這一場從哪一步開始、結果怎麼記。不依賴 Boost、nlohmann 與 server 全域狀態，單元測試直接打（tests/unit/test_vr_compat.cpp）。
 *        設計說明在 docs/specs/vr_compat_ladder.md。
 *
 * 階梯（最好的在前；哪幾步可用由平台與設定決定，可用的判斷沿用既有的 decide()，這裡只看「可不可用」的結果）：
 *   1. dual     異色瞳：我們的 runtime＋一卡一眼 layer（Linux；Windows 走 runtime 路徑 M2）
 *   2. runtime  單卡、我們的 runtime（Linux；Windows 的 runtime 路徑 M1，vr_windows_runtime_path）
 *   3. steamvr  傳統 SteamVR 路徑（只有 Windows）。Linux 的最底一步是 runtime
 *
 * 紀錄只記「能歸咎於這一步」的失敗（健康檢查的判斷在 vr_compat_health.h）。同一個 build 失敗過的步驟下一場跳過；
 * dual 建在 runtime 上，runtime 失敗過的話 dual 也跳過。遊戲換了 build（buildid 跟紀錄不同）就從最好的那一步再試一次，
 * 那一次的結果寫回紀錄時把舊 build 的結果清掉（舊 build 號留在 prev_buildid）。紀錄沒有 build 號（從舊的一卡一眼
 * 失敗紀錄移轉過來的）時，第一次記結果只蓋上 build 號、不清紀錄：移轉來的失敗維持到下一次遊戲更新或網頁清除。
 * 每一步都被擋的話還是選最底的那一步（不能因為紀錄就不開遊戲）。
 *
 * §DUAL-RULES（2026-12-17）：紀錄擋不擋一卡一眼看 client 的模式（step_blocked()）。「啟用」是使用者的選擇，只有「遊戲根本跑不起來、
 * 同一次啟動又退不回來」的紀錄才擋，而且只在記下它的那個 server 版本；其他失敗每場重試，再犯由當場的偵測處理。「自動」照舊用紀錄
 * 略過。速度、過熱、兩張卡重複畫、開發用故障注入與來源不明的舊紀錄一律不算（failure_ignored()，讀檔時就丟掉）。
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

// local includes
#include "src/platform/windows/vdf_parser.h"  // header-only、平台無關（Linux 的 Steam 掃描也用它）
#include "vr_dualgpu_record.h"  // §VR-DUAL-AUTO：「自動」的量測紀錄（純邏輯，只用標準函式庫）

namespace vr::compat {

  /// appmanifest_<appid>.acf 的 AppState.buildid（只收 1–20 位數字；沒有或不像回空）
  inline std::string acf_buildid(std::string_view acf_text) {
    const auto root = viple::vdf::parse(acf_text);
    if (!root) {
      return {};
    }
    const auto *st = root->child("AppState");
    if (!st || !st->is_map()) {
      return {};
    }
    std::string b = st->leaf_or("buildid");
    if (b.empty() || b.size() > 20) {
      return {};
    }
    for (const char c : b) {
      if (c < '0' || c > '9') {
        return {};
      }
    }
    return b;
  }

  enum class step_e : uint8_t {
    dual = 0,
    runtime = 1,
    steamvr = 2,
  };

  inline constexpr int kSteps = 3;

  /// log 與紀錄檔用的名稱
  inline const char *step_name(step_e s) {
    switch (s) {
      case step_e::dual:
        return "dual";
      case step_e::runtime:
        return "runtime";
      case step_e::steamvr:
        return "steamvr";
    }
    return "?";
  }

  inline std::optional<step_e> parse_step(std::string_view s) {
    if (s == "dual") {
      return step_e::dual;
    }
    if (s == "runtime") {
      return step_e::runtime;
    }
    if (s == "steamvr") {
      return step_e::steamvr;
    }
    return std::nullopt;
  }

  /// 這一步之下還有沒有別的步驟可退（Linux 的 runtime、Windows 的 steamvr 是最底）
  inline bool is_floor(step_e s, bool linux_host) {
    return linux_host ? s == step_e::runtime : s == step_e::steamvr;
  }

  /// §VR-COMPAT：可歸咎失敗的紀錄步驟與同次啟動退單卡決策
  struct failure_route_t {
    step_e record_step = step_e::runtime;
    bool relaunch_one_gpu = false;
  };

  /// §VR-COMPAT：決定一個可歸咎的失敗要記在階梯的哪一步、以及是否應在同一次啟動裡從 dual 退回單卡重開。
  /// shim／shim_scan／hello_timeout 與一卡一眼無關：記在 runtime、不重開成單卡；
  /// game_exited／game_exited_early（遊戲開了又自己結束）記在目前這一步且同次啟動不再重開（避免遊戲被開兩次）；
  /// 其餘於 dual 步驟發生的失敗才記在 dual 並允許同次退單卡。
  inline failure_route_t route_compat_failure(step_e current_step, std::string_view check) {
    failure_route_t r;
    // §VR-DXVK：d3d11_share（DXVK 開不了共用貼圖）也一樣：單卡重開用的是遊戲旁同一份 DXVK，重開沒有用
    if (check == "shim" || check == "shim_scan" || check == "hello_timeout" || check == "d3d11_share") {
      r.record_step = step_e::runtime;
      r.relaunch_one_gpu = false;
      return r;
    }
    r.record_step = current_step;
    r.relaunch_one_gpu = (current_step == step_e::dual) && check != "game_exited" && check != "game_exited_early";
    return r;
  }

  // ── 紀錄 ────────────────────────────────────────────────────────────────

  struct step_result_t {
    std::string reason;
    std::string check;  ///< 哪一項健康檢查（vr_compat_health.h 的 check 名稱）
    std::string server_version;
    int64_t time = 0;  ///< 最近一次（unix 秒）
    uint32_t count = 0;
    /// §VR-DXVK：記下時隨附的 DXVK 識別（vr\dxvk\SOURCE.txt 的版本，例：3.1.1-viple1）；只有 d3d11_share 帶。換了 DXVK 就不算（dxvk_stale）
    std::string dxvk;
  };

  /// 開場前的 OpenVR 介面掃描結果（vr_compat_health.h 的 compare_ifaces），以 (buildid, server 版號) 為準
  struct scan_t {
    std::string buildid;
    std::string server_version;  ///< 隨附的 OpenComposite／xrizer 跟著 server 版號走
    std::string verdict;  ///< ok｜unsupported｜unknown｜not_openvr；空＝沒掃過
    std::string detail;
    int64_t time = 0;
  };

  struct game_record_t {
    std::string name;  ///< 給網頁看（可空）
    std::string buildid;  ///< 下面的結果屬於哪一個 build；空＝不知道（移轉來的、或讀不到 appmanifest）
    std::string prev_buildid;  ///< 上一次因為換 build 而清掉的結果是哪一個 build
    std::optional<step_e> last_ok;
    std::string last_ok_version;
    int64_t last_ok_time = 0;
    std::map<step_e, step_result_t> failed;
    scan_t scan;
    /// 這個 build 用兩張卡成功過（last_ok 只留一步、而且失敗就清掉，答不出「有沒有成功過」）：遊戲自己提早結束時用它判斷
    bool dual_ok_once = false;
    /// 這個 build 走我們的 runtime 成功過（一張或兩張卡）：遊戲偶發的開場閃退不該讓它從此退下一階，見 startup_flake()
    bool runtime_ok_once = false;
    /// §VR-DUAL-AUTO：「自動」每種方式在這台主機量到的彙總紀錄（最近三場）與上次「自動」的選擇。
    /// 指紋（含 buildid）不同時 effective() 當作沒有；換 build 時 adopt_build() 一併清掉（重新量）。
    ::vr::dualgpu::game_records_t dual_records;
  };

  using records_t = std::map<uint32_t, game_record_t>;

  /// 紀錄的 build 跟現在的不同（兩邊都知道才算）
  inline bool new_build(const game_record_t &r, const std::string &current) {
    return !r.buildid.empty() && !current.empty() && r.buildid != current;
  }

  /// 要寫進一個結果之前呼叫：換了 build 就把舊的結果清掉（回 true）；紀錄沒有 build 號就蓋上（不清）
  inline bool adopt_build(game_record_t &r, const std::string &buildid) {
    if (buildid.empty()) {
      return false;
    }
    if (r.buildid.empty()) {
      r.buildid = buildid;
      return false;
    }
    if (r.buildid == buildid) {
      return false;
    }
    r.prev_buildid = r.buildid;
    r.buildid = buildid;
    r.failed.clear();
    r.last_ok.reset();
    r.last_ok_version.clear();
    r.last_ok_time = 0;
    r.dual_ok_once = false;
    r.runtime_ok_once = false;
    r.dual_records.clear();  // §VR-DUAL-AUTO：換了 build，舊 build 的量測不算，從頭量
    return true;
  }

  /// a 是否比 b 更高階（數字越小越好：dual < runtime < steamvr）
  inline bool step_better(step_e a, step_e b) {
    return static_cast<uint8_t>(a) < static_cast<uint8_t>(b);
  }

  inline constexpr std::string_view kCheckEarlyExit = "game_exited_early";

  /// 開發用故障注入造成的失敗：產生原因字串的地方（layer、模擬的 Xid、dual-test.conf 的 fail_open）都帶這一句
  inline bool failure_injected(std::string_view reason) {
    return reason.find("development fault injection") != std::string_view::npos;
  }

  /// §REVIEW-1223：雙卡 AV1 的編碼器開不起來時，產生原因字串的地方帶這一句。這是編碼格式的問題（dual_av1_failure_log_t 會改用
  /// HEVC，冷卻後再試），不是這款遊戲不能分眼；記下去的話，「自動」之後連 HEVC 雙卡都不會用
  inline constexpr std::string_view kDualAv1Only = " (dual-GPU AV1 only)";

  inline bool failure_dual_av1_only(std::string_view reason) {
    return reason.find(kDualAv1Only) != std::string_view::npos;
  }

  /// §DUAL-BFAIL：layer 中途停分眼（DualDegraded）要記成哪一種。DegradeReason 7／8／9（viple_vr_ipc::degrade_reason_second_gpu：
  /// 第二張卡記憶體不足、回錯誤、卡住）是第二張卡自己出錯，和 Xid 同一類（second_gpu），不是「這款遊戲分不了眼」——後者
  /// （Unsupported、記憶體位址不同…）記 dual_degraded，換了 server 版本就再試。DevInjected（5）的原因字串帶
  /// 「development fault injection」，record() 不會寫進紀錄
  inline std::string_view degrade_check(uint32_t degrade_reason) {
    return degrade_reason >= 7 && degrade_reason <= 9 ? std::string_view("second_gpu") : std::string_view("dual_degraded");
  }

  /// 這種紀錄一律不算（讀檔時丟掉，見 vr_compat_store.h 的 parse_store）：
  ///   - shim_reason_legacy：舊判斷把 Steam 背景行程的 OpenComposite 錯誤當成遊戲失敗（§VR-OC-APPTYPE）；
  ///   - dual_slower、dual_not_splitting、dual_overheat：速度、分工比例、溫度不是「分眼有問題」，現在只記 log；
  ///   - legacy：從最早的一卡一眼失敗紀錄移轉來的，不知道是哪個 build、哪一種失敗；
  ///   - 開發用的故障注入（layer 的 DevInjected 與 server 模擬的 Xid，原因裡都有同一句）。
  /// §VR-OC-APPTYPE（12-18）：2.1.29 以前的判斷把 OpenComposite 共用 log 裡「別的行程被拒」當成遊戲放棄，記下的原因停在
  /// "OpenComposite Error" 那一行（標題）。現在記失敗會連下一行的真正原因一起記（中間是 " | "），停在標題的就是舊判斷記的，
  /// 分不出是不是 Steam 背景行程：不算，下一次再試（真的不行會記下帶原因的新紀錄）。
  inline bool shim_reason_legacy(const step_result_t &f) {
    if (f.check != "shim") {
      return false;
    }
    const size_t at = f.reason.find("OpenComposite Error");
    return at != std::string::npos && f.reason.find(" | ", at) == std::string::npos;
  }

  inline bool failure_ignored(const step_result_t &f) {
    return f.check == "dual_slower" || f.check == "dual_not_splitting" || f.check == "dual_overheat" || f.check == "legacy" ||
           failure_injected(f.reason) || shim_reason_legacy(f);
  }

  /// 只會在開場階段記下的失敗：遊戲閃退、等不到遊戲接上、轉換層放棄（跑起來之後就不再看轉換層的 log）
  inline bool startup_flake_check(std::string_view check) {
    return check == "game_exited" || check == "hello_timeout" || check == "shim";
  }

  /// 遊戲還沒接上 runtime 就結束／等不到，或轉換層自己放棄（2026-12-30 Premium Bowling：跑過很多場，一次 Abort 就從此改單卡）：這個 build 在這一步成功過的話，多半是遊戲自己偶發的開場閃退（2026-12-20 GRIP 實機：
  /// 成功過很多場，一次閃退就從此退下一階）。連續兩次才算；成功一次 note_ok() 會清掉這筆、次數重來。f 記在 s 這一步
  inline bool startup_flake(const game_record_t &r, step_e s, const step_result_t &f) {
    const bool ok_once = s == step_e::dual ? r.dual_ok_once : s == step_e::runtime && (r.runtime_ok_once || r.dual_ok_once);
    return ok_once && f.count < 2 && startup_flake_check(f.check);
  }

  /// 失敗紀錄 f（記在 dual 或 runtime）擋不擋「自動」的一卡一眼
  inline bool blocks_auto_dual(const game_record_t &r, const step_result_t &f, const std::string &server_version) {
    if (f.check == kCheckEarlyExit) {
      // 遊戲自己提早結束，分不出是分眼的問題還是使用者自己退出：連續兩次、而且從來沒有用兩張卡成功過才算
      return f.count >= 2 && !r.dual_ok_once;
    }
    if (f.check == "dual_degraded") {
      // 能不能分眼取決於隨 server 附的 layer：換了版本就再試一次，同一版不重試
      return server_version.empty() || f.server_version.empty() || f.server_version == server_version;
    }
    return true;
  }

  inline void note_failure(game_record_t &r, step_e s, const std::string &buildid, const std::string &reason, const std::string &check,
                           const std::string &server_version, int64_t now) {
    adopt_build(r, buildid);
    const auto prev = r.failed.find(s);
    // 遊戲自己提早結束分不出原因（使用者自己退出也算）：不蓋掉這一步已經記著的、說得出原因的失敗。
    // 那一筆現在要還擋得住「自動」才留著：已經失效的（舊 server 版本的 dual_degraded）留著的話，提早結束永遠記不進去、
    // 次數也不累計，「自動」就每一場都再試一次、每一場都開不起來
    const bool keep_prev = check == kCheckEarlyExit && prev != r.failed.end() && prev->second.check != kCheckEarlyExit && !failure_ignored(prev->second) &&
                           (s != step_e::dual || blocks_auto_dual(r, prev->second, server_version));
    if (!keep_prev) {
      step_result_t &f = r.failed[s];
      // count＝同一種失敗連續幾次（換一種就從頭算）：「連續兩次提早結束」靠它
      f.count = f.check == check ? f.count + 1 : 1;
      f.reason = reason;
      f.check = check;
      f.server_version = server_version;
      f.time = now;
    }
    // dual 建在 runtime 之上：runtime 失敗過時，原本記為 dual 的 last_ok 一併清掉
    if (r.last_ok == s || (s == step_e::runtime && r.last_ok == step_e::dual)) {
      r.last_ok.reset();
      r.last_ok_version.clear();
      r.last_ok_time = 0;
    }
  }

  inline void note_ok(game_record_t &r, step_e s, const std::string &buildid, const std::string &server_version, int64_t now) {
    adopt_build(r, buildid);
    r.failed.erase(s);
    if (s == step_e::dual) {
      // dual 建在 runtime 之上：分眼成功＝runtime 也起得來，記在 runtime 的開場失敗次數重來
      if (const auto it = r.failed.find(step_e::runtime); it != r.failed.end() && startup_flake_check(it->second.check)) {
        r.failed.erase(it);
      }
      r.dual_ok_once = true;
    }
    if (s != step_e::steamvr) {
      r.runtime_ok_once = true;
    }
    // 保留同一 build 已知可用的較高階步驟，除非那一步之後失敗過
    if (r.last_ok && step_better(*r.last_ok, s) && r.failed.find(*r.last_ok) == r.failed.end()) {
      return;
    }
    r.last_ok = s;
    r.last_ok_version = server_version;
    r.last_ok_time = now;
  }

  // ── 這一場從哪一步開始 ─────────────────────────────────────────────────

  struct ladder_ctx_t {
    const game_record_t *record = nullptr;  ///< 沒有紀錄＝nullptr
    std::string buildid;  ///< 現在的 build（不知道＝空：照紀錄原樣）
    std::string server_version;  ///< 掃描結果要同一個 server 版號才算（隨附的轉換層跟著版號）
    bool client_on = false;  ///< client 選「啟用」（只影響 dual 這一步）
    std::string dxvk;  ///< §VR-DXVK：現在隨附的 DXVK 識別（空＝不知道：照紀錄原樣）
  };

  /// §VR-DXVK：這筆 d3d11_share 是舊的 DXVK 記的（換了 DXVK 就再試一次，例：補過共用貼圖的版本）。
  /// 現在的不知道時照紀錄原樣；紀錄沒有帶識別（還沒有這個欄位時記的）而現在知道＝當成換過
  inline bool dxvk_stale(const step_result_t &f, const std::string &current) {
    return f.check == "d3d11_share" && !current.empty() && f.dxvk != current;
  }

  /// 「啟用」也擋的失敗：遊戲根本跑不起來、同一次啟動又退不回單卡（route_compat_failure 不重開的那幾種）。
  /// 不擋的話每一場都開不起來；Windows 靠這筆紀錄改走 SteamVR。game_exited_early（接上之後才結束）不在裡面
  inline bool blocks_client_on(std::string_view check) {
    return check == "shim" || check == "shim_scan" || check == "hello_timeout" || check == "game_exited";
  }

  enum class blocked_by_e : uint8_t {
    none,
    failure,  ///< 這個 build 先前失敗過
    interfaces,  ///< 轉換層沒有遊戲要的介面（開場前的掃描）：這款遊戲不支援
  };

  /// 這一步被紀錄擋下（*why 放原因、*by 放種類）。換了 build 一律不擋（再試一次）。純函式；「啟用／自動」在 ctx.client_on
  inline bool step_blocked(const ladder_ctx_t &ctx, step_e s, std::string *why, blocked_by_e *by = nullptr) {
    auto say = [&](std::string w, blocked_by_e b = blocked_by_e::failure) {
      if (why) {
        *why = std::move(w);
      }
      if (by) {
        *by = b;
      }
      return true;
    };
    if (by) {
      *by = blocked_by_e::none;
    }
    if (!ctx.record) {
      return false;
    }
    const game_record_t &r = *ctx.record;
    if (new_build(r, ctx.buildid)) {
      return false;
    }
    const std::string build = r.buildid.empty() ? std::string("unknown build") : "build " + r.buildid;
    auto reason_of = [](const step_result_t &f) {
      return f.reason.empty() ? std::string("no reason recorded") : f.reason;
    };
    // 這一步與「dual 連帶 runtime」兩個分支都經過這裡：換了 DXVK 的 d3d11_share 兩邊都不擋
    auto blocks = [&](const step_result_t &f, step_e recorded_on) {
      if (failure_ignored(f) || dxvk_stale(f, ctx.dxvk) || startup_flake(r, recorded_on, f)) {
        return false;
      }
      if (s != step_e::dual) {
        return true;
      }
      if (ctx.client_on) {
        // 版本要剛好是記下它的那一版：更新 server（連同 runtime、轉換層、layer）之後自動再試一次
        return blocks_client_on(f.check) && f.server_version == ctx.server_version;
      }
      return blocks_auto_dual(r, f, ctx.server_version);
    };
    if (const auto it = r.failed.find(s); it != r.failed.end() && blocks(it->second, s)) {
      return say(std::string(step_name(s)) + " failed before on " + build + ": " + reason_of(it->second));
    }
    if (s == step_e::dual) {
      // 一卡一眼跑在同一套 runtime／轉換層上：單卡的 runtime 都不行，分眼也不會行
      if (const auto it = r.failed.find(step_e::runtime); it != r.failed.end() && blocks(it->second, step_e::runtime)) {
        return say("the runtime path it builds on failed before on " + build + ": " + reason_of(it->second));
      }
    }
    if (s != step_e::steamvr && r.scan.verdict == "unsupported" && !ctx.server_version.empty() && r.scan.server_version == ctx.server_version) {
      const std::string &cur = ctx.buildid.empty() ? r.buildid : ctx.buildid;
      if (!cur.empty() && r.scan.buildid == cur) {
        return say("the game uses OpenVR interfaces the shipped translation layer lacks (" + r.scan.detail + ")", blocked_by_e::interfaces);
      }
    }
    return false;
  }

  struct avail_t {
    bool ok = false;
    std::string why;  ///< 不可用的原因（log 用）
  };

  using avail_list_t = std::array<avail_t, kSteps>;

  struct choice_t {
    bool any = false;  ///< 有可用的步驟（沒有＝呼叫端照原本的流程，例：不是 PCVR）
    step_e step = step_e::steamvr;
    bool floor_forced = false;  ///< 每一步都被紀錄擋下，照樣用最底那一步
    bool retry_new_build = false;  ///< 換了 build：被舊紀錄擋的步驟這一次再試
    std::string reason;
    std::string skipped;  ///< 跳過的步驟與原因（log 用）
  };

  /// 從最好的可用步驟往下找第一個沒被紀錄擋下的；都被擋就用最底（最後一個可用的）那一步
  inline choice_t choose(const avail_list_t &avail, const ladder_ctx_t &ctx) {
    choice_t c;
    int floor = -1;
    for (int i = 0; i < kSteps; ++i) {
      if (avail[i].ok) {
        floor = i;
      }
    }
    if (floor < 0) {
      c.reason = "no step is available";
      return c;
    }
    c.any = true;
    c.retry_new_build = ctx.record && new_build(*ctx.record, ctx.buildid);
    auto add_skip = [&](step_e s, const std::string &why) {
      c.skipped += c.skipped.empty() ? "" : "; ";
      c.skipped += std::string(step_name(s)) + ": " + why;
    };
    for (int i = 0; i < kSteps; ++i) {
      const step_e s = static_cast<step_e>(i);
      if (!avail[i].ok) {
        add_skip(s, avail[i].why.empty() ? std::string("not available") : avail[i].why);
        continue;
      }
      std::string why;
      if (step_blocked(ctx, s, &why)) {
        add_skip(s, why);
        continue;
      }
      c.step = s;
      c.reason = c.retry_new_build ? "new build " + ctx.buildid + " (was " + ctx.record->buildid + "): trying the best step again" :
                                     std::string("best available step");
      return c;
    }
    c.step = static_cast<step_e>(floor);
    c.floor_forced = true;
    c.reason = "every available step failed before; using the last one anyway";
    return c;
  }

}  // namespace vr::compat
