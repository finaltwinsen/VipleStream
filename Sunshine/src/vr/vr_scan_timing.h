/**
 * @file src/vr/vr_scan_timing.h
 * @brief §VR-SCAN-TIMING：遊玩 VR 遊戲的 /launch 場次，介面掃描（與接上 runtime）的時間線。
 *
 * 純邏輯、不依賴 Boost／平台 API，單元測試見 tests/unit/test_vr_scan_timing.cpp。
 * 所有時間都是相對於場次起點的毫秒差（場次起點＝編排器開始處理這一次 /launch）。
 * 只記時間與計數，不記遊戲名稱、路徑或使用者資料。
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace vr::scan_timing {

  enum class when_e : std::uint8_t {
    none = 0,
    before,      ///< 在編排執行緒上先掃完才繼續（從沒掃過、或上次是 unsupported 的遊戲；沿用的結果也算這裡）
    background,  ///< 背景掃描（以前掃過且不是 unsupported，只是換了 build／server 版號；掃完可能晚於接上 runtime）
  };

  struct record_t {
    std::uint32_t appid = 0;
    bool active = false;
    bool emitted = false;
    std::int64_t anchor_ms = 0;

    when_e when = when_e::none;
    int scans = 0;       ///< 已結束的掃描步驟次數
    int hits = 0;
    int misses = 0;
    int open_scans = 0;  ///< 已開始、尚未結束的掃描步驟
    bool scan_started = false;
    bool scan_ended = false;
    std::int64_t first_start_ms = 0;   ///< 第一次掃描開始（相對場次起點）
    std::int64_t last_end_ms = 0;      ///< 最近一次掃描結束（相對場次起點）
    std::int64_t open_start_ms = 0;    ///< 目前進行中的掃描開始時間（相對場次起點）
    std::int64_t scan_ms = 0;          ///< 所有已結束掃描步驟的耗時合計（快取命中通常接近 0）
    bool attached = false;
    std::int64_t attach_ms = 0;        ///< 接上 runtime（ACTIVE）的時間（相對場次起點）
  };

  inline void begin(record_t &r, std::uint32_t appid, std::int64_t now_ms) {
    r = record_t {};
    r.appid = appid;
    r.active = true;
    r.anchor_ms = now_ms;
  }

  inline const char *when_name(when_e w) {
    switch (w) {
      case when_e::before:
        return "before";
      case when_e::background:
        return "background";
      case when_e::none:
      default:
        return "none";
    }
  }

  inline const char *cache_name(const record_t &r) {
    if (r.misses > 0) {
      return "miss";
    }
    if (r.hits > 0) {
      return "hit";
    }
    return "none";
  }

  /// 開始一次介面掃描步驟（cache 命中與實際掃描都算一次）。
  inline void note_scan_start(record_t &r, std::int64_t now_ms, when_e when) {
    if (!r.active) {
      return;
    }
    const std::int64_t off = now_ms - r.anchor_ms;
    if (!r.scan_started) {
      r.scan_started = true;
      r.first_start_ms = off;
    }
    r.scan_ended = false;
    r.open_scans++;
    r.open_start_ms = off;
    if (when == when_e::background || r.when == when_e::none) {
      r.when = when;
    }
  }

  /// 結束一次介面掃描步驟。cache_hit＝沿用同 build、同 server 版號的紀錄，沒有讀遊戲檔案。
  inline void note_scan_end(record_t &r, std::int64_t now_ms, bool cache_hit) {
    if (!r.active || r.open_scans <= 0) {
      return;
    }
    const std::int64_t off = now_ms - r.anchor_ms;
    r.open_scans--;
    r.scan_ended = r.open_scans == 0;
    r.last_end_ms = off;
    if (off >= r.open_start_ms) {
      r.scan_ms += off - r.open_start_ms;
    }
    ++r.scans;
    if (cache_hit) {
      ++r.hits;
    } else {
      ++r.misses;
    }
  }

  /// 記錄接上 runtime（第一次 ACTIVE；重連不覆寫）。
  inline void note_attached(record_t &r, std::int64_t now_ms) {
    if (!r.active || r.attached) {
      return;
    }
    r.attached = true;
    r.attach_ms = now_ms - r.anchor_ms;
  }

  /// 接上 runtime 後，掃描也已結束（或根本沒有掃描）就可以印出場次摘要；背景掃描晚於接上時等掃完再印。
  inline bool ready(const record_t &r) {
    return r.active && !r.emitted && r.attached && (r.open_scans == 0) && (!r.scan_started || r.scan_ended);
  }

  inline std::string format_line(const record_t &r) {
    std::string out = "[VIPLE-VR-SCAN] appid=" + std::to_string(r.appid);
    out += " when=";
    out += when_name(r.when);
    out += " cache=";
    out += cache_name(r);
    out += " scans=" + std::to_string(r.scans);
    out += " hits=" + std::to_string(r.hits);
    out += " misses=" + std::to_string(r.misses);
    const std::string na = "n/a";
    out += " startMs=" + (r.scan_started ? std::to_string(r.first_start_ms) : na);
    out += " endMs=" + (r.scan_started ? std::to_string(r.last_end_ms) : na);
    out += " scanMs=" + std::to_string(r.scan_ms);
    out += " attachMs=" + (r.attached ? std::to_string(r.attach_ms) : na);
    out += " scanToAttachMs=" + (r.attached && r.scan_started && r.scan_ended ? std::to_string(r.attach_ms - r.last_end_ms) : na);
    return out;
  }

  /// 一場只取一次：還沒準備好時（接上前、背景掃描未完）回 nullopt；force＝場次結束時補印。
  inline std::optional<std::string> take_line(record_t &r, bool force) {
    if (!r.active || r.emitted) {
      return std::nullopt;
    }
    if (!force && !ready(r)) {
      return std::nullopt;
    }
    r.emitted = true;
    return format_line(r);
  }

}  // namespace vr::scan_timing
