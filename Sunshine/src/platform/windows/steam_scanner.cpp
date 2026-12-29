/**
 * @file src/platform/windows/steam_scanner.cpp
 * @brief Implementation — see steam_scanner.h + scripts/scan_steam.ps1.
 */

#ifdef _WIN32

  #include "final_path.h"
  #include "steam_scanner.h"
  #include "vdf_parser.h"
  #include "src/utf_utils.h"
  #include "src/platform/windows/vr_win_user.h"  // §LOCNAMES：讀 appinfo.vdf 沿用 vr_win_runtime 的安全讀法
  #include "src/vr/steam_appinfo.h"              // §LOCNAMES：appinfo.vdf 多語言名稱解析（平台中立純函式）
  #include "src/vr/vr_list_fresh.h"

  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <map>
  #include <cstring>
  #include <cwctype>
  #include <initializer_list>
  #include <filesystem>
  #include <fstream>
  #include <mutex>
  #include <sstream>
  #include <string>
  #include <unordered_map>
  #include <vector>

  #include <windows.h>
  #include <tlhelp32.h>
  #include <wtsapi32.h>
  #include <sddl.h>

  #include <boost/log/trivial.hpp>

namespace viple::steam {

  namespace fs = std::filesystem;

  // ── Helpers ─────────────────────────────────────────────────────────────

  namespace {

