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
 */
#pragma once

// standard includes
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "src/platform/windows/vdf_parser.h"  // header-only、平台無關（Linux 的 Steam 掃描也用它）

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
    if (check == "shim" || check == "shim_scan" || check == "hello_timeout") {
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
  };

  /// 開場前的 OpenVR 介面掃描結果（vr_compat_health.h 的 compare_ifaces），以 (buildid, server 版號) 為準
  struct scan_t {
    std::string buildid;
    std::string server_version;  ///< 隨附的 OpenComposite／xrizer 跟著 server 版號走
    std::string verdict;  ///< ok｜unsupported｜unknown｜not_openvr；空＝沒掃過
    std::string detail;
    int64_t time = 0;
  };

  inline constexpr std::size_t kMaxBaselineSamples = 3;

  /// §VR-COMPAT：單卡基準平均幀率取樣（近期最多 3 筆取最大值）
  struct fps_sample_t {
    double fps = 0.0;
    double target_fps = 0.0;  ///< 該場協商的顯示更新率／目標幀率（Hz；0＝未知）
    int64_t time = 0;  ///< unix 秒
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
    // §VR-COMPAT（dual_slower）：同一 build 的單卡基準幀率（供雙卡比較是否真的較快）
    double single_fps = 0.0;  ///< 近期最多 kMaxBaselineSamples 筆的最大平均幀率（<= 0＝尚無基準）
    int64_t single_fps_time = 0;  ///< 對應基準的紀錄時間（unix 秒）
    double single_target_fps = 0.0;  ///< 該基準場次協商的更新率（Hz；0＝未知）
    std::string single_source;  ///< "runtime" 或 "steamvr"（優先採用 runtime）
    std::vector<fps_sample_t> single_samples;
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
    r.single_fps = 0.0;
    r.single_fps_time = 0;
    r.single_target_fps = 0.0;
    r.single_source.clear();
    r.single_samples.clear();
    return true;
  }

  /// a 是否比 b 更高階（數字越小越好：dual < runtime < steamvr）
  inline bool step_better(step_e a, step_e b) {
    return static_cast<uint8_t>(a) < static_cast<uint8_t>(b);
  }

  inline void note_failure(game_record_t &r, step_e s, const std::string &buildid, const std::string &reason, const std::string &check,
                           const std::string &server_version, int64_t now) {
    adopt_build(r, buildid);
    step_result_t &f = r.failed[s];
    f.reason = reason;
    f.check = check;
    f.server_version = server_version;
    f.time = now;
    f.count = f.count + 1;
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
    // 保留同一 build 已知可用的較高階步驟，除非那一步之後失敗過
    if (r.last_ok && step_better(*r.last_ok, s) && r.failed.find(*r.last_ok) == r.failed.end()) {
      return;
    }
    r.last_ok = s;
    r.last_ok_version = server_version;
    r.last_ok_time = now;
  }

  /// 這個 build 是否有有效的單卡基準平均幀率
  inline bool has_single_baseline(const game_record_t &r, const std::string &buildid) {
    return !new_build(r, buildid) && std::isfinite(r.single_fps) && r.single_fps > 0.0;
  }

  /// §VR-COMPAT：記一筆單卡平均幀率基準（依 buildid 保存；保留近期最多 3 筆的最大值）。
  /// source 為 "runtime" 或 "steamvr"；已有 runtime 基準時不接受 steamvr 覆寫，runtime 來時則取代先前的 steamvr 基準。
  inline void note_single_baseline(game_record_t &r, const std::string &buildid, double fps, double target_fps, const std::string &source, int64_t now) {
    if (!std::isfinite(fps) || fps <= 0.0) {
      return;
    }
    if (source != "runtime" && source != "steamvr") {
      return;
    }
    adopt_build(r, buildid);
    if (r.single_source == "runtime" && source != "runtime") {
      return;
    }
    // §REVIEW-1215 R026：只有舊格式（原來源為空）或同來源缺少樣本時才回填舊 single_fps，
    // 來源由 steamvr 換成 runtime 時不可把舊來源的數值貼上新的來源標籤
    const bool source_changed = !r.single_source.empty() && r.single_source != source;
    if (r.single_source != source) {
      r.single_samples.clear();
      r.single_source = source;
    }
    if (!source_changed && r.single_samples.empty() && std::isfinite(r.single_fps) && r.single_fps > 0.0) {
      r.single_samples.push_back({r.single_fps, r.single_target_fps, r.single_fps_time});
    }
    const double clean_target = (std::isfinite(target_fps) && target_fps > 0.0) ? target_fps : 0.0;
    r.single_samples.push_back({fps, clean_target, now});
    while (r.single_samples.size() > kMaxBaselineSamples) {
      r.single_samples.erase(r.single_samples.begin());
    }
    auto best = r.single_samples.begin();
    for (auto it = r.single_samples.begin(); it != r.single_samples.end(); ++it) {
      if (it->fps >= best->fps) {
        best = it;
      }
    }
    r.single_fps = best->fps;
    r.single_target_fps = best->target_fps;
    r.single_fps_time = best->time;
  }

  // ── 這一場從哪一步開始 ─────────────────────────────────────────────────

  inline bool is_perf_check(std::string_view check) {
    return check == "dual_slower" || check == "dual_not_splitting";
  }

  /// §VR-COMPAT（2026-12-10）：vr_compat_perf_fallback＝auto（預設）｜enabled｜disabled
  enum class perf_fallback_mode_e : uint8_t {
    automatic,  ///< 照 client 模式（auto 開、on 關）
    enabled,
    disabled,
  };

  inline bool resolve_perf_fallback(perf_fallback_mode_e mode, bool client_on) {
    switch (mode) {
      case perf_fallback_mode_e::enabled:
        return true;
      case perf_fallback_mode_e::disabled:
        return false;
      case perf_fallback_mode_e::automatic:
        return !client_on;
    }
    return !client_on;
  }

  struct ladder_ctx_t {
    const game_record_t *record = nullptr;  ///< 沒有紀錄＝nullptr
    std::string buildid;  ///< 現在的 build（不知道＝空：照紀錄原樣）
    std::string server_version;  ///< 掃描結果要同一個 server 版號才算（隨附的轉換層跟著版號）
    bool perf_fallback = false;  ///< false＝不讓先前記下的 dual_slower／dual_not_splitting 擋掉 dual
  };

  /// 一卡一眼的失敗是「layer 不認得這個引擎」（原生 Vulkan 的遊戲，layer 回報 engine not supported）、而且是別的 server 版本記下的：
  /// 能不能分眼取決於隨 server 附的 layer，換了版本就再試一次；同一版不重試（每次都會再失敗一次）
  inline bool engine_failure_outdated(const step_result_t &f, const std::string &server_version) {
    return f.check == "dual_degraded" && f.reason.find("engine not supported") != std::string::npos && !server_version.empty() &&
           !f.server_version.empty() && f.server_version != server_version;
  }

  /// 這一步被紀錄擋下（*why 放原因）。換了 build 一律不擋（再試一次）
  inline bool step_blocked(const ladder_ctx_t &ctx, step_e s, std::string *why) {
    auto say = [&](std::string w) {
      if (why) {
        *why = std::move(w);
      }
      return true;
    };
    if (!ctx.record) {
      return false;
    }
    const game_record_t &r = *ctx.record;
    if (new_build(r, ctx.buildid)) {
      return false;
    }
    const std::string build = r.buildid.empty() ? std::string("unknown build") : "build " + r.buildid;
    if (const auto it = r.failed.find(s); it != r.failed.end()) {
      if (s == step_e::dual && !ctx.perf_fallback && is_perf_check(it->second.check)) {
        // 開發期間關閉效能退回時，先前記下的 dual_slower／dual_not_splitting 不擋 dual，讓雙顯卡可持續測試與最佳化
      } else if (s == step_e::dual && engine_failure_outdated(it->second, ctx.server_version)) {
        // 換了 server 版本（layer 也跟著換）：再試一次
      } else {
        return say(std::string(step_name(s)) + " failed before on " + build + ": " + (it->second.reason.empty() ? std::string("no reason recorded") : it->second.reason));
      }
    }
    if (s == step_e::dual) {
      // 一卡一眼跑在同一套 runtime／轉換層上：單卡的 runtime 都不行，分眼也不會行
      if (const auto it = r.failed.find(step_e::runtime); it != r.failed.end()) {
        return say("the runtime path it builds on failed before on " + build + ": " + (it->second.reason.empty() ? std::string("no reason recorded") : it->second.reason));
      }
    }
    if (s != step_e::steamvr && r.scan.verdict == "unsupported" && !ctx.server_version.empty() && r.scan.server_version == ctx.server_version) {
      const std::string &cur = ctx.buildid.empty() ? r.buildid : ctx.buildid;
      if (!cur.empty() && r.scan.buildid == cur) {
        return say("the game uses OpenVR interfaces the shipped translation layer lacks (" + r.scan.detail + ")");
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
