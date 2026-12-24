/**
 * @file src/vr/vr_scan_plan.h
 * @brief §VR-SCAN-BACKGROUND：開場介面掃描要做哪一種——沿用上次結果、背景掃描、先掃完再開。
 *
 * 純函式，不依賴平台、Qt、SDL 或網路。
 *   - reuse：同一個 build 且同一個 server 版號的掃描結果可以沿用；
 *   - background：這款遊戲以前掃過、結果不是 unsupported，但 build 或 server 版號已經換了：
 *     先照常開遊戲，掃描丟到背景，掃完只寫回紀錄，不影響已經在跑的這一場；
 *   - before：從沒掃過（或上次就是 unsupported）：維持先掃完再決定，它可能真的開不起來。
 */
#pragma once

#include <cstdint>
#include <string>

namespace vr::scan_plan {

  enum class action_e : std::uint8_t {
    before,
    background,
    reuse,
  };

  struct record_t {
    bool has_record = false;
    std::string scan_verdict;  ///< 空＝沒掃過
    std::string scan_buildid;
    std::string scan_server_version;
  };

  inline action_e choose(const record_t &r, const std::string &buildid, const std::string &server_version) {
    const bool scanned = r.has_record && !r.scan_verdict.empty();
    if (scanned && !buildid.empty() && r.scan_buildid == buildid && r.scan_server_version == server_version) {
      return action_e::reuse;
    }
    if (scanned && r.scan_verdict != "unsupported") {
      return action_e::background;
    }
    return action_e::before;
  }

  inline const char *action_name(action_e a) {
    switch (a) {
      case action_e::before:
        return "before";
      case action_e::background:
        return "background";
      case action_e::reuse:
        return "reuse";
    }
    return "?";
  }

}  // namespace vr::scan_plan
