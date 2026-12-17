/**
 * @file src/config_retired.h
 * @brief §CFG-RETIRED（2026-12-18）：已經拿掉的設定鍵。
 *
 * 設定檔是使用者的檔案，拿掉一個設定鍵之後，舊的 sunshine.conf 還會留著那一行（網頁只在值和預設不同時才寫，
 * 改過的人一定有）。原本這種鍵落到「Unrecognized configurable option」，每次啟動都印一行 warning，
 * 看起來像設定寫錯；實際上它只是沒有作用了。
 *
 * 這裡列出退役的鍵：啟動時從解析結果拿掉、印一行 info 說明已不再使用（看 log 就知道為什麼沒效果），
 * 網頁讀設定（/api/config GET）時不回、存設定（POST）時不寫，所以使用者在網頁存一次設定，舊的那一行就清掉了。
 * 只依賴標準函式庫，單元測試在 tests/unit/test_config_retired.cpp。
 */
#pragma once

// standard includes
#include <string>
#include <string_view>
#include <vector>

namespace config::retired {

  struct key_t {
    std::string_view name;
    std::string_view since;  ///< 從哪一版開始沒有作用
    std::string_view why;  ///< 給看 log 的人：為什麼拿掉、現在由什麼決定
  };

  /// §DUAL-RULES（2.1.28）：雙顯卡不再有遊戲名單與速度判斷，這三個鍵一起退役
  inline constexpr key_t kKeys[] = {
    {"vr_dual_gpu_try_unlisted", "2.1.28", "dual-GPU VR no longer uses a game list; the headset's dual-GPU setting decides"},
    {"vr_compat_record_baseline", "2.1.28", "dual-GPU VR no longer compares against a one-GPU frame rate"},
    {"vr_compat_perf_fallback", "2.1.28", "dual-GPU VR no longer switches to one GPU because of speed, split or temperature"},
  };

  /// 是退役的鍵就回它的說明；不是回 nullptr。鍵名照設定檔的寫法比對（設定檔的鍵分大小寫）
  inline const key_t *find(std::string_view name) {
    for (const key_t &k : kKeys) {
      if (k.name == name) {
        return &k;
      }
    }
    return nullptr;
  }

  /// 給 log 的一行（info）
  inline std::string describe(const key_t &k) {
    std::string s = "[VIPLE-CFG-RETIRED] config: option [";
    s += k.name;
    s += "] is no longer used since ";
    s += k.since;
    s += " (";
    s += k.why;
    s += "); ignoring it. Saving the settings in the web UI removes it from the config file";
    return s;
  }

  /// 從解析結果拿掉所有退役的鍵，回傳每個鍵一行說明（照 kKeys 的順序，同一個鍵只有一行）。
  /// Map 是 std::unordered_map<std::string, std::string> 這類有 find／erase 的容器
  template<class Map>
  std::vector<std::string> take(Map &vars) {
    std::vector<std::string> lines;
    for (const key_t &k : kKeys) {
      const auto it = vars.find(std::string(k.name));
      if (it == vars.end()) {
        continue;
      }
      vars.erase(it);
      lines.push_back(describe(k));
    }
    return lines;
  }

}  // namespace config::retired
