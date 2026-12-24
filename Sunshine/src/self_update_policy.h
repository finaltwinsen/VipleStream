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

  /// 自動安裝失敗後，同一版至少隔這麼久才再自動試一次
  constexpr std::int64_t auto_retry_seconds = 24 * 60 * 60;

  /**
   * @brief Windows 更新腳本的結束碼裡，只看數字與 log 尾巴不容易懂的那幾個，給使用者看的一句話。其他回空字串。
   *
   * §REVIEW-1223 R9-M1／L2：9＝另一個更新正在進行（log 尾巴是那一個寫的，不能當原因），10＝新版在這台開不起來。
   */
  constexpr std::string_view windows_updater_exit_text(unsigned long code) {
    switch (code) {
      case 9:
        return "another update is already in progress; nothing was changed";
      case 10:
        return "the new version does not start on this PC; nothing was changed";
      default:
        return {};
    }
  }

  /**
   * @brief 換檔記錄（Windows 的 self_update.swap）的內容要不要拿來還原。給服務程式決定要不要叫還原腳本；細節由腳本再判斷。
   *
   * §REVIEW-1223 R9-L1：一行一步。S＝不必還原；後面又出現 U＝之後還是決定要還原。空的＝沒有記錄。
   */
  constexpr bool swap_record_needs_restore(std::string_view text) {
    if (text.empty()) {
      return false;
    }
    const auto keep = text.rfind("\nS\t");
    return keep == std::string_view::npos || text.find("\nU\t", keep) != std::string_view::npos;
  }

  /**
   * @brief 換檔記錄還要還原，但正在跑的（版號 running）就是記錄裡那個新版：可以補上「不必還原」了。
   *
   * §REVIEW-1224 M1#6：T <版號> <新版自己報的版號>＝檔案全部放好、開始啟動新版。沒有這一行（換到一半就中斷）、
   * 之後決定要換回去（U）、或正在跑的是別的版本，都不可以補：那份記錄還有用。
   */
  constexpr bool swap_record_confirmed_by(std::string_view text, std::string_view running) {
    if (running.empty() || !swap_record_needs_restore(text)) {
      return false;
    }
    const auto started = text.rfind("\nT\t");
    if (started == std::string_view::npos || text.find("\nU\t", started) != std::string_view::npos) {
      return false;
    }
    std::string_view line = text.substr(started + 3);
    const auto eol = line.find('\n');
    if (eol == std::string_view::npos) {
      return false;  // 寫到一半
    }
    line = line.substr(0, eol);
    const auto tab = line.find('\t');
    return tab != std::string_view::npos && line.substr(tab + 1) == running;
  }

  /// 這一版是不是「在這台裝不了或起不來」的那一版（紀錄第一欄）
  constexpr bool is_bad_version(std::string_view bad_version, std::string_view target) {
    return !bad_version.empty() && bad_version == target;
  }

  /// self_update.bad 第三欄的原因：start＝裝好但新版起不來（舊格式兩欄也當這個）、
  /// install＝這台裝不了（相依不滿足等，安裝前就被擋下、舊版保留）。舊版只讀第一欄，照樣相容。
  enum class bad_reason_e {
    start,
    install,
  };

  struct bad_version_record_t {
    std::string version;  ///< 空字串＝沒有紀錄
    bad_reason_e reason = bad_reason_e::start;
  };

  inline const char *bad_reason_text(bad_reason_e reason) {
    return reason == bad_reason_e::install ? "install" : "start";
  }

  /// 解析 `self_update.bad` 的一行：`<版號> <epoch 秒> [start|install]`。只認第一欄版號；第三欄不認得就當 start。
  inline bad_version_record_t parse_bad_version_record(std::string_view line) {
    auto next_token = [](std::string_view &rest) -> std::string_view {
      while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '\r' || rest.front() == '\n')) {
        rest.remove_prefix(1);
      }
      std::size_t n = 0;
      while (n < rest.size() && rest[n] != ' ' && rest[n] != '\t' && rest[n] != '\r' && rest[n] != '\n') {
        ++n;
      }
      const std::string_view tok = rest.substr(0, n);
      rest.remove_prefix(n);
      return tok;
    };
    bad_version_record_t out;
    std::string_view rest(line);
    const std::string_view version = next_token(rest);
    if (version.empty()) {
      return out;
    }
    out.version.assign(version.data(), version.size());
    (void) next_token(rest);  // epoch
    const std::string_view reason = next_token(rest);
    if (reason == "install") {
      out.reason = bad_reason_e::install;
    }
    return out;
  }

  /// 寫回 `self_update.bad` 的一行（不含換行）。版號含空白時只取到第一個空白，避免多出欄位。
  inline std::string format_bad_version_record(std::string_view version, bad_reason_e reason, std::int64_t epoch) {
    std::size_t n = 0;
    while (n < version.size() && version[n] != ' ' && version[n] != '\t' && version[n] != '\r' && version[n] != '\n') {
      ++n;
    }
    if (n == 0) {
      return {};
    }
    std::string out;
    out.reserve(n + 32);
    out.append(version.data(), n);
    out.push_back(' ');
    out += std::to_string(epoch);
    out.push_back(' ');
    out += bad_reason_text(reason);
    return out;
  }

  /// 更新 helper 的結束碼分類（self_update-helper.sh 檔頭）。7 是安裝前確認這台裝不了、
  /// 沒動到舊檔；2 是安裝失敗（可能暫時性）；5 是 .deb 裝好但新版起不來。
  enum class linux_helper_exit_e {
    ok,
    failed,
    interrupted,
    rejected,
    installed_not_starting,
    rolled_back,
    rolled_back_not_stable,
    cannot_install,
    unknown,
  };

  constexpr linux_helper_exit_e linux_helper_exit(int code) {
    switch (code) {
      case 0:
        return linux_helper_exit_e::ok;
      case 2:
        return linux_helper_exit_e::failed;
      case 3:
        return linux_helper_exit_e::interrupted;
      case 4:
        return linux_helper_exit_e::rejected;
      case 5:
        return linux_helper_exit_e::installed_not_starting;
      case 6:
        return linux_helper_exit_e::rolled_back_not_stable;
      case 7:
        return linux_helper_exit_e::cannot_install;
      default:
        return linux_helper_exit_e::unknown;
    }
  }

  /// 可攜版 `--portable-managed` 子行程在 server 關機時留著自己做完的特殊結束碼。
  constexpr int managed_helper_handed_off = -2;

  /**
   * @brief 可攜版 `--portable-managed` 子行程非 0 結束時，server 要不要補寫 self_update.result。
   *
   * helper 只在走到重啟服務（viple_maybe_restart／viple_restart_previous）時自己寫結果：
   * 0＝成功已寫版號；-2＝交接給腳本；6＝重啟失敗但舊版本來不穩，已寫 FAILED。
   * 其他非 0 都是重啟前就失敗（驗證、解壓、試跑、切換、中斷、fork 失敗等），helper 不寫，
   * 還活著的 server 要補寫 FAILED（與一般 Linux 路徑的 failed 分類一致）。
   */
  constexpr bool managed_helper_failure_needs_result(int rc) {
    return rc != 0 && rc != managed_helper_handed_off && rc != 6;
  }

  /// 從 helper 的 log 尾巴挑最後一個非空行（helper 把失敗原因寫在最後一行），去掉 CR 與前後空白，
  /// 太長就截斷（max_len 含 "..."）。給失敗通知、主機 log 與 self_update.result 的第一行用。
  inline std::string last_nonempty_line(std::string_view text, std::size_t max_len = 300) {
    std::string out;
    while (!text.empty()) {
      const std::size_t eol = text.find('\n');
      std::string_view line = eol == std::string_view::npos ? text : text.substr(0, eol);
      text = eol == std::string_view::npos ? std::string_view {} : text.substr(eol + 1);
      while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
        line.remove_prefix(1);
      }
      while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.remove_suffix(1);
      }
      if (!line.empty()) {
        out.assign(line.data(), line.size());
      }
    }
    if (max_len == 0) {
      return {};
    }
    if (out.size() > max_len) {
      if (max_len <= 3) {
        out.resize(max_len);
      }
      else {
        out.resize(max_len - 3);
        out += "...";
      }
    }
    return out;
  }

  /**
   * @brief 更新目錄裡的這個檔是不是自家的舊套件（可以刪）。
   *
   * 整個檔名都要對上 `VipleStream-Server-<數字與點>-<平台>.<副檔名>`；keep（這一次要用的）除外。
   * 使用者放在同一個目錄的其他檔不碰。
   */
  constexpr bool is_stale_server_package(std::string_view name, std::string_view keep) {
    constexpr std::string_view kPrefix = "VipleStream-Server-";
    if (name == keep || !name.starts_with(kPrefix)) {
      return false;
    }
    std::string_view rest = name.substr(kPrefix.size());
    bool suffix_ok = false;
    for (const std::string_view suffix : {std::string_view("-windows-x64.zip"), std::string_view("-linux-x64.deb"), std::string_view("-linux-x64.tar.zst")}) {
      if (rest.ends_with(suffix)) {
        rest.remove_suffix(suffix.size());
        suffix_ok = true;
        break;
      }
    }
    if (!suffix_ok || rest.empty() || rest.front() == '.' || rest.back() == '.') {
      return false;
    }
    for (const char c : rest) {
      if (!(c >= '0' && c <= '9') && c != '.') {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 上一次自動安裝的紀錄（版號＋時間）允不允許現在再自動安裝 target。
   *
   * 換版要先停服務，失敗後是新的行程起來，只記在記憶體會忘掉，變成每十幾分鐘停一次服務。
   * 時鐘被調回去（紀錄在未來）當成沒有紀錄，不可以因此永遠不更新。
   * §REVIEW-1223 R9-M1：bad_version 是「在這台裝不了或起不來、已經換回舊版」的那一版，不論過多久都不再自動裝，等下一版或使用者自己按。
   */
  constexpr bool auto_install_allowed(std::string_view tried_version, std::int64_t tried_at, std::string_view target, std::int64_t now,
                                      std::string_view bad_version = {}) {
    if (is_bad_version(bad_version, target)) {
      return false;
    }
    if (tried_version.empty() || tried_version != target) {
      return true;
    }
    return tried_at <= 0 || tried_at > now || now - tried_at >= auto_retry_seconds;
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

  struct systemd_unit_t {
    std::string name;  ///< 空字串＝不在服務單元裡
    bool user = false; ///< 使用者的 systemd（user@UID.service 底下）
  };

  /**
   * @brief 從 /proc/self/cgroup 的內容找出自己所在的服務單元。
   *
   * 只認「路徑最後一段是 .service」：從終端機或桌面選單開的程式落在 .scope，不算。
   * cgroup v2 是 `0::<路徑>`；v1 與混合模式看 `name=systemd` 那一行。單元名稱含不該有的字元一律當成不在單元裡。
   */
  inline systemd_unit_t systemd_unit_from_cgroup(std::string_view text) {
    systemd_unit_t out;
    while (!text.empty()) {
      const std::size_t eol = text.find('\n');
      std::string_view line = text.substr(0, eol);
      text = eol == std::string_view::npos ? std::string_view {} : text.substr(eol + 1);
      std::string_view path;
      if (line.starts_with("0::")) {
        path = line.substr(3);
      }
      else if (const std::size_t at = line.find(":name=systemd:"); at != std::string_view::npos) {
        path = line.substr(at + 14);
      }
      const std::size_t slash = path.rfind('/');
      if (slash == std::string_view::npos) {
        continue;
      }
      const std::string_view leaf = path.substr(slash + 1);
      if (leaf.size() <= 8 || leaf.front() == '-' || !leaf.ends_with(".service")) {
        continue;
      }
      bool ok = true;
      for (const char c : leaf) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && std::string_view(":-_.\\@").find(c) == std::string_view::npos) {
          ok = false;
          break;
        }
      }
      if (!ok) {
        continue;
      }
      out.name = std::string(leaf);
      out.user = path.substr(0, slash).find("/user@") != std::string_view::npos;
      return out;
    }
    return out;
  }

  /// `systemctl show -p MainPID -p Restart` 的輸出：pid 是主行程，而且正常結束（結束碼 0）也會被重啟
  constexpr bool systemd_restarts_main_pid(std::string_view show_output, long pid) {
    long main_pid = 0;
    bool restarts = false;
    while (!show_output.empty()) {
      const std::size_t eol = show_output.find('\n');
      std::string_view line = show_output.substr(0, eol);
      show_output = eol == std::string_view::npos ? std::string_view {} : show_output.substr(eol + 1);
      if (line.starts_with("MainPID=")) {
        main_pid = 0;
        for (const char c : line.substr(8)) {
          if (c < '0' || c > '9' || main_pid > 1000000000L) {
            return false;
          }
          main_pid = main_pid * 10 + (c - '0');
        }
      }
      else if (line == "Restart=always" || line == "Restart=on-success") {
        restarts = true;
      }
    }
    return pid > 0 && main_pid == pid && restarts;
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

  /// 是否為自我更新就地替換 vr\ 時留下的備份檔名。
  /// 實際格式為 `<檔名>.old-<時間戳>`，後面可有 `-<n>`、`-rb`（回滾讓開的新檔）或 `-rb-<n>`。
  inline bool is_vr_old_backup_name(std::string_view filename) {
    const std::string base = detail::ascii_lower(detail::leaf_name(filename));
    constexpr std::string_view kMarker = ".old-";
    const std::size_t pos = base.rfind(kMarker);
    if (pos == std::string_view::npos || pos == 0) {
      return false;
    }
    auto all_digits = [](std::string_view s) {
      if (s.empty()) {
        return false;
      }
      for (char c : s) {
        if (c < '0' || c > '9') {
          return false;
        }
      }
      return true;
    };
    std::string_view rest(base);
    rest.remove_prefix(pos + kMarker.size());
    if (rest.empty()) {
      return false;
    }
    const std::size_t first_dash = rest.find('-');
    const std::string_view timestamp = first_dash == std::string_view::npos ? rest : rest.substr(0, first_dash);
    if (!all_digits(timestamp)) {
      return false;
    }
    if (first_dash == std::string_view::npos) {
      return true;
    }
    rest.remove_prefix(first_dash + 1);
    if (rest.empty()) {
      return false;
    }
    bool seen_n = false;
    bool seen_rb = false;
    while (!rest.empty()) {
      const std::size_t dash = rest.find('-');
      const std::string_view token = dash == std::string_view::npos ? rest : rest.substr(0, dash);
      if (token.empty()) {
        return false;
      }
      if (token == "rb") {
        if (seen_rb) {
          return false;
        }
        seen_rb = true;
      }
      else if (all_digits(token)) {
        if (seen_n) {
          return false;
        }
        seen_n = true;
      }
      else {
        return false;
      }
      if (dash == std::string_view::npos) {
        break;
      }
      rest.remove_prefix(dash + 1);
      if (rest.empty()) {
        return false;
      }
    }
    return true;
  }

  /// 將行程名稱或完整路徑正規化為小寫主檔名（去掉路徑與 .exe）
  inline std::string normalize_process_stem(std::string_view raw) {
    std::string stem = detail::ascii_lower(detail::leaf_name(detail::trim_ascii_ws(raw)));
    if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".exe") == 0) {
      stem.resize(stem.size() - 4);
    }
    return stem;
  }

  /// 正規化 Windows 路徑：去空白與外層引號、斜線轉反斜線、處理 . 與 ..、去尾端分隔線。
  inline std::string normalize_windows_path(std::string_view raw) {
    std::string s(detail::trim_ascii_ws(raw));
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
      s = s.substr(1, s.size() - 2);
    }
    if (s.empty()) {
      return {};
    }
    for (char &c : s) {
      if (c == '/') {
        c = '\\';
      }
    }
    const bool unc = s.size() >= 2 && s[0] == '\\' && s[1] == '\\';
    std::string prefix;
    std::size_t i = 0;
    if (unc) {
      prefix = "\\\\";
      i = 2;
    }
    else if (s.size() >= 2 && s[1] == ':' &&
             ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) {
      prefix = s.substr(0, 2);
      i = 2;
    }
    else if (!s.empty() && s[0] == '\\') {
      prefix = "\\";
      i = 1;
    }
    std::vector<std::string> parts;
    while (i < s.size()) {
      while (i < s.size() && s[i] == '\\') {
        ++i;
      }
      if (i >= s.size()) {
        break;
      }
      std::size_t j = i;
      while (j < s.size() && s[j] != '\\') {
        ++j;
      }
      std::string part = s.substr(i, j - i);
      if (part == ".") {
        // 略過
      }
      else if (part == "..") {
        if (!parts.empty()) {
          parts.pop_back();
        }
      }
      else if (!part.empty()) {
        parts.push_back(std::move(part));
      }
      i = j;
    }
    std::string out = prefix;
    if (!prefix.empty() && prefix != "\\" && prefix != "\\\\") {
      for (const auto &part : parts) {
        out.push_back('\\');
        out += part;
      }
      if (parts.empty()) {
        out.push_back('\\');
      }
      return out;
    }
    for (std::size_t k = 0; k < parts.size(); ++k) {
      if (k > 0) {
        out.push_back('\\');
      }
      out += parts[k];
    }
    return out;
  }

  /// path 是否在 directory 底下：兩邊先正規化、不分大小寫、且必須比到目錄邊界（Steam2 不算 Steam）。
  inline bool is_path_under_directory(std::string_view path, std::string_view directory) {
    const std::string p = detail::ascii_lower(normalize_windows_path(path));
    const std::string d = detail::ascii_lower(normalize_windows_path(directory));
    if (p.empty() || d.empty() || p.size() <= d.size()) {
      return false;
    }
    if (p.compare(0, d.size(), d) != 0) {
      return false;
    }
    if (d.back() == '\\') {
      return true;
    }
    return p[d.size()] == '\\';
  }

  /// 行程名稱本身是否為 Steam 用戶端（還要用路徑確認，見 is_steam_client_process）
  inline bool is_steam_client_process_name(std::string_view process_name) {
    const std::string stem = normalize_process_stem(process_name);
    return stem == "steam" || stem == "steamwebhelper";
  }

  /// Steam 用戶端本身（允許在佔用 VR runtime 時就地改名替換）。
  /// 只有名稱是 steam／steamwebhelper，而且行程 Path 在登錄的 Steam 安裝目錄底下才算；
  /// 讀不到 Path 或沒有 Steam 安裝目錄都算未知，不算 Steam 用戶端。
  inline bool is_steam_client_process(std::string_view process_name, std::string_view process_path,
                                      std::string_view steam_install_dir) {
    return is_steam_client_process_name(process_name) &&
           is_path_under_directory(process_path, steam_install_dir);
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
    replace_in_place,  ///< 正面確認所有佔用者都是 Steam 用戶端：逐檔就地替換
    abort,             ///< SteamVR、VR 遊戲／其他行程、或任何未知佔用者：中止更新
  };

  struct vr_holder_t {
    std::string process_name;
    std::uint32_t pid = 0;
    std::string process_path;  ///< 行程 Path；空字串＝讀不到（未知）
  };

  struct vr_lock_inputs_t {
    bool vr_files_locked = false;
    bool holder_list_available = true;  ///< Restart Manager 佔用者清單查得到；false＝查不到（未知）
    std::vector<vr_holder_t> holders;
    std::string steam_install_dir;  ///< 登錄讀到的 Steam 安裝目錄；空字串＝讀不到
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
   * - 有鎖檔但 Restart Manager 佔用者清單查不到或回空清單 → abort
   * - 佔用者有 SteamVR 核心行程（vrserver／vrcompositor／vrmonitor）→ abort
   * - 有非 Steam 用戶端佔用，或 Steam 名稱行程的 Path 不在 Steam 安裝目錄 → abort
   * - 佔用者名稱或 Path 讀不到（行程已消失、Steam 安裝目錄讀不到）→ abort（未知）
   * - 正面確認全部佔用者都是 Steam 用戶端 → replace_in_place
   */
  inline vr_lock_decision_t decide_vr_lock(const vr_lock_inputs_t &in) {
    if (!in.vr_files_locked) {
      return {vr_lock_action_e::replace_normal, false, "vr files not in use"};
    }
    if (!in.holder_list_available) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use (holder list unavailable, Restart Manager query failed)"
      };
    }
    if (in.holders.empty()) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use (Restart Manager reported no holding process)"
      };
    }

    std::vector<std::string> steamvr;
    std::vector<std::string> non_steam;
    std::vector<std::string> steam;
    std::vector<std::string> unknown;
    for (const vr_holder_t &h : in.holders) {
      const std::string stem = normalize_process_stem(h.process_name);
      std::string label = stem.empty() ? std::string("unknown") : (stem + ".exe");
      if (h.pid != 0) {
        label += " (pid " + std::to_string(h.pid) + ")";
      }
      if (stem.empty()) {
        detail::append_unique(unknown, std::move(label));
      } else if (is_steamvr_process(stem)) {
        detail::append_unique(steamvr, std::move(label));
      } else if (is_steam_client_process_name(stem)) {
        if (h.process_path.empty() || in.steam_install_dir.empty()) {
          detail::append_unique(unknown, std::move(label));
        } else if (is_steam_client_process(stem, h.process_path, in.steam_install_dir)) {
          detail::append_unique(steam, std::move(label));
        } else {
          detail::append_unique(non_steam, std::move(label));
        }
      } else {
        detail::append_unique(non_steam, std::move(label));
      }
    }
    if (!steamvr.empty()) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use by SteamVR (" + detail::join_comma(steamvr) + ")"
      };
    }
    if (!non_steam.empty()) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use by " + detail::join_comma(non_steam)
      };
    }
    if (!unknown.empty()) {
      return {
        vr_lock_action_e::abort,
        false,
        "vr files in use by unknown process(es): " + detail::join_comma(unknown)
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
      vr_lock_action_e::abort,
      false,
      "vr files in use (holder not identified by Restart Manager)"
    };
  }

}  // namespace self_update_policy
