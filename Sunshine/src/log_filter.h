/**
 * @file src/log_filter.h
 * @brief §REVIEW-1224 P12-3：從 log 檔挑出 Fatal 的紀錄（/api/logs?level=fatal）。
 *
 * 只依賴標準函式庫，單元測試直接 include（tests/unit/test_log_filter.cpp）。
 */
#pragma once

#include <istream>
#include <string>
#include <string_view>

namespace log_filter {

  /// 一筆紀錄的開頭是「[2026-12-24 01:02:03.456]: 」（logging.cpp 的 formatter），等級從這個位置開始
  constexpr std::size_t k_level_pos = 27;

  inline bool starts_record(std::string_view line) {
    return line.size() >= k_level_pos && line[0] == '[' && line[5] == '-' && line[8] == '-' && line[11] == ' ' && line[20] == '.' &&
           line.substr(24, 3) == "]: ";
  }

  /**
   * @brief 逐行讀，只留 Fatal 的紀錄（一筆可能不只一行，後面沒有時間戳的行也算它的），CRLF 併成 LF。
   * @param max_bytes 收到這麼多就停：開頭那幾筆是啟動失敗的原因，後面的看疑難排解頁
   */
  inline std::string fatal_records(std::istream &in, std::size_t max_bytes) {
    constexpr std::string_view k_fatal = "Fatal: ";
    std::string out;
    bool keep = false;
    for (std::string line; out.size() < max_bytes && std::getline(in, line);) {
      if (starts_record(line)) {
        keep = std::string_view(line).substr(k_level_pos, k_fatal.size()) == k_fatal;
      }
      if (keep) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        out += line;
        out += '\n';
      }
    }
    if (out.size() > max_bytes) {
      out.resize(max_bytes);
    }
    return out;
  }

}  // namespace log_filter
