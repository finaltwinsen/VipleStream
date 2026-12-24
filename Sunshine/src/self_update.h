/**
 * @file src/self_update.h
 * @brief VipleStream §SELF-UPDATE — host 端自我更新（常駐圖示選單 + CLI）。
 *
 * 兩段式：第一次「Check for updates...」只查版本（免 GitHub API 配額的 HEAD 302），
 * 有新版就把選單換成「Install update vX.Y.Z」並記住 pending；第二次點才下載＋安裝。
 * 串流進行中拒絕安裝。
 *
 * 安裝前必做：GET /releases/tags/vX 一次取本平台 asset 的 sha256 digest 與大小，
 * 下載後比對；拿不到 digest（API 配額／缺欄位）一律拒絕安裝（fail closed）。
 * 雜湊也會交給平台腳本在解壓／安裝前再驗一次。Windows 提權前後各再驗一次腳本與
 * zip 的 sha256；提權後的腳本先把兩者複製到 <install>\config\update\elevated-*
 * （只有 Admin/SYSTEM 可寫，一般使用者寫不到）再對複本驗，避免提權前後被換掉。
 *
 * 套用（apply）：
 *   Windows：內嵌 PowerShell 腳本寫到 <install>\config\update\（Program Files 只有
 *   Admin/SYSTEM 可寫；standalone 且不可寫時退到 %LOCALAPPDATA%），以 breakaway 行程執行。
 *   service 模式：Stop-Service（逾時強殺、確認 Stopped 才動檔）→ 兩段式 rename .old
 *   再覆蓋、失敗回滾 → Start-Service（確認 Running）。standalone：腳本取得管理員權限並
 *   解壓成功後寫 proceed 標記，server 看到標記才退出，腳本再覆蓋、重新啟動。
 *   腳本會寫 phase（starting → replacing → restarting → verifying → done）。C++ 逾時只有明確看到
 *   starting 才結束腳本；已經 replacing 之後（或讀不到狀態）不中途殺掉，留下讓它完成或
 *   回滾，並把 phase 與處置寫進 <appdata>\self_update.timeout。逾時終止時另寫 cancel 檔，
 *   提升後的子行程即使沒被殺掉，也會在換檔前自己停手。服務 ImagePath 若指到自己的
 *   tools\viplestream-svc.exe，更新後會補成加引號的形式（路徑含空白才正確）。
 *   §SELF-UPDATE：NSIS 真正啟動的是 tools\viplestream-svc.exe，zip 只在根目錄放一份。
 *   那個路徑已存在才用套件裡的同名檔換掉，並跟其他項目共用 .old 回滾；服務已停，檔案不會被鎖。
 *   §REVIEW-1223 R9-M1：成功的定義是「新版真的在服務」。動檔案前先試跑新版的 --version；重啟後要從本機
 *   /serverinfo 讀到新版號、而且同一個 server 行程穩定 10 秒（期限 90 秒，行程一直活著就延長到 180 秒）。
 *   做不到就停服務、換回舊檔、重啟舊版，把版號寫進 self_update.bad，自動更新不再裝同一版。確認之前不刪備份。
 *   新版的服務啟動不了也算。啟動之後才中斷（斷電、當機、重開機）的，同一版第二次才寫 self_update.bad（第一次記在 self_update.interrupted）。
 *   self_update.bad 一行 `<版號> <epoch 秒> [start|install]`：start（舊兩欄格式同此）＝新版起不來，
 *   install（Linux helper 回 7）＝這台裝不了、舊版完整保留；自動更新都不再嘗試同一版，手動仍可重試，下一版照常。
 *   更新前舊版就讀不到 /serverinfo（埠被占、設定有問題）時，只要求新行程活得穩；舊版連活都活不穩時
 *   照樣換回舊版，但不寫 self_update.bad。
 *   換檔每一步先寫 self_update.swap，確認新版在服務才刪：在那之前斷電，服務（viplestream-svc）或下一次更新先照它還原。
 *   腳本在確認途中被結束（例如登出）時，新版自己活滿 5 分鐘後把記錄結掉（self_update_swap_win.h）。
 *   換回舊檔時遇到檔案被占用會再試（約 60 秒；server 仍沒在服務就停下來再試三次）。
 *   整段握著 self_update.lock，第二個更新不動任何東西就結束；安裝與解除安裝程式也先看它。
 *   確認之後，解除安裝機碼在且版號非空才寫 DisplayVersion，
 *   避免「新增或移除程式」停在安裝當下的版號，也避免把空白寫進去。
 *   Linux：腳本與 .deb 放 <config>/update（0700、驗 owner）；先 `sudo -n true` 探測，
 *   不行才 pkexec；fork/execvp 不經 shell。安裝前先 apt-get -s install 模擬，不行就不執行真正的安裝、
 *   不停服務、不動舊檔，也不再退回 dpkg -i（dpkg -i 會先拆封才發現相依不足而留下半套）；
 *   沒有 apt 的系統才用 dpkg，且先比對 Depends 與 dpkg --dry-run（舊版 --no-act）。dpkg 狀態已是
 *   半套（iU、iF、iH、iW、it、reinst-required、待移除）時強制 --reinstall／重裝，下一次更新要能修復。
 *   apt-get install 用 --no-remove、鎖逾時、同版或半套時 --reinstall；裝好後試跑一次，起不來就不重啟
 *   （舊版還在記憶體裡服務）。helper 回 7＝安裝前確認這台裝不了，寫 self_update.bad（install）讓自動更新
 *   不再每天重下載同一版（手動可重試、下一版照常）；回 2 是暫時性或安裝失敗，沿用 self_update.tried 的
 *   24 小時紀錄。失敗原因寫進 ~/.config/sunshine/self_update.log、主機 log 的 [VIPLE-UPDATE] 警告，
 *   以及 <config>/self_update.result 的第一行 `FAILED <原因>`（網頁 log 與圖示下次啟動讀得到）。
 *   成功後由使用者身分寫 result 檔、重啟（systemd 會重啟這個行程時直接退出，否則自己重啟自己）。
 *   使用者模式的可攜版由單元外的腳本切換、重啟並確認新版在服務，做不到就切回舊版。
 *   §SELF-UPDATE：背景自動安裝沒有免密碼 sudo 時不跑 pkexec（沒人在座位上會每輪彈密碼框或直接失敗）。
 *   套件下載並核對 sha256 後停在待安裝，選單維持 Install update；已核對過的套件不重抓。
 *   重啟後 tray 讀到 <config>/self_update.result 就跳一次「已更新」或「更新失敗」通知。
 *
 * 背景執行緒可 join：關機路徑呼叫 shutdown() 取消 curl 並 join。
 */
