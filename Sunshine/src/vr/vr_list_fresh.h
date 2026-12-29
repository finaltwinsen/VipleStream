/**
 * @file src/vr/vr_list_fresh.h
 * @brief §VR-LIST-FRESH：app 清單裡來自 Steam 的部分（裝了哪些遊戲、哪些是 VR）要不要重建。
 *
 * 背景（2026-12-01 實測）：app 清單只在 server 啟動時建一次。Steam 只在 SteamVR 啟動時重寫
 * `steamapps.vrmanifest`，所以 server 啟動之後才裝好的 VR 遊戲不在那份檔案裡，清單把它當成平面遊戲；
 * 頭盔點它就走平面啟動（`steam://rungameid/<id>`），遊戲自己把 SteamVR 帶起來、找不到我們的頭盔
 * （`VRInitError_Init_HmdNotFoundPresenceFailed`），使用者看到的是進不了遊戲。
 *
 * 做法：
 *   1. 編排器的維護迴圈定期比對「清單建立時看到的 Steam 狀態」與「現在的狀態」，不同就重建清單。
 *   2. 不在 vrmanifest、但商店分類是 VR Only 的遊戲，先當成 VR 遊戲（VR 啟動走 `steam://rungameid/<id>`，
 *      SteamVR 與我們的頭盔就緒後才開遊戲）。SteamVR 啟動過一次、vrmanifest 補上之後改用官方的 VR 網址。
 *
 * 這個檔只有純函式（不讀檔、不連網），單元測試直接呼叫。讀檔與重建在 process.cpp 的
 * `proc::refresh_steam_if_changed()`。
 */
#pragma once

#include <cctype>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "vr_kind.h"

namespace vr::list_fresh {

  /// SteamVR 本身。清單把它合成「SteamVR Home」，不查商店
  inline constexpr const char *k_steamvr_app_id = "250820";
  /// Steamworks Common Redistributables：遊戲共用的執行元件，有安裝清單檔但不是能玩的東西
  inline constexpr const char *k_steamworks_common_app_id = "228980";

