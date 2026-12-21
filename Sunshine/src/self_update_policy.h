/**
 * @file src/self_update_policy.h
 * @brief 主機自我更新的純規則：雜湊比對、Windows 參數加引號、逾時要不要結束腳本。
 *
 * 沒有相依、不碰檔案系統，單元測試在 tests/unit/test_self_update_policy.cpp。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace self_update_policy {

  /// 64 個小寫十六進位字元（API digest 的正規形式）
  constexpr bool sha256_hex_valid(std::string_view value) {
    if (value.size() != 64) {
      return false;
    }
    for (char c : value) {
      const bool digit = c >= '0' && c <= '9';
      const bool lower = c >= 'a' && c <= 'f';
      const bool upper = c >= 'A' && c <= 'F';
      if (!digit && !lower && !upper) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 下載後驗過的雜湊和提權前重算的雜湊一不一樣。
   *
   * 大小寫不敏感（API 給小寫、PowerShell 的 Get-FileHash 也是小寫，但不要靠這個）；
   * 任一格式不合法、或 expected 是空的，一律回 false（fail closed）。
   */
  constexpr bool sha256_hex_matches(std::string_view expected, std::string_view actual) {
    if (!sha256_hex_valid(expected) || !sha256_hex_valid(actual)) {
      return false;
    }
    for (std::size_t i = 0; i < 64; ++i) {
      char a = expected[i];
      char b = actual[i];
      if (a >= 'A' && a <= 'F') a = (char) (a - 'A' + 'a');
      if (b >= 'A' && b <= 'F') b = (char) (b - 'A' + 'a');
      if (a != b) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 把一個 Windows 命令列參數加上引號（CommandLineToArgvW 的規則）。
   *
   * 一律加引號；路徑結尾的反斜線要加倍，否則會把結尾的引號逃逸掉。
   * 服務路徑、更新腳本路徑都走這裡，含空白的路徑才不會被拆成兩個參數。
   */
  inline std::wstring quote_windows_arg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 2);
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
      if (c == L'\\') {
        ++backslashes;
        continue;
      }
      if (c == L'"') {
        out.append(backslashes * 2 + 1, L'\\');
        out.push_back(L'"');
        backslashes = 0;
        continue;
      }
      out.append(backslashes, L'\\');
      backslashes = 0;
      out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
  }

  enum class timeout_action_e {
    terminate,     ///< 腳本還沒開始換檔：可以結束
    leave_running, ///< 已經開始換檔（或狀態不明）：不可以中途殺掉，留給它完成或回滾
  };

  /**
   * @brief 更新腳本逾時時要不要結束它。
   *
   * 腳本一啟動就寫 phase=starting；第一次動服務或檔案之前改成 replacing。
   * 只有明確看到 starting 才可以結束；沒寫、讀不到或任何其他值都當成已經開始換檔，
   * 寧可留著讓它走完回滾，也不要在換檔中途殺掉留下半套檔案。
   */
  constexpr timeout_action_e timeout_action(std::string_view phase) {
    return phase == "starting" ? timeout_action_e::terminate : timeout_action_e::leave_running;
  }

  /// 逾時時要寫進 log 的「已開始換檔」判斷（給呼叫端決定要不要記錄 left running）
  constexpr bool timeout_left_running(std::string_view phase) {
    return timeout_action(phase) == timeout_action_e::leave_running;
  }

  namespace detail {
    constexpr char ascii_lower_char(char c) {
      return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }

    inline std::string ascii_lower(std::string_view s) {
      std::string out;
      out.reserve(s.size());
      for (char c : s) {
        out.push_back(ascii_lower_char(c));
      }
      return out;
    }

    inline std::string_view leaf_name(std::string_view path) {
      const std::size_t pos = path.find_last_of("/\\");
      return pos == std::string_view::npos ? path : path.substr(pos + 1);
    }

    inline std::string_view trim_ascii_ws(std::string_view s) {
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
      }
      return s;
    }

    inline void append_unique(std::vector<std::string> &list, std::string value) {
      for (const std::string &existing : list) {
        if (existing == value) {
          return;
        }
      }
      list.push_back(std::move(value));
    }

    inline std::string join_comma(const std::vector<std::string> &items) {
      std::string out;
      for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
          out += ", ";
        }
        out += items[i];
      }
      return out;
    }
  }  // namespace detail

  /// 是否為自我更新就地替換 vr\ 時留下的備份檔名（`<檔名>.old-<時間戳>`）
  inline bool is_vr_old_backup_name(std::string_view filename) {
    const std::string base = detail::ascii_lower(detail::leaf_name(filename));
    constexpr std::string_view kMarker = ".old-";
    const std::size_t pos = base.rfind(kMarker);
    return pos != std::string_view::npos && pos > 0 && pos + kMarker.size() < base.size();
  }

  /// 將行程名稱或完整路徑正規化為小寫主檔名（去掉路徑與 .exe）
  inline std::string normalize_process_stem(std::string_view raw) {
    std::string stem = detail::ascii_lower(detail::leaf_name(detail::trim_ascii_ws(raw)));
    if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".exe") == 0) {
      stem.resize(stem.size() - 4);
    }
    return stem;
  }

  /// Steam 用戶端本身（允許在佔用 VR runtime 時就地改名替換）
  inline bool is_steam_client_process(std::string_view process_name) {
    const std::string stem = normalize_process_stem(process_name);
    return stem == "steam" || stem == "steamwebhelper";
  }

  /// SteamVR 核心行程（只要在跑就不可替換 VR runtime）
  inline bool is_steamvr_process(std::string_view process_name) {
    const std::string stem = normalize_process_stem(process_name);
    return stem == "vrserver" || stem == "vrcompositor" || stem == "vrmonitor";
  }

  /// 判斷模組路徑是否為我們的 OpenXR runtime 或雙顯卡 Vulkan layer（含就地替換後的 .old-* 名稱）
  inline bool is_vr_runtime_module_name(std::string_view module_path) {
    const std::string leaf = detail::ascii_lower(detail::leaf_name(module_path));
    return leaf == "viple_openxr.dll" ||
           leaf == "vklayer_viple_dualgpu.dll" ||
           leaf.starts_with("viple_openxr.dll.old-") ||
           leaf.starts_with("vklayer_viple_dualgpu.dll.old-");
  }

  enum class vr_lock_action_e {
    replace_normal,    ///< vr\ 沒有檔案被鎖：照舊整目錄改名替換
    replace_in_place,  ///< 只有 Steam 用戶端佔用，或拿不到模組清單且無 SteamVR：逐檔就地替換
    abort,             ///< SteamVR 或 VR 遊戲／其他行程正在使用：中止更新
  };

  struct vr_holder_t {
    std::string process_name;
    std::uint32_t pid = 0;
  };

  struct vr_lock_inputs_t {
    bool vr_files_locked = false;
    bool module_list_available = true;
    std::vector<std::string> running_steamvr;
    std::vector<vr_holder_t> module_holders;
  };

  struct vr_lock_decision_t {
    vr_lock_action_e action = vr_lock_action_e::replace_normal;
    bool held_by_steam_only = false;
    std::string reason;
  };

  /**
   * @brief 依 vr\ 鎖檔狀態與佔用行程，決定要整目錄替換、逐檔就地替換，還是中止更新。
   *
   * 對應 self_update.cpp 內嵌 Windows 更新腳本的 Get-VrLockDecision：
   * - 未被鎖 → replace_normal
   * - 有 SteamVR 核心行程（vrserver／vrcompositor／vrmonitor）在跑 → abort
   * - 有非 Steam 用戶端的行程載入 VR runtime 模組 → abort
   * - 拿不到模組清單且無 SteamVR → replace_in_place（保守放行）
   * - 僅 Steam 用戶端佔用 → replace_in_place（held_by_steam_only=true）
   * - 拿得到模組清單但未找到佔用者且無 SteamVR → replace_in_place（held_by_steam_only=false）
   */
  inline vr_lock_decision_t decide_vr_lock(const vr_lock_inputs_t &in) {
    if (!in.vr_files_locked) {
      return {vr_lock_action_e::replace_normal, false, "vr files not in use"};
    }

    std::vector<std::string> steamvr;
    for (const std::string &name : in.running_steamvr) {
      if (is_steamvr_process(name)) {
        detail::append_unique(steamvr, normalize_process_stem(name));
      }
    }
    if (!steamvr.empty()) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use by SteamVR (" + detail::join_comma(steamvr) + ")"
      };
    }

    std::vector<std::string> non_steam;
    std::vector<std::string> steam;
    for (const vr_holder_t &h : in.module_holders) {
      const std::string stem = normalize_process_stem(h.process_name);
      std::string label = stem.empty() ? std::string("unknown") : (stem + ".exe");
      if (h.pid != 0) {
        label += " (pid " + std::to_string(h.pid) + ")";
      }
      if (!stem.empty() && is_steam_client_process(stem)) {
        detail::append_unique(steam, std::move(label));
      } else {
        detail::append_unique(non_steam, std::move(label));
      }
    }
    if (!non_steam.empty()) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use by " + detail::join_comma(non_steam)
      };
    }

    if (!in.module_list_available) {
      return {
        vr_lock_action_e::replace_in_place,
        false,
        "vr files in use (module list unavailable, no SteamVR running)"
      };
    }
    if (!steam.empty()) {
      return {
        vr_lock_action_e::replace_in_place,
        true,
        "vr files held by the Steam client"
      };
    }
    return {
      vr_lock_action_e::replace_in_place,
      false,
      "vr files in use (holder not in module list, no SteamVR running)"
    };
  }

}  // namespace self_update_policy
