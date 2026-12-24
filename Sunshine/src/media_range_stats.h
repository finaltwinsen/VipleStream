/**
 * @file src/media_range_stats.h
 * @brief §MEDIA-RANGE-TIMING：主機分享影片每一段 Range 讀檔／送出／段間間隔的純統計與單行格式。
 *
 * 純邏輯、不依賴 Boost／平台 API，單元測試見 tests/unit/test_media_range_stats.cpp。
 * 只放時間、位元組與計數；檔名、路徑與位址都不進來，也不輸出。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace media_range_stats {

  /// 每個檔案播放每 60 秒（或結束時）彙整一次。
  constexpr std::int64_t k_window_ms = 60000;

  struct segment_t {
    std::int64_t req_ms = 0;        ///< Range 要求到達（media_file handler 進入）的時間
    std::int64_t open_ms = 0;       ///< open_file 耗時
    std::int64_t read_ms = 0;       ///< read_file 耗時
    std::int64_t send_ms = 0;       ///< 交給 async 送出到送完（或失敗）的耗時
    std::int64_t send_done_ms = 0;  ///< 送出完成（或失敗）的時間
    std::uint64_t bytes = 0;        ///< 這一段回應的資料位元組數（不含標頭）
    bool ok = true;                 ///< 送出沒有錯誤
  };

  struct summary_t {
    std::uint64_t segments = 0;
    std::uint64_t bytes = 0;
    std::int64_t span_ms = 0;
    double open_avg_ms = 0.0;
    std::int64_t open_max_ms = 0;
    double read_avg_ms = 0.0;
    std::int64_t read_max_ms = 0;
    double send_avg_ms = 0.0;
    std::int64_t send_max_ms = 0;
    double gap_avg_ms = 0.0;
    std::int64_t gap_max_ms = 0;
    std::uint64_t gaps = 0;     ///< 有量到的相鄰段間隔數（第一個有上一段才計）
    std::uint64_t overlap = 0;  ///< 下一段要求比上一段送完還早到（重疊／預先開好連線）
    std::uint64_t errors = 0;   ///< 送出失敗的段數
  };

  /// 彙整一個視窗的已完成段。window 可以任意順序完成，依 req_ms 排成播放順序；
  /// prev 是上一個視窗最後（req_ms 最大）的一段，用來算跨視窗的間隔。
  inline summary_t summarize(std::vector<segment_t> window, const std::optional<segment_t> &prev) {
    summary_t s;
    if (window.empty()) {
      return s;
    }
    std::stable_sort(window.begin(), window.end(), [](const segment_t &a, const segment_t &b) {
      if (a.req_ms != b.req_ms) {
        return a.req_ms < b.req_ms;
      }
      return a.send_done_ms < b.send_done_ms;
    });

    std::int64_t open_sum = 0, read_sum = 0, send_sum = 0, gap_sum = 0;
    std::int64_t first_req = window.front().req_ms;
    std::int64_t last_done = window.front().send_done_ms;
    std::optional<segment_t> previous = prev;

    for (const auto &seg : window) {
      ++s.segments;
      s.bytes += seg.bytes;
      open_sum += seg.open_ms;
      read_sum += seg.read_ms;
      send_sum += seg.send_ms;
      s.open_max_ms = std::max(s.open_max_ms, seg.open_ms);
      s.read_max_ms = std::max(s.read_max_ms, seg.read_ms);
      s.send_max_ms = std::max(s.send_max_ms, seg.send_ms);
      if (!seg.ok) {
        ++s.errors;
      }
      first_req = std::min(first_req, seg.req_ms);
      last_done = std::max(last_done, seg.send_done_ms);
      if (previous) {
        ++s.gaps;
        if (seg.req_ms < previous->send_done_ms) {
          ++s.overlap;
        } else {
          const std::int64_t gap = seg.req_ms - previous->send_done_ms;
          gap_sum += gap;
          s.gap_max_ms = std::max(s.gap_max_ms, gap);
        }
      }
      previous = seg;
    }

    s.span_ms = std::max<std::int64_t>(0, last_done - first_req);
    const double n = static_cast<double>(s.segments);
    s.open_avg_ms = static_cast<double>(open_sum) / n;
    s.read_avg_ms = static_cast<double>(read_sum) / n;
    s.send_avg_ms = static_cast<double>(send_sum) / n;
    if (s.gaps > s.overlap) {  // 重疊的沒有等待，不進平均
      s.gap_avg_ms = static_cast<double>(gap_sum) / static_cast<double>(s.gaps - s.overlap);
    }
    return s;
  }

  /// 單行摘要；play 只是這個行程內的流水號，不含檔名、路徑或位址。
  inline std::string format_line(std::uint64_t play_id, const char *reason, const summary_t &s) {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "[VIPLE-MEDIA-RANGE] play=#%llu end=%s segs=%llu bytes=%llu spanMs=%lld "
                  "openMs avg=%.1f max=%lld readMs avg=%.1f max=%lld "
                  "sendMs avg=%.1f max=%lld gapMs avg=%.1f max=%lld "
                  "gaps=%llu overlap=%llu errors=%llu",
                  static_cast<unsigned long long>(play_id), reason ? reason : "?",
                  static_cast<unsigned long long>(s.segments), static_cast<unsigned long long>(s.bytes),
                  static_cast<long long>(s.span_ms),
                  s.open_avg_ms, static_cast<long long>(s.open_max_ms),
                  s.read_avg_ms, static_cast<long long>(s.read_max_ms),
                  s.send_avg_ms, static_cast<long long>(s.send_max_ms),
                  s.gap_avg_ms, static_cast<long long>(s.gap_max_ms),
                  static_cast<unsigned long long>(s.gaps), static_cast<unsigned long long>(s.overlap),
                  static_cast<unsigned long long>(s.errors));
    return buf;
  }

}  // namespace media_range_stats