#pragma once

#include <cctype>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace self_update {

  struct release_info {
    std::string version;       ///< 例如 "1.5.276"（不含 v）
    std::string page_url;      ///< release 頁面（由 repo + version 重組）
    std::string asset_name;    ///< 本平台的檔名
    std::string asset_url;     ///< 本平台 asset 的下載 URL
    std::string asset_sha256;  ///< API digest（hex，小寫）；空字串＝未知
    long long asset_size = 0;  ///< API size；0＝未知
    bool asset_listed = false; ///< API 是否列出本平台的 asset
    std::string summary;       ///< §UPDATE-NOTES-TRAY：release 內文的標題行（依介面語系）；空字串＝沒有／拿不到
  };

  /// 本平台的發行檔名。Windows 是 `VipleStream-Server-<version>-windows-x64.zip`，
  /// Linux 是 `VipleStream-Server-<version>-linux-x64.deb`。
  inline std::string preferred_server_asset_name(bool windows, const std::string &version) {
    if (windows) {
      return "VipleStream-Server-" + version + "-windows-x64.zip";
    }
    return "VipleStream-Server-" + version + "-linux-x64.deb";
  }

  /// 在 asset 名稱裡找本平台的那一個。比對是整串相等、大小寫敏感，多一段字（`-debug`、`-evil`）對不上，
  /// 也不看陣列順序。沒有符合的回傳空字串。
  /// §RELEASE-NAMES：Windows 的舊短檔名 `VipleStream-Server-<version>.zip` 2.1.28 起不再比對。這裡選的都是 GitHub 上
  /// 最新的 release，2.1.1 起只有現在的檔名；已安裝的舊版 host 用的是它自己那一版的規則（docs/building.md §3.1）。
  inline std::string choose_server_asset_name(bool windows, const std::string &version,
                                              const std::vector<std::string> &names) {
    const std::string want = preferred_server_asset_name(windows, version);
    for (const auto &name : names) {
      if (name == want) return want;
    }
    return {};
  }

  /// 可攜版 Linux 的發行檔名。dpkg 安裝仍用 `preferred_server_asset_name(false)` 的 `.deb`，兩邊不互相回退。
  inline std::string portable_server_asset_name(const std::string &version) {
    return "VipleStream-Server-" + version + "-linux-x64.tar.zst";
  }

  /// portable 為真只認 `.tar.zst`，為假只認 `.deb`。沒有符合的回傳空字串，不改選另一種。
  inline std::string choose_linux_server_asset_name(bool portable, const std::string &version,
                                                     const std::vector<std::string> &names) {
    const std::string want = portable ? portable_server_asset_name(version) : preferred_server_asset_name(false, version);
    for (const auto &name : names) {
      if (name == want) return want;
    }
    return {};
  }

  /// 版號目錄的一段。字元集與 install.sh 相同：字母數字、`.`、`_`、`+`，不能以 `.` 或 `-` 開頭，也不能含 `..`。
  inline bool portable_version_component_ok(const std::string &version) {
    if (version.empty() || version == "." || version == ".." || version.find("..") != std::string::npos) return false;
    if (version.front() == '.' || version.front() == '-') return false;
    for (unsigned char c : version) {
      if (!(std::isalnum(c) || c == '.' || c == '_' || c == '+')) return false;
    }
    return true;
  }

  enum class linux_install_kind {
    not_portable,
    portable,
  };

  /// 由執行檔路徑判斷安裝方式。不看檔案系統。exe 必須在版號目錄裡面（版號後面至少還有一段）。
  /// `current` 這一段也算可攜版，但 version 留空。home 用來對 `~/.local/opt`，傳錯家目錄就不算那個使用者的安裝。
  struct linux_install_layout {
    linux_install_kind kind = linux_install_kind::not_portable;
    std::string root;
    std::string version;
    bool via_current = false;
  };

  /// 更新裝好之後要重新執行的檔案。不可以用正在執行的那個路徑：它帶舊版號，.deb 升級後已經刪掉、可攜版還留著舊版。
  /// 可攜版是安裝根底下 `current` 指到的那一份，.deb 是固定的 /usr/bin 連結。
  inline std::string linux_restart_executable(linux_install_kind kind, const std::string &root) {
    if (kind == linux_install_kind::portable) {
      return root.empty() ? std::string() : root + "/current/bin/viplestream-server";
    }
    return "/usr/bin/viplestream-server";
  }

  inline linux_install_layout classify_linux_install_path(const std::string &exe, const std::string &home) {
    linux_install_layout layout;
    if (exe.empty() || exe.front() != '/') return layout;
    std::vector<std::string> parts;
    for (std::size_t i = 0; i < exe.size();) {
      if (exe[i] == '/') {
        ++i;
        continue;
      }
      const auto slash = exe.find('/', i);
      parts.push_back(exe.substr(i, slash == std::string::npos ? std::string::npos : slash - i));
      if (slash == std::string::npos) break;
      i = slash + 1;
    }
    for (const auto &part : parts) {
      if (part.empty() || part == "." || part == "..") return layout;
    }

    auto finish = [&](std::size_t version_index, const std::string &root) -> linux_install_layout {
      if (parts.size() < version_index + 2) return {};
      linux_install_layout out;
      out.root = root;
      if (parts[version_index] == "current") {
        out.kind = linux_install_kind::portable;
        out.via_current = true;
        return out;
      }
      if (!portable_version_component_ok(parts[version_index])) return {};
      out.kind = linux_install_kind::portable;
      out.version = parts[version_index];
      return out;
    };

    if (parts.size() >= 4 && parts[0] == "opt" && parts[1] == "viplestream-server") {
      return finish(2, "/opt/viplestream-server");
    }
    if (parts.size() >= 5 && parts[0] == "var" && parts[1] == "opt" && parts[2] == "viplestream-server") {
      return finish(3, "/var/opt/viplestream-server");
    }
    if (!home.empty() && home.front() == '/') {
      std::vector<std::string> home_parts;
      for (std::size_t i = 0; i < home.size();) {
        if (home[i] == '/') {
          ++i;
          continue;
        }
        const auto slash = home.find('/', i);
        home_parts.push_back(home.substr(i, slash == std::string::npos ? std::string::npos : slash - i));
        if (slash == std::string::npos) break;
        i = slash + 1;
      }
      bool home_ok = !home_parts.empty();
      for (const auto &part : home_parts) {
        if (part.empty() || part == "." || part == "..") home_ok = false;
      }
      if (home_ok && parts.size() >= home_parts.size() + 5) {
        bool match = true;
        for (std::size_t i = 0; i < home_parts.size(); ++i) {
          if (parts[i] != home_parts[i]) match = false;
        }
        const auto base = home_parts.size();
        if (match && parts[base] == ".local" && parts[base + 1] == "opt" && parts[base + 2] == "viplestream-server") {
          std::string root = home;
          while (root.size() > 1 && root.back() == '/') root.pop_back();
          root += "/.local/opt/viplestream-server";
          return finish(base + 3, root);
        }
      }
    }
    return layout;
  }

  /// 壓縮檔成員。symlink_target 非空或 hardlink 為真就拒絕（比「指向外面」更嚴，跟 verify_manifest 一致）。
  /// 目錄可以以 `/` 結尾。規則與 layout-common.sh 的 viple_member_name_ok 相同。
  inline bool portable_archive_member_ok(const std::string &name, const std::string &symlink_target, bool hardlink = false) {
    if (hardlink || !symlink_target.empty()) return false;
    if (name.empty() || name.front() == '/' || name.front() == '\\') return false;
    if (name.find('\\') != std::string::npos || name.find('\n') != std::string::npos || name.find('\r') != std::string::npos) {
      return false;
    }
    std::size_t i = 0;
    while (i < name.size()) {
      const auto slash = name.find('/', i);
      const auto comp = name.substr(i, slash == std::string::npos ? std::string::npos : slash - i);
      if (comp.empty() || comp == "." || comp == "..") return false;
      if (comp.front() == '-') return false;  // §REVIEW-1213 U072#3：與 viple_member_name_ok 同步（- 開頭會被工具當選項）
      if (slash == std::string::npos) break;
      i = slash + 1;
      if (i == name.size()) break;
    }
    return true;
  }

  /// 用檔名組 GitHub 下載網址。選到的檔名換了，網址也要換，不能沿用另一個檔的網址。
  inline std::string server_asset_download_url(const std::string &version, const std::string &asset_name) {
    return "https://github.com/finaltwinsen/VipleStream/releases/download/v" + version + "/" + asset_name;
  }

  /// `browser_download_url` 有值就用它。沒有、而且選到的檔名和原先假設的不同時，用選到的檔名重組。
  /// 原先網址是空的就維持空的，避免假 release 被指回 GitHub。
  inline std::string server_asset_url_after_choice(const std::string &version,
                                                   const std::string &previous_name,
                                                   const std::string &previous_url,
                                                   const std::string &chosen_name,
                                                   const std::string &browser_url) {
    if (!browser_url.empty()) return browser_url;
    if (!previous_url.empty() && chosen_name != previous_name) {
      return server_asset_download_url(version, chosen_name);
    }
    return previous_url;
  }

  /// §UPDATE-SUMS（2.1.29）：GitHub API 不能用時（未登入每個對外 IP 每小時 60 次，VPN 共用 IP 常被用光而回 403）
  /// 的 digest 來源。每個 release 附 VipleStream-X.Y.Z-SHA256SUMS.txt（sha256sum 格式），走 github.com 的下載網址，不吃 API 配額。
  inline std::string sha256_sums_name(const std::string &version) {
    return "VipleStream-" + version + "-SHA256SUMS.txt";
  }

  struct sum_entry_t {
    std::string name;
    std::string sha256;  ///< 小寫十六進位
  };

  /// 解析「<64 個小寫十六進位>  <檔名>」（檔名前可有 '*'）。只收 VipleStream- 開頭、只含 [A-Za-z0-9._+-]、不含 ".." 的檔名；
  /// 不合格式的行略過；同一個檔名出現兩次整份不收（回空）。
  inline std::vector<sum_entry_t> parse_sha256_sums(const std::string &text) {
    std::vector<sum_entry_t> out;
    if (text.size() > 64 * 1024) return {};
    std::size_t pos = 0;
    while (pos < text.size()) {
      std::size_t eol = text.find('\n', pos);
      if (eol == std::string::npos) eol = text.size();
      std::string line = text.substr(pos, eol - pos);
      pos = eol + 1;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.size() < 64 + 2 + 12) continue;
      const std::string hex = line.substr(0, 64);
      if (hex.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
      if (line[64] != ' ' || (line[65] != ' ' && line[65] != '*')) continue;
      const std::string name = line.substr(66);
      if (name.rfind("VipleStream-", 0) != 0 || name.find("..") != std::string::npos) continue;
      bool ok = true;
      for (unsigned char c : name) {
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '+' || c == '-')) {
          ok = false;
          break;
        }
      }
      if (!ok) continue;
      for (const auto &e : out) {
        if (e.name == name) return {};
      }
      out.push_back({name, hex});
    }
    return out;
  }

  /// 從本機發行套件檔名解析版號（支援 `-windows-x64.zip`、舊名 `.zip`、`-linux-x64.deb`、`-linux-x64.tar.zst`）。
  /// 檔名格式或版號不合法回傳空字串。
  /// §RELEASE-NAMES：這裡的舊名要留著。它只給 `--self-update <本機檔案>` 用，檔案是下指令的人自己準備的；退回 2.0.417
  /// 以前的版本時手上就是那個檔名，解析不到會變成版號不明，「新增或移除程式」也不會跟著改。
  inline std::string parse_server_package_version(const std::string &filename) {
    static constexpr const char kPrefix[] = "VipleStream-Server-";
    static constexpr std::size_t kPrefixLen = sizeof(kPrefix) - 1;
    if (filename.size() <= kPrefixLen || filename.compare(0, kPrefixLen, kPrefix) != 0) {
      return {};
    }
    static constexpr const char *kSuffixes[] = {
      "-windows-x64.zip",
      "-linux-x64.deb",
      "-linux-x64.tar.zst",
      ".zip",
    };
    std::string ver;
    for (const char *suf : kSuffixes) {
      const std::size_t slen = std::strlen(suf);
      if (filename.size() > kPrefixLen + slen &&
          filename.compare(filename.size() - slen, slen, suf) == 0) {
        ver = filename.substr(kPrefixLen, filename.size() - kPrefixLen - slen);
        break;
      }
    }
    if (ver.empty()) {
      return {};
    }
    int parts = 0;
    std::size_t i = 0;
    while (i < ver.size()) {
      const std::size_t dot = ver.find('.', i);
      const std::size_t end = (dot == std::string::npos) ? ver.size() : dot;
      const std::size_t len = end - i;
      if (len == 0 || len > 9) {
        return {};
      }
      for (std::size_t k = i; k < end; ++k) {
        if (ver[k] < '0' || ver[k] > '9') {
          return {};
        }
      }
      ++parts;
      if (dot == std::string::npos) {
        break;
      }
      i = dot + 1;
      if (i == ver.size()) {
        return {};
      }
    }
    return parts >= 2 ? ver : std::string {};
  }

  enum class state_e {
    idle,
    checking,
    update_available,  ///< pending() 有值，等第二次點擊
    downloading,
    installing,
  };

  /// 進度／結果通知（title, text），可能在背景執行緒被呼叫
  using notify_fn = std::function<void(const std::string &title, const std::string &text)>;
  /// UI 狀態回呼：busy=進行中（選單 disabled）、label=選單該顯示的文字
  using state_fn = std::function<void(bool busy, const std::string &label)>;

  std::optional<int> compare_versions(const std::string &a, const std::string &b);
  std::optional<release_info> query_latest(std::string *error);
  bool fetch_asset_details(release_info &rel, std::string *error);
  bool download_file(const std::string &url, const std::filesystem::path &dest, std::string *error);
  std::string sha256_file(const std::filesystem::path &file);
  bool apply_package(const std::filesystem::path &package, const release_info &rel, bool tray_mode, std::string *error);

  state_e state();
  std::optional<release_info> pending();

  /// 第一段：背景查版本；有新版 → state=update_available + pending。回 false＝忙碌中。
  bool check_async(notify_fn notify, state_fn on_state);
  /// 第二段：背景下載＋驗證＋安裝 pending。回 false＝沒有 pending／忙碌中／串流中。
  /// from_auto：背景排程，不是使用者點選單。Linux 沒有免密碼 sudo 時不能在這條路徑跑 pkexec。
  bool install_pending_async(notify_fn notify, state_fn on_state, std::string *why_not, bool from_auto = false);
  /// 關機：停止自動檢查、取消 curl、join 背景執行緒。
  void shutdown();

  /**
   * @brief §AUTO-UPDATE（2026-11-05）：設定 update_mode 的自動檢查。
   *
   * off：不自動查（常駐圖示仍可手動）。notify：開機 3 分鐘後、之後每 24 小時查一次，有新版就跳一次通知、
   * 選單換成「Install update」。install（預設，2026-11-05 使用者指示）：同上，另外在連續 10 分鐘沒有人串流時自動下載＋驗證＋安裝（安裝會重啟服務）；
   * 同一版裝失敗就不再自動重試，等下一版或手動。檢查走免 API 配額的 HEAD 302，「已是最新」與「查詢失敗」不跳通知。
   * §SELF-UPDATE：Linux 上這條背景路徑沒有免密碼 sudo 時只下載、不 pkexec，否則無人值守會每輪失敗或突然要密碼。
   */
  void start_auto(const std::string &mode);
  /// 常駐圖示建立後登記通知與選單狀態的出口（自動檢查用）；沒有常駐圖示時只寫 log
  void set_ui(notify_fn notify, state_fn on_state);

  std::optional<std::string> take_last_result();

  /// §SELF-UPDATE：`--update-url` 只在這兩個指令的參數裡生效，不寫設定、不讀環境變數，服務背景仍打 GitHub。
  int cli_check_update(int argc, char **argv);
  int cli_self_update(int argc, char **argv);

}  // namespace self_update