  /// §VR-LIST-FRESH：移除 Steam app 名稱前後的空白（含 ASCII 空白、NBSP U+00A0、全形空白 U+3000 等常見 UTF-8 空白）。
  inline std::string trim_app_name(std::string_view s) {
    auto match_ws = [](const unsigned char *p, std::size_t avail) -> std::size_t {
      if (avail == 0) {
        return 0;
      }
      const unsigned char b0 = p[0];
      if (b0 == ' ' || b0 == '\t' || b0 == '\r' || b0 == '\n' || b0 == '\v' || b0 == '\f') {
        return 1;
      }
      if (avail >= 2 && b0 == 0xC2 && p[1] == 0xA0) {
        return 2;  // U+00A0 NBSP
      }
      if (avail >= 3) {
        const unsigned char b1 = p[1];
        const unsigned char b2 = p[2];
        if (b0 == 0xE1 && b1 == 0x9A && b2 == 0x80) {
          return 3;  // U+1680
        }
        if (b0 == 0xE2 && b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8B) || b2 == 0xA8 || b2 == 0xA9 || b2 == 0xAF)) {
          return 3;  // U+2000..U+200B, U+2028..U+2029, U+202F
        }
        if (b0 == 0xE2 && b1 == 0x81 && b2 == 0x9F) {
          return 3;  // U+205F
        }
        if (b0 == 0xE3 && b1 == 0x80 && b2 == 0x80) {
          return 3;  // U+3000 全形空白
        }
        if (b0 == 0xEF && b1 == 0xBB && b2 == 0xBF) {
          return 3;  // U+FEFF BOM／ZWNBSP
        }
      }
      return 0;
    };
    while (!s.empty()) {
      const std::size_t n = match_ws(reinterpret_cast<const unsigned char *>(s.data()), s.size());
      if (n == 0) {
        break;
      }
      s.remove_prefix(n);
    }
    while (!s.empty()) {
      std::size_t n = 0;
      for (const std::size_t len : {std::size_t {1}, std::size_t {2}, std::size_t {3}}) {
        if (s.size() >= len && match_ws(reinterpret_cast<const unsigned char *>(s.data() + s.size() - len), len) == len) {
          n = len;
          break;
        }
      }
      if (n == 0) {
        break;
      }
      s.remove_suffix(n);
    }
    return std::string(s);
  }

  /// 建清單時看到的 Steam 狀態。兩份相同＝清單不必重建
  struct inputs_t {
    std::map<std::string, std::string> vr_manifest;  ///< appid → "VR"／"openxr"（steamapps.vrmanifest）
    std::set<std::string> installed;  ///< 掃到的 Steam 遊戲
    std::set<std::string> store_vr_only;  ///< 不在 vrmanifest、商店分類是 VR Only 的遊戲
    /// §LOCNAMES：有沒有讀到各語言名稱。開機還沒人登入時讀不到，之後讀到了要重建一次；名稱內容變了不算
    bool has_loc_names = false;

    bool operator==(const inputs_t &) const = default;
  };

  enum class decision_e {
    same,  ///< 沒變
    rebuild,  ///< 重建清單
    unreadable,  ///< 這一次讀不到（見 decide()），維持現在的清單
  };

  /**
   * @brief 現在的狀態跟清單建立時的狀態比。
   *
   * vrmanifest 或遊戲清單「整份變成空的」當成這一次讀不到：Steam 正在重寫檔案、主控台沒有人登入、
   * 遊戲碟暫時離線時都會這樣。照著重建會把所有 VR 遊戲變成平面遊戲（或整個清單清空），等下一次再看。
   * 原本就是空的（沒裝 SteamVR、沒有 VR 遊戲）不算。
   */
  inline decision_e decide(const inputs_t &built, const inputs_t &now) {
    if (built == now) {
      return decision_e::same;
    }
    if (now.vr_manifest.empty() && !built.vr_manifest.empty()) {
      return decision_e::unreadable;
    }
    if (now.installed.empty() && !built.installed.empty()) {
      return decision_e::unreadable;
    }
    return decision_e::rebuild;
  }

  /// 1～10 位數字（跟 vr::storecats::app_id_ok 同一條規則；這裡不引用它，測試才不必連 curl）
  inline bool numeric_app_id(const std::string &appid) {
    if (appid.empty() || appid.size() > 10) {
      return false;
    }
    for (const char c : appid) {
      if (c < '0' || c > '9') {
        return false;
      }
    }
    return true;
  }

  /// §VR-LINUX-STEAM：判斷名稱是否為 Steam 自己的工具（不分大小寫的前綴比對）
  inline bool is_steam_tool_name(std::string_view name) {
    static constexpr const char *kPrefixes[] = {"proton", "steam linux runtime", "steamworks common", "steamvr", "legacy steam runtime"};
    std::string lower;
    lower.reserve(name.size());
    for (const char ch : name) {
      lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    for (const char *p : kPrefixes) {
      if (lower.rfind(p, 0) == 0) {
        return true;
      }
    }
    return false;
  }

  /// §VR-LINUX-STEAM：判斷 Steam app 是否為平台工具（250820 SteamVR、228980 共用元件、或名稱符合工具前綴）
  inline bool is_steam_tool(std::string_view app_id, std::string_view name) {
    if (app_id == k_steamvr_app_id || app_id == k_steamworks_common_app_id) {
      return true;
    }
    return is_steam_tool_name(name);
  }

  /// §VR-LINUX-STEAM：Linux VR 清單的納入證據（純資料）
  struct linux_vr_evidence_t {
    bool steam_tool = false;
    bool in_vrmanifest = false;  ///< 在 steamapps.vrmanifest 裡
    bool in_vr_shortcut = false;  ///< 在 vr_shortcuts 裡
    /// 商店明確有 VR 分類（52/53/54）＝true；商店沒 VR 分類或查不到（not in store／no categories）＝false；還沒查到＝nullopt
    std::optional<bool> store_vr;
  };

  enum class linux_vr_decision_e {
    exclude,  ///< 不是 VR 遊戲或屬 Steam 工具
    wait_store,  ///< 商店尚未查到且無其他證據，暫不列入
    include,  ///< 列入 Linux VR 清單
  };

  /// §VR-LINUX-STEAM：商店查不到時預設不算 VR，除非有 vrmanifest 或 vr_shortcuts 等其他 VR 證據；Steam 工具一律排除
  inline linux_vr_decision_e linux_vr_decide(const linux_vr_evidence_t &ev) {
    if (ev.steam_tool) {
      return linux_vr_decision_e::exclude;
    }
    if (ev.in_vrmanifest || ev.in_vr_shortcut) {
      return linux_vr_decision_e::include;
    }
    if (!ev.store_vr) {
      return linux_vr_decision_e::wait_store;
    }
    return *ev.store_vr ? linux_vr_decision_e::include : linux_vr_decision_e::exclude;
  }

  /// 要問商店「是不是 VR Only」的遊戲：裝了、不在 vrmanifest、不是 SteamVR 本身
  inline std::set<std::string> store_candidates(const std::set<std::string> &installed, const std::map<std::string, std::string> &vr_manifest) {
    std::set<std::string> out;
    for (const auto &id : installed) {
      if (id == k_steamvr_app_id || !numeric_app_id(id) || vr_manifest.count(id) != 0) {
        continue;
      }
      out.insert(id);
    }
    return out;
  }

  /**
   * @brief applist 用：這一筆是不是「只因為商店說它是 VR Only 才列成 VR」。
   *
   * 這種項目的 VR 網址是 `steam://rungameid/<id>`、沒有手把覆寫（vr_pad 是空的）。使用者自己設的 vr_shortcuts
   * 也用 rungameid，但 vr_pad 一定有值（"auto"／"vr"／"xbox"）。
   */
  inline bool store_only_entry(const std::string &vr_launch_url, const std::string &vr_pad) {
    return vr_pad.empty() && vr_launch_url.rfind("steam://rungameid/", 0) == 0;
  }

  /**
   * @brief 清單裡一筆項目的種類（only／optional／flat）。/applist 與平面 /launch 都用這一個，兩邊才不會各判各的。
   *
   * @param vr_class SteamVR Home、VR Network Test 之類只在 VR 清單出現的項目
   * @param vr_launch_url `steam://launch/<id>/VR|openxr`（vrmanifest）、`steam://rungameid/<id>`（vr_shortcuts 或商店說 VR Only）、或空的
   * @param vr_pad vr_shortcuts 的手把覆寫；不是 shortcut 時是空的
   * @param cat54 vrmanifest 裡的遊戲在商店是不是 VR Only；其他來源不看
   */
  inline vr::kind::result_e entry_kind(bool vr_class, const std::string &vr_launch_url, const std::string &vr_pad, vr::kind::cat54_e cat54) {
    vr::kind::facts_t facts;
    facts.vr_class = vr_class;
    facts.vr_manifest = vr_launch_url.rfind("steam://launch/", 0) == 0;
    facts.vr_shortcut = !vr_pad.empty() || vr_launch_url.rfind("steam://rungameid/", 0) == 0;
    facts.vr_store_only = !facts.vr_manifest && store_only_entry(vr_launch_url, vr_pad);
    facts.cat54 = cat54;
    return vr::kind::classify(facts);
  }

  /**
   * @brief 平面清單（/applist 沒帶 vr=1）要不要把這一筆藏起來、平面 /launch（沒帶 VR 參數）要不要拒絕。
   *
   * 使用者 2026-12-05：「平面的串流，在主機的遊戲選單不應該出現純VR遊戲」「純 VR 遊戲不應該被平面串流啟動」。
   * 兩件事用同一個條件：只能用 VR 玩（only）的就擋，不管它是從 vrmanifest＋商店分類 54 認出來的、
   * 還是只靠商店認出來的（還沒進 vrmanifest）。optional（兩種都能玩、或分類還沒查到）照常。
   */
  inline bool flat_blocked(vr::kind::result_e kind) {
    return kind == vr::kind::result_e::only;
  }

  /**
   * @brief 平面的 /launch 與 /resume（沒帶 VR 參數、vr_pcvr=enabled）共用：這一筆要不要拒絕。
   *
   * 和 /applist 藏不藏是同一條規則（entry_kind → flat_blocked），多的只是商店分類從哪裡來：HTTP 執行緒只讀快取、不排查詢，
   * 而且只有 vrmanifest 的遊戲（`steam://launch/…`）才看分類；還沒查到（nullopt）當 optional 放行，平面清單這時也還列著它。
   * /resume 也要擋的理由：VR 場次斷線後遊戲還在跑，同一台裝置（或管理者、或擁有權已被閒置看門狗放掉時的任何人）用平面
   * client 按「繼續」會走平面 /resume，接到的是桌面，遊戲仍然在等一個沒有人串流的頭盔。
   *
   * @param store_vr_only_cached vr::storecats::vr_only_cached() 的結果
   */
  inline bool flat_request_blocked(bool vr_class, const std::string &vr_launch_url, const std::string &vr_pad, std::optional<bool> store_vr_only_cached) {
    auto cat54 = vr::kind::cat54_e::unknown;
    if (vr_launch_url.rfind("steam://launch/", 0) == 0 && store_vr_only_cached) {
      cat54 = *store_vr_only_cached ? vr::kind::cat54_e::yes : vr::kind::cat54_e::no;
    }
    return flat_blocked(entry_kind(vr_class, vr_launch_url, vr_pad, cat54));
  }

  /// log 用：兩份狀態差在哪裡，例如 `vrManifest +1/-0 installed +1/-0 storeVrOnly +0/-1 first=2897700`
  inline std::string describe(const inputs_t &built, const inputs_t &now) {
    std::string first;
    const auto note = [&first](const std::string &id) {
      if (first.empty()) {
        first = id;
      }
    };
    int m_add = 0;
    int m_del = 0;
    for (const auto &[id, type] : now.vr_manifest) {
      const auto it = built.vr_manifest.find(id);
      if (it == built.vr_manifest.end() || it->second != type) {
        ++m_add;
        note(id);
      }
    }
    for (const auto &[id, type] : built.vr_manifest) {
      if (now.vr_manifest.count(id) == 0) {
        ++m_del;
        note(id);
      }
    }
    const auto set_diff = [&note](const std::set<std::string> &a, const std::set<std::string> &b) {
      int n = 0;
      for (const auto &id : a) {
        if (b.count(id) == 0) {
          ++n;
          note(id);
        }
      }
      return n;
    };
    const int i_add = set_diff(now.installed, built.installed);
    const int i_del = set_diff(built.installed, now.installed);
    const int s_add = set_diff(now.store_vr_only, built.store_vr_only);
    const int s_del = set_diff(built.store_vr_only, now.store_vr_only);
    return "vrManifest +" + std::to_string(m_add) + "/-" + std::to_string(m_del) +
           " installed +" + std::to_string(i_add) + "/-" + std::to_string(i_del) +
           " storeVrOnly +" + std::to_string(s_add) + "/-" + std::to_string(s_del) +
           (first.empty() ? std::string() : " first=" + first);
  }

}  // namespace vr::list_fresh

namespace proc {
  /**
   * @brief §VR-LIST-FRESH：Steam 的狀態跟清單建立時不同就重建 app 清單。實作在 process.cpp。
   *
   * 會讀使用者可寫的檔案（vrmanifest、appmanifest），只能在背景執行緒呼叫（編排器的維護迴圈），不可以在 HTTP 執行緒。
   * vr_pcvr 沒開、不是 Windows、或 Steam 沒裝時什麼都不做。
   * @return 這一次有沒有重建
   */
  bool refresh_steam_if_changed();
}  // namespace proc