    /**
     * Read UTF-16 REG_SZ from HKCU / HKLM. Returns empty string on miss.
     * Supports long paths dynamically if buffer exceeds MAX_PATH.
     */
    std::wstring read_reg_sz(HKEY root, const wchar_t *subkey, const wchar_t *value) {
      HKEY hk {};
      if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return {};
      }
      wchar_t buf[MAX_PATH] = {};
      DWORD   sz   = sizeof(buf);
      DWORD   type = 0;
      LSTATUS st   = RegQueryValueExW(hk, value, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz);
      if (st == ERROR_MORE_DATA && sz > sizeof(buf)) {
        std::vector<wchar_t> dyn_buf(sz / sizeof(wchar_t) + 1, L'\0');
        DWORD dyn_sz = static_cast<DWORD>(dyn_buf.size() * sizeof(wchar_t));
        st = RegQueryValueExW(hk, value, nullptr, &type, reinterpret_cast<LPBYTE>(dyn_buf.data()), &dyn_sz);
        RegCloseKey(hk);
        if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
          return {};
        }
        size_t len = dyn_sz ? (dyn_sz / sizeof(wchar_t)) : 0;
        while (len > 0 && dyn_buf[len - 1] == L'\0') {
          len--;
        }
        return std::wstring {dyn_buf.data(), len};
      }
      RegCloseKey(hk);
      if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return {};
      }
      // sz includes trailing NUL in bytes
      size_t len = sz ? (sz / sizeof(wchar_t)) : 0;
      while (len > 0 && buf[len - 1] == L'\0') {
        len--;
      }
      return std::wstring {buf, len};
    }

    uint32_t read_reg_dword(HKEY root, const wchar_t *subkey, const wchar_t *value) {
      HKEY hk {};
      if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return 0;
      }
      DWORD   v    = 0;
      DWORD   sz   = sizeof(v);
      DWORD   type = 0;
      LSTATUS st   = RegQueryValueExW(hk, value, nullptr, &type, reinterpret_cast<LPBYTE>(&v), &sz);
      RegCloseKey(hk);
      if (st != ERROR_SUCCESS || type != REG_DWORD) {
        return 0;
      }
      return static_cast<uint32_t>(v);
    }

    std::string wstr_to_utf8(const std::wstring &w) {
      if (w.empty()) {
        return {};
      }
      int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
      std::string s(n, '\0');
      WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                          s.data(), n, nullptr, nullptr);
      return s;
    }

    /**
     * C++20's fs::path::u8string() returns std::u8string which is a
     * distinct type from std::string — not interchangeable since
     * C++20. For our HTTP/log consumers we want plain UTF-8 in
     * std::string; round-trip through wstring gives us the proper
     * encoding conversion on Windows without the u8string type
     * mismatch headache.
     */
    std::string path_to_utf8(const fs::path &p) {
      return wstr_to_utf8(p.wstring());
    }

    bool is_decimal_id(const std::string &s) {
      return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
    }

    // §REVIEW-1215 R014：Steam library 路徑只能接受本機磁碟機絕對路徑，拒絕 UNC／裝置路徑與相對路徑。
    bool is_local_drive_path(const fs::path &p) {
      const std::wstring w = p.wstring();
      if (w.empty() || w[0] == L'\\' || w[0] == L'/') {
        return false;
      }
      // §REVIEW-1215 R014：fs::path 沒有 size()／operator[]，取成 wstring 再檢查。
      const std::wstring root = p.root_name().wstring();
      if (root.size() != 2 || root[1] != L':') {
        return false;
      }
      const wchar_t drive = root[0];
      if (!((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z'))) {
        return false;
      }
      return !p.root_directory().empty();
    }

    /**
     * §STEAM-ART：在 Steam 的 librarycache 找某個 app 的圖。
     *
     * Steam 的快取格式一直在變，同一台機器上三種並存（11-03 host 實測 55 款裡約 20 款只在新格式）：
     *   1. 舊版：librarycache/<appid>_library_600x900.jpg
     *   2. 2024：librarycache/<appid>/library_600x900.jpg
     *   3. 2025 起：librarycache/<appid>/<sha1>/library_600x900.jpg（每張圖各自一個雜湊子資料夾，圖更新就換資料夾）
     * 檔名也有變體：直式封面另有 library_capsule.jpg（同為 300x450），橫幅有 header.jpg／library_header.jpg，
     * 有語系版本時是 <base>_<語系>.jpg（例如 library_600x900_tchinese.jpg），而且可能只有語系版。
     *
     * 依 bases 的順序找，每個 base 先找完全同名、再找語系版；同一個名字出現在多處時取最新的檔案。
     * 子資料夾只往下看一層。找不到回傳空字串。
     */
    std::string find_librarycache_image(const fs::path &lc, const std::string &app_id, std::initializer_list<const char *> bases) {
      // §REVIEW-1215 R014：app_id 當路徑元件前必須是純十進位數字，擋掉 appmanifest 注入的 ..\ 或 UNC。
      if (!is_decimal_id(app_id)) {
        return {};
      }
      std::error_code ec;
      // §REVIEW-1215 R014：連結到 librarycache 之外的檔不採用。比的是打開之後真正的位置（字串比對認不出目錄連結）；
      // librarycache 自己搬到別處再連回來沒關係。查不到位置的檔案系統無從比對，照舊採用（封面換掉會連 app id 一起變）。
      const platf::final_path::base_t lc_real {lc};
      auto allowed = [&](const fs::path &p) {
        return !lc_real.known() || lc_real.contains(p);
      };
      std::vector<fs::path> files;
      auto collect = [&](const fs::path &dir) {
        for (fs::directory_iterator it {dir, ec}, end; !ec && it != end; it.increment(ec)) {
          std::error_code ec2;
          if (it->is_regular_file(ec2)) {
            files.push_back(it->path());
          } else if (dir == lc / app_id && it->is_directory(ec2)) {
            for (fs::directory_iterator sub {it->path(), ec2}, send; !ec2 && sub != send; sub.increment(ec2)) {
              std::error_code ec3;
              if (sub->is_regular_file(ec3)) {
                files.push_back(sub->path());
              }
            }
          }
        }
        ec.clear();
      };
      collect(lc / app_id);

      auto lower = [](std::wstring w) {
        for (auto &c : w) {
          c = (wchar_t) std::towlower(c);
        }
        return w;
      };

      for (const char *base_c : bases) {
        const std::wstring base(base_c, base_c + std::strlen(base_c));
        // 舊版平面格式
        const fs::path flat = lc / (app_id + "_" + base_c + ".jpg");
        for (int pass = 0; pass < 2; ++pass) {
          fs::path best;
          fs::file_time_type best_time {};
          for (const auto &f : files) {
            const auto name = lower(f.filename().wstring());
            const bool exact = name == base + L".jpg";
            const bool variant = name.size() > base.size() + 5 && name.compare(0, base.size() + 1, base + L"_") == 0 &&
                                 name.compare(name.size() - 4, 4, L".jpg") == 0;
            if (pass == 0 ? !exact : !variant) {
              continue;
            }
            // §REVIEW-1224 P12-5：這個檢查每次都要問檔案系統，只對名字符合的檔做（回傳的檔仍然一定檢查過）
            if (!allowed(f)) {
              continue;
            }
            std::error_code ec2;
            const auto t = fs::last_write_time(f, ec2);
            if (best.empty() || (!ec2 && t > best_time)) {
              best = f;
              best_time = ec2 ? fs::file_time_type {} : t;
            }
          }
          if (!best.empty()) {
            return path_to_utf8(best);
          }
          if (pass == 0 && fs::exists(flat, ec) && allowed(flat)) {
            return path_to_utf8(flat);
          }
        }
      }
      return {};
    }

    std::optional<std::string> slurp_file(const fs::path &p) {
      std::ifstream f {p, std::ios::binary | std::ios::ate};
      if (!f) {
        return std::nullopt;
      }
      const auto size = f.tellg();
      if (size <= 0) {
        return std::string {};
      }
      // 防禦性檢查：VDF / ACF 設定檔一般小於 128 MB，防止畸形超大檔案耗盡記憶體 (CWE-400)
      if (size > 128 * 1024 * 1024) {
        return std::nullopt;
      }
      std::string s(static_cast<std::size_t>(size), '\0');
      f.seekg(0, std::ios::beg);
      if (!f.read(s.data(), size)) {
        return std::nullopt;
      }
      return s;
    }

    /**
     * Convert SteamID64 to AccountID (SteamID3 bottom 32 bits).
     * SteamID64 = 76561197960265728 (individual universe base) + AccountID.
     * Returns the input back if parse fails.
     */
    std::string steamid64_to_id3(const std::string &id64) {
      try {
        uint64_t n     = std::stoull(id64);
        uint64_t base  = 76561197960265728ULL;
        if (n > base) {
          return std::to_string(n - base);
        }
      } catch (...) {}
      return id64;
    }

    std::string steamid3_to_id64(const std::string &id3) {
      try {
        uint64_t n = std::stoull(id3);
        return std::to_string(n + 76561197960265728ULL);
      } catch (...) {}
      return id3;
    }

    bool is_steam_running() {
      HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snap == INVALID_HANDLE_VALUE) {
        return false;
      }
      PROCESSENTRY32W pe {};
      pe.dwSize = sizeof(pe);
      bool found = false;
      if (Process32FirstW(snap, &pe)) {
        do {
          if (_wcsicmp(pe.szExeFile, L"steam.exe") == 0) {
            found = true;
            break;
          }
        } while (Process32NextW(snap, &pe));
      }
      CloseHandle(snap);
      return found;
    }

    /**
     * Locate Steam installation. Checks HKCU then HKLM (both WOW6432Node
     * and native, for 32/64-bit hosts). Normalises trailing backslashes.
     */
    std::string find_steam_root() {
      struct Candidate {
        HKEY           hive;
        const wchar_t *subkey;
        const wchar_t *value;
      };
      const Candidate cands[] = {
        {HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"},
        {HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"InstallPath"},
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"},
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath"},
      };
      for (const auto &c : cands) {
        auto w = read_reg_sz(c.hive, c.subkey, c.value);
        if (!w.empty()) {
          // Canonicalise to use OS-native path separators so later fs::path
          // concatenations stay consistent. The value often uses forward
          // slashes ("c:/program files (x86)/steam") which work on Windows
          // but look inconsistent when logged.
          for (auto &ch : w) {
            if (ch == L'/') {
              ch = L'\\';
            }
          }
          while (!w.empty() && w.back() == L'\\') {
            w.pop_back();
          }
          return wstr_to_utf8(w);
        }
      }
      return {};
    }

    std::wstring token_user_sid_string(HANDLE tok) {
      DWORD need = 0;
      GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
      if (need == 0 || need > 64 * 1024) {
        return {};
      }
      std::vector<uint8_t> buf(need);
      if (!GetTokenInformation(tok, TokenUser, buf.data(), need, &need)) {
        return {};
      }
      auto *tu = reinterpret_cast<TOKEN_USER *>(buf.data());
      LPWSTR sid_text = nullptr;
      std::wstring out;
      if (ConvertSidToStringSidW(tu->User.Sid, &sid_text) && sid_text) {
        out = sid_text;
        LocalFree(sid_text);
      }
      return out;
    }

    // §REVIEW-1215 R014：多使用者環境下以目前主控台工作階段的 SID 定位 HKEY_USERS 子機碼，不再任取第一個非零 ActiveUser。
    std::wstring active_console_user_sid() {
      const DWORD session = WTSGetActiveConsoleSessionId();
      if (session != 0xFFFFFFFFu) {
        HANDLE raw = nullptr;
        if (WTSQueryUserToken(session, &raw) && raw) {
          std::wstring sid = token_user_sid_string(raw);
          CloseHandle(raw);
          if (!sid.empty()) {
            return sid;
          }
        }
      }
      // 非 SYSTEM 直接跑 server 時 WTSQueryUserToken 不可用，退回本行程權杖使用者（只會對到自己的 hive）。
      HANDLE ptok = nullptr;
      if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &ptok) && ptok) {
        std::wstring sid = token_user_sid_string(ptok);
        CloseHandle(ptok);
        if (!sid.empty()) {
          return sid;
        }
      }
      return {};
    }

    /**
     * Walk HKEY_USERS subhives looking for the one belonging to the active
     * console user that has Software\Valve\Steam\ActiveProcess\ActiveUser set
     * to a non-zero DWORD. Used in place of HKEY_CURRENT_USER reads because
     * Sunshine runs via CreateProcessAsUserW without LoadUserProfile — so the
     * spawned worker's HKCU points at .DEFAULT (no Valve\Steam keys), not the
     * actual logged-in user's hive. Caused the H.4 dropdown to permanently
     * show "current_user = empty" through v1.2.117.
     *
     * Skips _Classes subkeys and .DEFAULT. Matches only the console session
     * user's SID; returns "" if the user cannot be determined or no hive has
     * a non-zero ActiveUser.
     */
    std::string walk_hkey_users_for_active_user() {
      const std::wstring target_sid = active_console_user_sid();
      if (target_sid.empty()) {
        return {};
      }
      HKEY users_root = nullptr;
      if (RegOpenKeyExW(HKEY_USERS, nullptr, 0,
                        KEY_ENUMERATE_SUB_KEYS | KEY_READ, &users_root) != ERROR_SUCCESS) {
        return {};
      }
      std::string result;
      for (DWORD i = 0;; ++i) {
        wchar_t sid[256];
        DWORD sid_len = 256;
        auto enum_rc = RegEnumKeyExW(users_root, i, sid, &sid_len, nullptr, nullptr,
                                     nullptr, nullptr);
        if (enum_rc == ERROR_NO_MORE_ITEMS) {
          break;
        }
        if (enum_rc != ERROR_SUCCESS) {
          continue;
        }
        if (wcsstr(sid, L"_Classes") || _wcsicmp(sid, L".DEFAULT") == 0) continue;
        if (_wcsicmp(sid, target_sid.c_str()) != 0) continue;
        std::wstring path = std::wstring(sid) + L"\\Software\\Valve\\Steam\\ActiveProcess";
        HKEY ap = nullptr;
        if (RegOpenKeyExW(users_root, path.c_str(), 0, KEY_READ, &ap) == ERROR_SUCCESS) {
          DWORD value = 0, value_size = sizeof(value), value_type = 0;
          auto rc = RegQueryValueExW(ap, L"ActiveUser", nullptr, &value_type,
                                     reinterpret_cast<BYTE *>(&value), &value_size);
          RegCloseKey(ap);
          if (rc == ERROR_SUCCESS && value_type == REG_DWORD && value != 0) {
            result = std::to_string(value);
          }
        }
        break;
      }
      RegCloseKey(users_root);
      return result;
    }

    std::string read_current_user_id3() {
      // Was HKCU read until v1.2.118 — see walk_hkey_users_for_active_user()
      // doc comment for why HKCU is the wrong hive in our spawn context.
      return walk_hkey_users_for_active_user();
    }

    std::string read_auto_login() {
      // FIXME(v1.2.118): same HKCU-vs-.DEFAULT problem as
      // read_current_user_id3 above — would need a HKEY_USERS walk to
      // be correct. Currently unused (H.4 doesn't read auto_login),
      // so left as-is; revisit if a future feature needs it.
      return wstr_to_utf8(read_reg_sz(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"AutoLoginUser"));
    }

  }  // namespace

  // Public re-export. Defined outside the anonymous namespace so callers
  // in other TUs (nvhttp.cpp's /steamprofiles + /steamswitch handlers)
  // can use the same implementation without duplicating the HKEY_USERS
  // walk. See header for rationale.
  std::string read_active_user_id3() {
    return walk_hkey_users_for_active_user();
  }


  // ── §LOCNAMES：appinfo.vdf 的簽名快取（檔案大小＋mtime），解析失敗或讀檔中途被 Steam 改寫時保留上次結果 ──
  namespace {

    struct loc_file_sig_t {
      std::string path;
      uint64_t size = 0;
      int64_t mtime_ticks = 0;
      bool operator==(const loc_file_sig_t &o) const = default;
    };

    struct loc_cache_t {
      bool initialized = false;
      std::vector<loc_file_sig_t> files;   ///< 上次成功解析時讀過的檔案簽名
      std::vector<uint32_t> requested;     ///< 上次成功解析時要求的 appid（排序後去重）
      std::map<uint32_t, std::vector<locnames_policy::alias_t>> by_appid;  ///< 上次成功解析的結果（鍵＝檔案裡找到的 appid）
    };

    std::mutex g_loc_mtx;
    loc_cache_t g_loc_cache;
    std::optional<std::pair<size_t, size_t>> g_loc_last_logged;  ///< (有名稱的遊戲數, 遊戲總數)：只有數量變才印 log

    std::optional<loc_file_sig_t> loc_file_sig(const fs::path &p) {
      std::error_code ec;
      if (!fs::is_regular_file(p, ec)) {
        return std::nullopt;
      }
      const uint64_t size = fs::file_size(p, ec);
      if (ec) {
        return std::nullopt;
      }
      const auto t = fs::last_write_time(p, ec);
      if (ec) {
        return std::nullopt;
      }
      return loc_file_sig_t {path_to_utf8(p), size, static_cast<int64_t>(t.time_since_epoch().count())};
    }

    /// §LOCNAMES 候選檔案：舊版單檔 appinfo.vdf 優先，沒有才看分片目錄 appinfo/appinfo_XX.vdf。
    /// io_ok 為 false 表示分片目錄讀不到（保留上次結果，不當成「沒有別名」）
    std::vector<fs::path> loc_candidate_files(const fs::path &steam, bool &io_ok) {
      io_ok = true;
      const fs::path appcache = steam / L"appcache";
      const fs::path single = appcache / L"appinfo.vdf";
      std::error_code ec;
      if (fs::is_regular_file(single, ec)) {
        return {single};
      }
      const fs::path dir = appcache / L"appinfo";
      std::vector<fs::path> out;
      for (fs::directory_iterator it {dir, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code ec2;
        if (!it->is_regular_file(ec2)) {
          continue;
        }
        const std::string fname = path_to_utf8(it->path().filename());
        if (fname.size() != 14 || fname.compare(0, 8, "appinfo_") != 0 || fname.compare(10, 4, ".vdf") != 0) {
          continue;
        }
        const auto hex_ok = [](char c) {
          return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        };
        if (hex_ok(fname[8]) && hex_ok(fname[9])) {
          out.push_back(it->path());
        }
      }
      if (ec && fs::is_directory(dir, ec)) {
        io_ok = false;
      }
      std::sort(out.begin(), out.end());
      return out;
    }

    std::vector<loc_file_sig_t> loc_signatures(const std::vector<fs::path> &files) {
      std::vector<loc_file_sig_t> out;
      out.reserve(files.size());
      for (const auto &f : files) {
        if (const auto s = loc_file_sig(f)) {
          out.push_back(*s);
        }
      }
      return out;
    }

    std::optional<uint32_t> loc_app_id(const std::string &app_id) {
      if (!is_decimal_id(app_id) || app_id.size() > 10) {
        return std::nullopt;
      }
      const uint64_t v = std::stoull(app_id);
      return v > 0 && v <= 0xFFFFFFFFull ? std::optional<uint32_t> {static_cast<uint32_t>(v)} : std::nullopt;
    }

    void loc_apply(const std::map<uint32_t, std::vector<locnames_policy::alias_t>> &by_appid, std::vector<App> &apps) {
      for (auto &a : apps) {
        a.loc_names.clear();
        if (const auto id = loc_app_id(a.app_id)) {
          if (const auto it = by_appid.find(*id); it != by_appid.end()) {
            a.loc_names = it->second;
          }
        }
      }
    }

    /// §LOCNAMES 的一行摘要：數量有變才印（不印任何遊戲名稱）；整理後至少剩一個別名才算「有名稱」
    void loc_log_if_changed(const std::vector<App> &apps, int64_t parse_ms) {
      size_t with_names = 0;
      for (const auto &a : apps) {
        if (!locnames_policy::sanitize_aliases(a.name, a.loc_names).empty()) {
          ++with_names;
        }
      }
      const std::pair<size_t, size_t> counts {with_names, apps.size()};
      if (!g_loc_last_logged || *g_loc_last_logged != counts) {
        BOOST_LOG_TRIVIAL(info) << "[VIPLE-LOCNAMES] " << with_names << " of " << apps.size()
                                << " Steam games have localized names (parse " << parse_ms << " ms)";
        g_loc_last_logged = counts;
      }
    }

    /**
     * §LOCNAMES：掃完 appmanifest 後，把 appinfo.vdf 的各語言名稱附加到每一款上。
     * 簽名（候選檔案的路徑＋大小＋mtime，加上這次要求的 appid 集合）跟上次成功解析相同就不重讀；
     * 讀檔前後簽名不同（Steam 正在寫）、讀不到或解析失敗就整輪作廢、套用上次成功結果。
     * 讀檔沿用 vr_win_runtime.cpp 讀同一份檔案的路徑：win_user::read_console_user_file
     * （模擬主控台使用者、拒絕 reparse point、最終路徑比對），且只接受本機磁碟路徑。
     * 本函式只在掃描路徑被呼叫（不在 /applist 的執行緒上讀檔），全程持 g_loc_mtx 序列化。
     */
    void loc_attach_localized_names(const fs::path &steam, std::vector<App> &apps) {
      std::lock_guard lk {g_loc_mtx};
      if (!is_local_drive_path(steam / L"appcache")) {
        loc_apply(g_loc_cache.by_appid, apps);  // 非本機路徑不讀（保留上次結果）
        loc_log_if_changed(apps, 0);
        return;
      }
      std::vector<uint32_t> requested;
      for (const auto &a : apps) {
        if (const auto id = loc_app_id(a.app_id)) {
          requested.push_back(*id);
        }
      }
      std::sort(requested.begin(), requested.end());
      requested.erase(std::unique(requested.begin(), requested.end()), requested.end());

      bool io_ok = true;
      const std::vector<fs::path> files = loc_candidate_files(steam, io_ok);
      const std::vector<loc_file_sig_t> sigs = loc_signatures(files);
      if (io_ok && g_loc_cache.initialized && g_loc_cache.files == sigs && g_loc_cache.requested == requested) {
        loc_apply(g_loc_cache.by_appid, apps);
        loc_log_if_changed(apps, 0);
        return;
      }

      std::map<uint32_t, std::vector<locnames_policy::alias_t>> fresh;
      bool ok = io_ok;
      const auto parse_start = std::chrono::steady_clock::now();
      for (const auto &f : files) {
        if (!ok) {
          break;
        }
        std::vector<uint32_t> remain;
        for (const uint32_t id : requested) {
          if (fresh.count(id) == 0) {
            remain.push_back(id);
          }
        }
        if (remain.empty()) {
          break;
        }
        const auto before = loc_file_sig(f);
        std::string bytes;
        if (!before || ::vr::platform::win_user::read_console_user_file(f, ::vr::steam_appinfo::kMaxAppinfoBytes, bytes) != ::vr::platform::win_user::read_e::ok) {
          ok = false;  // 消失了或讀不到：整輪作廢
          break;
        }
        const auto after = loc_file_sig(f);
        if (!after || !(*after == *before)) {
          ok = false;  // 讀檔中途被改寫：整輪作廢，下次掃描再試
          break;
        }
        auto parsed = ::vr::steam_appinfo::parse_localized_names(bytes, remain);
        if (!parsed.ok) {
          ok = false;
          break;
        }
        for (auto &[appid, names] : parsed.names) {
          fresh.emplace(appid, std::move(names));
        }
      }
      const auto parse_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - parse_start).count();
      if (ok) {
        // 檔案可能在解析期間新增（例如分片寫到一半）：簽名對不上就不要把這一輪記成最新
        bool io_ok2 = true;
        const auto now_sigs = loc_signatures(loc_candidate_files(steam, io_ok2));
        ok = io_ok2 && now_sigs == sigs;
      }
      if (!ok) {
        loc_apply(g_loc_cache.by_appid, apps);  // 保留上次結果（還沒成功過就是空）
        loc_log_if_changed(apps, parse_ms);
        return;
      }
      g_loc_cache.initialized = true;
      g_loc_cache.files = sigs;
      g_loc_cache.requested = requested;
      g_loc_cache.by_appid = fresh;
      loc_apply(g_loc_cache.by_appid, apps);
      loc_log_if_changed(apps, parse_ms);
    }

  }  // namespace

  // ── Main scan ───────────────────────────────────────────────────────────

  std::optional<Result> scan() {
    Result r;
    r.scanned_at    = std::chrono::system_clock::now();
    r.steam_root    = find_steam_root();
    if (r.steam_root.empty()) {
      BOOST_LOG_TRIVIAL(info) << "[steam-scan] Steam not installed (no registry entry)";
      return std::nullopt;
    }
    r.steam_running = is_steam_running();
    r.auto_login    = read_auto_login();
    r.current_user  = read_current_user_id3();

    // Steam root was read as UTF-8 via wstr_to_utf8. To turn that back
    // into an fs::path that Windows APIs consume correctly, round-trip
    // through wstring.
    auto utf8_to_wstr = [](const std::string &s) {
      if (s.empty()) {
        return std::wstring {};
      }
      int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
      std::wstring w(n, L'\0');
      MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
      return w;
    };
    const fs::path steam = fs::path {utf8_to_wstr(r.steam_root)};

    // ── Parse loginusers.vdf → profiles list (from accounts that were ever logged in) ──
    std::unordered_map<std::string /* id3 */, size_t /* index in r.profiles */> profile_idx;
    if (auto txt = slurp_file(steam / "config" / "loginusers.vdf")) {
      if (auto root = vdf::parse(*txt)) {
        if (const auto *users = root->child("users"); users && users->is_map()) {
          for (const auto &[id64, node] : users->as_map()) {
            if (!node.is_map()) {
              continue;
            }
            // §REVIEW-1215 R014：loginusers.vdf 的 SteamID 會被當成 userdata/avatarcache 路徑元件，非數字鍵一律略過。
            if (!is_decimal_id(id64)) {
              continue;
            }
            Profile p;
            p.steam_id64        = id64;
            p.steam_id3         = steamid64_to_id3(id64);
            p.account_name      = node.leaf_or("AccountName");
            p.persona_name      = node.leaf_or("PersonaName");
            p.remember_password = (node.leaf_or("RememberPassword") == "1");
            p.switchable        = p.remember_password;
            p.most_recent       = (node.leaf_or("MostRecent") == "1");
            try {
              p.last_login = std::stoll(node.leaf_or("Timestamp", "0"));
            } catch (...) {
              p.last_login = 0;
            }
            // Avatar cache uses SteamID64.png
            fs::path avatar = steam / "config" / "avatarcache" / (id64 + ".png");
            std::error_code ec;
            if (fs::exists(avatar, ec)) {
              p.avatar_path = path_to_utf8(avatar);
            }
            profile_idx[p.steam_id3] = r.profiles.size();
            r.profiles.emplace_back(std::move(p));
          }
        }
      }
    }

    // ── Add userdata/*/ profiles that have NO loginusers entry (rare — user
    //    deleted their "remember password" but still has per-user cache) ──
    std::error_code ec;
    fs::path userdata = steam / "userdata";
    if (fs::exists(userdata, ec)) {
      try {
        for (auto &de : fs::directory_iterator {userdata, ec}) {
          if (!de.is_directory()) {
            continue;
          }
          auto id3 = path_to_utf8(de.path().filename());
          if (id3 == "0" || id3 == "anonymous") {
            continue;
          }
          if (profile_idx.count(id3)) {
            continue;
          }
          Profile p;
          p.steam_id3     = id3;
          p.steam_id64    = steamid3_to_id64(id3);
          p.persona_name  = "(unknown #" + id3 + ")";
          p.switchable    = false;
          profile_idx[id3] = r.profiles.size();
          r.profiles.emplace_back(std::move(p));
        }
      } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "[steam-scan] error enumerating userdata: " << utf_utils::acp_to_utf8(e.what());
      }
    }

    // Resolve current_user's persona_name (handy for HTTP response)
    // — but keep the id3 as the stable identifier.
    (void) r.current_user;

    // ── Parse libraryfolders.vdf → list of library roots ──
    std::vector<fs::path> library_roots;
    if (auto txt = slurp_file(steam / "steamapps" / "libraryfolders.vdf")) {
      if (auto root = vdf::parse(*txt)) {
        if (const auto *libs = root->child("libraryfolders"); libs && libs->is_map()) {
          for (const auto &[_, node] : libs->as_map()) {
            if (!node.is_map()) {
              continue;
            }
            auto path = node.leaf_or("path");
            if (!path.empty()) {
              // Steam stores paths with forward slashes or escaped
              // backslashes — std::filesystem handles both but we
              // normalise for consistent logging.
              for (auto &c : path) {
                if (c == '/') {
                  c = '\\';
                }
              }
              while (!path.empty() && path.back() == '\\') {
                path.pop_back();
              }
              const fs::path lib_path {utf8_to_wstr(path)};
              // §REVIEW-1215 R014：使用者可寫的 libraryfolders.vdf 不可把 SYSTEM 服務導向 UNC／裝置或相對路徑。
              if (!is_local_drive_path(lib_path)) {
                BOOST_LOG_TRIVIAL(warning) << "[steam-scan] ignoring non-local Steam library path";
                continue;
              }
              library_roots.emplace_back(lib_path);
            }
          }
        }
      }
    }
    if (library_roots.empty()) {
      library_roots.emplace_back(steam);
    }
    r.library_count = static_cast<int>(library_roots.size());

    // ── Per-user entitlements + playtime: build maps AppID → [owners] and
    //    AppID → (max last_played, sum playtime_minutes) ──
    std::unordered_map<std::string /* app_id */, std::vector<std::string> /* owner id3 */> ownership;
    struct PlayStats {
      int64_t last_played      = 0;
      int64_t playtime_minutes = 0;
    };
    std::unordered_map<std::string /* app_id */, PlayStats> playstats;
    for (const auto &p : r.profiles) {
      fs::path lc = steam / "userdata" / p.steam_id3 / "config" / "localconfig.vdf";
      if (!fs::exists(lc, ec)) {
        continue;
      }
      auto txt = slurp_file(lc);
      if (!txt) {
        continue;
      }
      auto root = vdf::parse(*txt);
      if (!root) {
        continue;
      }
      // Path: UserLocalConfigStore > Software > Valve > Steam > apps > <AppID>
      const auto *apps_node = root->path({"UserLocalConfigStore", "Software", "Valve", "Steam", "apps"});
      if (!apps_node || !apps_node->is_map()) {
        continue;
      }
      for (const auto &[app_id, app_node] : apps_node->as_map()) {
        ownership[app_id].emplace_back(p.steam_id3);

        // Playtime + last_played are optional — older apps / never-run
        // entries don't have them. Both fields are plain decimal
        // integers stored as VDF strings; stoll's try/catch guard
        // keeps any weird Steam format from crashing the scan.
        if (app_node.is_map()) {
          auto &ps = playstats[app_id];
          try {
            int64_t lp = std::stoll(app_node.leaf_or("LastPlayed", "0"));
            ps.last_played = std::max(ps.last_played, lp);
          } catch (...) {}
          try {
            // "Playtime" key has been used historically; Steam also writes
            // "Playtime2wks" for 2-week trailing stats. We want cumulative.
            int64_t pt = std::stoll(app_node.leaf_or("Playtime", "0"));
            ps.playtime_minutes += pt;
          } catch (...) {}
        }
      }
    }

    // ── Iterate each library's appmanifest_*.acf ──
    for (const auto &lib : library_roots) {
      fs::path sa = lib / "steamapps";
      if (!fs::exists(sa, ec)) {
        continue;
      }
      try {
        for (auto &de : fs::directory_iterator {sa, ec}) {
          if (!de.is_regular_file()) {
            continue;
          }
          auto fname = path_to_utf8(de.path().filename());
          if (fname.size() < 18 || fname.rfind("appmanifest_", 0) != 0 ||
              fname.substr(fname.size() - 4) != ".acf") {
            continue;
          }
          auto txt = slurp_file(de.path());
          if (!txt) {
            continue;
          }
          auto root = vdf::parse(*txt);
          if (!root) {
            continue;
          }
          const auto *st = root->child("AppState");
          if (!st || !st->is_map()) {
            continue;
          }
          auto app_id = st->leaf_or("appid");
          // §REVIEW-1215 R014：app_id 必須是純數字且與 appmanifest_<id>.acf 檔名一致，才能當 librarycache 路徑元件。
          // 檔名已確認是 "appmanifest_"（12 字元）開頭、".acf"（4 字元）結尾。
          const std::string file_appid = fname.size() > 16 ? fname.substr(12, fname.size() - 16) : std::string {};
          if (!is_decimal_id(app_id) || !is_decimal_id(file_appid) || app_id != file_appid) {
            BOOST_LOG_TRIVIAL(warning) << "[steam-scan] ignoring manifest with invalid or mismatched appid: " << fname;
            continue;
          }
          // StateFlags: bit 2 (= 4) means "fully installed". Filter the
          // rest (queued / downloading / validating / corrupt).
          int state = 0;
          try {
            state = std::stoi(st->leaf_or("StateFlags", "0"));
          } catch (...) {}
          if ((state & 4) == 0) {
            continue;
          }

          App a;
          a.app_id      = app_id;
          a.name        = ::vr::list_fresh::trim_app_name(st->leaf_or("name"));
          auto dir      = st->leaf_or("installdir");
          a.install_dir = path_to_utf8(lib / "steamapps" / "common" / fs::path {utf8_to_wstr(dir)});
          try {
            a.size_on_disk = std::stoll(st->leaf_or("SizeOnDisk", "0"));
          } catch (...) {}
          a.launch_url = "steam://rungameid/" + app_id;
          a.buildid    = st->leaf_or("buildid");  // §VR-COMPAT：相容性紀錄以它分 build

          // §STEAM-ART：三種快取格式＋檔名變體都要找（原本只找 <appid>/ 與 <appid>_ 兩種固定檔名，
          // 新版 Steam 放在雜湊子資料夾或只有 library_capsule／語系版的遊戲就沒有封面）。
          const fs::path lc = steam / "appcache" / "librarycache";
          a.image_library = find_librarycache_image(lc, app_id, {"library_600x900", "library_capsule"});
          a.image_header  = find_librarycache_image(lc, app_id, {"header", "library_header"});

          if (auto it = ownership.find(app_id); it != ownership.end()) {
            a.owners = it->second;
          }
          if (auto it = playstats.find(app_id); it != playstats.end()) {
            a.last_played      = it->second.last_played;
            a.playtime_minutes = it->second.playtime_minutes;
          }

          r.apps.emplace_back(std::move(a));
        }
      } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "[steam-scan] error enumerating steamapps in " << path_to_utf8(lib) << ": " << utf_utils::acp_to_utf8(e.what());
      }
    }

    // Sort apps by name for stable output (Moonlight-side filtering doesn't
    // need it sorted but it makes logs + eventual HTTP responses readable).
    std::sort(r.apps.begin(), r.apps.end(), [](const App &a, const App &b) {
      return a.name < b.name;
    });

    loc_attach_localized_names(steam, r.apps);  // §LOCNAMES：簽名快取，失敗保留上次結果（見 loc_attach_localized_names）

    BOOST_LOG_TRIVIAL(info) << "[steam-scan] " << r.apps.size()
                            << " installed apps, " << r.profiles.size() << " profiles, "
                            << r.library_count << " libraries";
    return r;
  }

  // ── Caching layer ───────────────────────────────────────────────────────

  namespace {

    std::mutex                                        g_cache_mtx;
    std::mutex                                        g_scan_mtx;
    std::optional<Result>                             g_cached;
    bool                                              g_cache_valid = false;
    std::chrono::steady_clock::time_point             g_cached_at {};

  }  // namespace

  bool installed() {
    const std::string root = find_steam_root();
    if (root.empty()) {
      return false;
    }
    // 移除 Steam 之後登錄可能還留著路徑，所以再看執行檔在不在
    std::error_code ec;
    return fs::exists(fs::path(std::u8string(root.begin(), root.end())) / L"steam.exe", ec);
  }

  std::optional<Result> scan_cached(std::chrono::seconds ttl) {
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lk {g_cache_mtx};
      if (g_cache_valid && (now - g_cached_at) < ttl) {
        return g_cached;
      }
    }
    // §REVIEW-1215 R014：掃描不在 g_cache_mtx 內做；掃描期間其他執行緒可直接拿到舊快取（stale-while-revalidate），
    // 首次沒有快取時才等 g_scan_mtx 的掃描結果。
    std::unique_lock<std::mutex> scan_lk {g_scan_mtx, std::try_to_lock};
    if (!scan_lk.owns_lock()) {
      {
        std::lock_guard<std::mutex> lk {g_cache_mtx};
        if (g_cache_valid) {
          return g_cached;
        }
      }
      scan_lk.lock();
    }
    {
      std::lock_guard<std::mutex> lk {g_cache_mtx};
      const auto now2 = std::chrono::steady_clock::now();
      if (g_cache_valid && (now2 - g_cached_at) < ttl) {
        return g_cached;
      }
    }
    auto fresh = scan();
    {
      std::lock_guard<std::mutex> lk {g_cache_mtx};
      g_cached      = fresh;
      g_cached_at   = std::chrono::steady_clock::now();
      g_cache_valid = true;
      return g_cached;
    }
  }

  void invalidate_cache() {
    std::lock_guard<std::mutex> lk {g_cache_mtx};
    g_cached.reset();
    g_cache_valid = false;
  }

}  // namespace viple::steam

#endif  // _WIN32
