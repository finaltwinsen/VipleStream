/**
 * @file src/platform/windows/vr_win_guard_ops.cpp
 * @brief 異色瞳守護的真正副作用：HKLM（64 位元檢視）、使用者地盤的檔案在主控台使用者的模擬身分下、server 地盤以 SYSTEM。
 *
 * 安全重點（細節見 vr_win_guard.h 的 safefs 註解）：
 *   - zone=user（%LOCALAPPDATA%、Steam 遊戲資料夾）一律在使用者模擬身分下呼叫 safefs：就算目錄或檔案被換成 junction／連結，
 *     效果也只有使用者自己的權限，不會變成 SYSTEM 寫入任意位置。沒有主控台使用者就不做（回 no_user，標記檔留著下次再試）。
 *   - 讀使用者檔沿用 vr_platform_win.cpp 的 read_user_file（同一套 reparse／最終路徑／大小上限檢查）。
 *   - 路徑一律要是本機磁碟（local_drive_path）：不讓 SYSTEM 或使用者模擬身分對外發 SMB 驗證。
 *   - 登錄只動 HKLM 的兩個固定機碼，以 SYSTEM 寫（使用者沒有 HKLM 寫入權）。
 */
// standard includes
#include <memory>
#include <vector>

// lib includes（logging 拉進 boost，要在 Windows.h 之前）
#include "src/logging.h"

// platform includes
#include <Windows.h>

// local includes
#include "utf_utils.h"
#include "vr_win_guard.h"
#include "vr_win_user.h"

namespace fs = std::filesystem;

namespace platf::win_vr {

  namespace {
    namespace wu = vr::platform::win_user;

    struct hkey_t {
      HKEY h = nullptr;

      hkey_t() = default;
      hkey_t(const hkey_t &) = delete;
      hkey_t &operator=(const hkey_t &) = delete;

      ~hkey_t() {
        if (h) {
          RegCloseKey(h);
        }
      }
    };

    std::wstring w(const std::string &s) {
      return utf_utils::from_utf8(s);
    }

    void set_why(std::string *why, const std::string &s) {
      if (why) {
        *why = s;
      }
    }

    class system_ops_t final: public guard_ops_t {
    public:
      reg_value_t reg_get(const std::string &key, const std::string &value) override {
        reg_value_t v;
        hkey_t k;
        // §REVIEW-1215 SV-R019：只有機碼確實不存在才回 absent；權限不足等其他開機碼失敗要回 other，
        // 避免切換時把原本有值誤記成沒有、還原時把使用者的值刪掉。
        const LSTATUS open_st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, w(key).c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k.h);
        if (open_st == ERROR_FILE_NOT_FOUND || open_st == ERROR_PATH_NOT_FOUND) {
          return v;  // absent
        }
        if (open_st != ERROR_SUCCESS) {
          v.kind = reg_value_t::kind_e::other;
          return v;
        }
        const std::wstring name = w(value);
        DWORD type = 0, bytes = 0;
        const LSTATUS st = RegQueryValueExW(k.h, name.c_str(), nullptr, &type, nullptr, &bytes);
        if (st == ERROR_FILE_NOT_FOUND) {
          return v;
        }
        if (st != ERROR_SUCCESS) {
          v.kind = reg_value_t::kind_e::other;
          return v;
        }
        if (type == REG_DWORD && bytes == sizeof(DWORD)) {
          DWORD d = 0;
          if (RegQueryValueExW(k.h, name.c_str(), nullptr, &type, reinterpret_cast<BYTE *>(&d), &bytes) == ERROR_SUCCESS) {
            v.kind = reg_value_t::kind_e::dword;
            v.dword = d;
            return v;
          }
        } else if ((type == REG_SZ || type == REG_EXPAND_SZ) && bytes <= (1u << 20)) {
          std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1, L'\0');
          DWORD got = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
          if (RegQueryValueExW(k.h, name.c_str(), nullptr, &type, reinterpret_cast<BYTE *>(buf.data()), &got) == ERROR_SUCCESS) {
            // 不展開 REG_EXPAND_SZ：原樣記下、原樣寫回
            std::wstring s(buf.data(), wcsnlen(buf.data(), got / sizeof(wchar_t)));
            v.kind = type == REG_SZ ? reg_value_t::kind_e::sz : reg_value_t::kind_e::expand_sz;
            v.sz = utf_utils::to_utf8(s);
            return v;
          }
        }
        v.kind = reg_value_t::kind_e::other;
        return v;
      }

      bool reg_key_exists(const std::string &key) override {
        hkey_t k;
        return RegOpenKeyExW(HKEY_LOCAL_MACHINE, w(key).c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k.h) == ERROR_SUCCESS;
      }

      bool reg_set(const std::string &key, const std::string &value, const reg_value_t &v, std::string *why) override {
        hkey_t k;
        LSTATUS st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, w(key).c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k.h, nullptr);
        if (st != ERROR_SUCCESS) {
          set_why(why, "create key err=" + std::to_string(st));
          return false;
        }
        const std::wstring name = w(value);
        if (v.kind == reg_value_t::kind_e::dword) {
          const DWORD d = v.dword;
          st = RegSetValueExW(k.h, name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE *>(&d), sizeof(d));
        } else if (v.kind == reg_value_t::kind_e::sz || v.kind == reg_value_t::kind_e::expand_sz) {
          const std::wstring data = w(v.sz);
          st = RegSetValueExW(k.h, name.c_str(), 0, v.kind == reg_value_t::kind_e::sz ? REG_SZ : REG_EXPAND_SZ, reinterpret_cast<const BYTE *>(data.c_str()), static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t)));
        } else {
          set_why(why, "unsupported value type");
          return false;
        }
        if (st != ERROR_SUCCESS) {
          set_why(why, "set value err=" + std::to_string(st));
          return false;
        }
        return true;
      }

      bool reg_delete_value(const std::string &key, const std::string &value, std::string *why) override {
        hkey_t k;
        LSTATUS st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, w(key).c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k.h);
        if (st == ERROR_FILE_NOT_FOUND) {
          return true;
        }
        if (st != ERROR_SUCCESS) {
          set_why(why, "open key err=" + std::to_string(st));
          return false;
        }
        st = RegDeleteValueW(k.h, w(value).c_str());
        if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND) {
          set_why(why, "delete value err=" + std::to_string(st));
          return false;
        }
        return true;
      }

      bool reg_delete_key_if_empty(const std::string &key) override {
        DWORD subkeys = 1, values = 1;
        {
          hkey_t k;
          if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, w(key).c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k.h) != ERROR_SUCCESS ||
              RegQueryInfoKeyW(k.h, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            return false;
          }
        }
        if (subkeys != 0 || values != 0) {
          return false;
        }
        return RegDeleteKeyExW(HKEY_LOCAL_MACHINE, w(key).c_str(), KEY_WOW64_64KEY, 0) == ERROR_SUCCESS;
      }

      // ── 檔案 ──────────────────────────────────────────────────────────

      io_e read_file(zone_e z, const fs::path &p, size_t cap, std::string &out, std::string *why) override {
        if (!wu::local_drive_path(p.wstring())) {
          set_why(why, "not a local drive path");
          return io_e::unsafe;
        }
        if (z == zone_e::server) {
          return safefs::read(p, cap, out, why);
        }
        if (wu::console_user_sid().empty()) {
          return io_e::no_user;
        }
        switch (wu::read_console_user_file(p, cap, out)) {
          case wu::read_e::ok:
            return io_e::ok;
          case wu::read_e::missing:
            return io_e::missing;
          case wu::read_e::unsafe:
            set_why(why, "reparse point or path resolves elsewhere");
            return io_e::unsafe;
          case wu::read_e::too_big:
            return io_e::too_big;
          default:
            return io_e::failed;
        }
      }

      io_e write_file(zone_e z, const fs::path &p, const std::string &data, std::string *why) override {
        return run(z, p, why, [&]() {
          return safefs::write_replace(p, data, why);
        });
      }

      io_e create_new_file(zone_e z, const fs::path &p, const std::string &data, std::string *why) override {
        return run(z, p, why, [&]() {
          return safefs::create_new(p, data, why);
        });
      }

      io_e remove_file_if(zone_e z, const fs::path &p, size_t cap, const std::function<bool(const std::string &)> &match, std::string *why) override {
        return run(z, p, why, [&]() {
          return safefs::remove_if(p, cap, match, why);
        });
      }

      io_e stat(zone_e z, const fs::path &p) override {
        return run(z, p, nullptr, [&]() {
          return safefs::stat(p);
        });
      }

      io_e create_dir(zone_e z, const fs::path &p, std::string *why) override {
        return run(z, p, why, [&]() {
          return safefs::create_dir(p, why);
        });
      }

      io_e remove_dir_if_empty(zone_e z, const fs::path &p) override {
        return run(z, p, nullptr, [&]() {
          return safefs::remove_dir_if_empty(p);
        });
      }

      std::optional<fs::path> user_local_appdata() override {
        return wu::local_appdata();
      }

      std::string user_sid() override {
        return utf_utils::to_utf8(wu::console_user_sid());
      }

      void log(bool warn, const std::string &msg) override {
        if (warn) {
          BOOST_LOG(warning) << msg;
        } else {
          BOOST_LOG(info) << msg;
        }
      }

    private:
      /// server 地盤以 SYSTEM 直接做；使用者地盤只在使用者模擬身分下做（沒有使用者就不做）
      template<class F>
      io_e run(zone_e z, const fs::path &p, std::string *why, F &&fn) {
        if (!wu::local_drive_path(p.wstring())) {
          set_why(why, "not a local drive path");
          return io_e::unsafe;
        }
        if (z == zone_e::server) {
          return fn();
        }
        io_e r = io_e::no_user;
        if (!wu::run_as_console_user([&]() {
              r = fn();
            })) {
          set_why(why, "no console user to impersonate");
          return io_e::no_user;
        }
        return r;
      }
    };
  }  // namespace

  std::unique_ptr<guard_ops_t> make_system_guard_ops() {
    return std::make_unique<system_ops_t>();
  }

  oddeye_guard_paths_t oddeye_guard_system_paths() {
    // 不可放 config\steamvr\guard\：那邊既有的 SteamVR guard 會把目錄裡任何 .json 都當成它的標記檔
    const fs::path root = vr::platform::win_user::server_install_dir() / L"config" / L"oddeye";
    return {root / L"oddeye_guard.json", root / L"layer"};
  }

  bool oddeye_guard_prepare_dirs(const oddeye_guard_paths_t &paths, std::string *why) {
    for (const fs::path &d : {paths.marker.parent_path(), paths.layer_manifest_dir}) {
      if (d.empty()) {
        continue;
      }
      if (auto bad = wu::make_protected_dir(d)) {
        set_why(why, "protected dir " + path_u8(d.filename()) + ": " + *bad);
        return false;
      }
    }
    return true;
  }

}  // namespace platf::win_vr
