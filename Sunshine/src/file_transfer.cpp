/**
 * @file src/file_transfer.cpp
 * @brief In-stream 雙向檔案傳輸 manager 實作。對應 plan VipleStream §N。
 */

#include "file_transfer.h"

#include "loggable_command.h"
#include "logging.h"
#include "src/utf_utils.h"
#include "utility.h"  // 必須先於 uuid.h — uuid_t::string() 用了 util::hex()

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>

#ifndef _WIN32
  #include <fcntl.h>  // AT_FDCWD（renameat2）
  #include <unistd.h>  // link／unlink
#endif

// Windows 平台 RPC headers（被 shlobj.h 拉進來）會 `#define uuid_t UUID`，
// 把後續對 `uuid_util::uuid_t` 的 namespace-qualified reference 也展開成
// `uuid_util::UUID`，造成 "'uuid_util::UUID' has not been declared" 編譯錯
// 誤。必須在 Windows headers 之後 `#undef uuid_t`，再 include 自家 uuid.h。
#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <shlobj.h>
  #include <windows.h>

  #include "platform/windows/misc.h"  // platf::retrieve_users_token / impersonate_current_user
  #ifdef uuid_t
    #undef uuid_t
  #endif
#endif

#include "crypto.h"  // §XFER-CHUNK：暫存檔名的亂數（RAND_bytes）
#include "uuid.h"

namespace file_transfer {

  namespace {

    constexpr std::chrono::milliseconds k_default_poll_timeout {30000};

    /**
     * 把任意 std::string filename 過濾成「只能是單一檔名」。
     * 拒：ASCII 控制字元、`/`、`\`、`:`、`*`、`?`、`"`、`<`、`>`、`|`、開頭 `.`、`..`、空字串、長度 > 255。
     */
    std::string sanitize_impl(const std::string &raw) {
      if (raw.empty() || raw.size() > 255) {
        return {};
      }
      // 拒絕純點檔名（`.` / `..`），這兩個是 path traversal 經典 marker
      if (raw == "." || raw == "..") {
        return {};
      }
      static constexpr std::string_view forbidden = "/\\:*?\"<>|";
      std::string out;
      out.reserve(raw.size());
      for (unsigned char ch : raw) {
        if (ch < 0x20) {
          return {};  // 任意控制字元包含 NUL 直接拒
        }
        if (forbidden.find(static_cast<char>(ch)) != std::string_view::npos) {
          return {};
        }
        out.push_back(static_cast<char>(ch));
      }
#ifdef _WIN32
      // §XFER-PICK：檔名改由 client 決定（pick_upload），Windows 的保留裝置名（CON、NUL、COM1…，含帶副檔名的形式）
      // 與結尾的點、空白都開不了檔或會被改名，先擋掉
      {
        if (out.back() == '.' || out.back() == ' ') {
          return {};
        }
        std::string stem = out.substr(0, out.find('.'));
        while (!stem.empty() && stem.back() == ' ') {
          stem.pop_back();
        }
        for (auto &c : stem) {
          c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        static constexpr std::string_view reserved[] = {
          "CON", "PRN", "AUX", "NUL",
          "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
          "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
        };
        for (auto r : reserved) {
          if (stem == r) {
            return {};
          }
        }
      }
#endif
      return out;
    }

    /**
     * 在目標目錄找一個尚未存在的檔名（衝突自動加 `-1`、`-2` suffix）。
     */
    std::filesystem::path resolve_collision(const std::filesystem::path &dir,
                                            const std::string &filename) {
      std::error_code ec;  // 查不到（沒有權限、磁碟離線）就當作不存在，留給開檔去失敗
      std::filesystem::path target = dir / filename;
      if (!std::filesystem::exists(target, ec)) {
        return target;
      }
      std::filesystem::path stem = target.stem();
      std::filesystem::path ext = target.extension();
      for (int i = 1; i < 1000; ++i) {
        std::filesystem::path candidate =
            dir / (stem.string() + "-" + std::to_string(i) + ext.string());
        if (!std::filesystem::exists(candidate, ec)) {
          return candidate;
        }
      }
      // Pathological：1000 個都撞名，加 UUID 後綴保證唯一
      return dir / (stem.string() + "-" + uuid_util::uuid_t::generate().string() + ext.string());
    }

    /// 收檔的資料夾與它的主人
    struct receive_folder_t {
      std::filesystem::path path;
      folder_owner_t owner;
    };

    /// §XFER-AS-USER（R002）：用資料夾主人的身分做檔案動作，規則與重現順序在 xfer_as_user.h
    template<class Fn>
    bool as_owner(const folder_owner_t &owner, Fn &&fn) {
      return xfer_as_user::act(
        owner,
        [](const std::shared_ptr<void> &token, auto &&body) {
#ifdef _WIN32
          return !platf::impersonate_current_user(token.get(), body);
#else
          (void) token;  // 只有 Windows 服務會有別人的資料夾
          (void) body;
          return false;
#endif
        },
        std::forward<Fn>(fn)
      );
    }

    /**
     * 建一個新檔並開成串流。同名的已經存在就失敗：名字是剛剛挑的、當時還不存在，這中間冒出來的檔案或連結不可以截斷。
     * 在 as_owner 裡呼叫，所以不寫 log，錯誤碼（Windows＝GetLastError，其他＝errno；0＝成功）交給呼叫端印。
     */
    unsigned long create_new_file(const std::filesystem::path &path, std::ofstream &out) {
#ifdef _WIN32
      // MinGW 的 libstdc++ 用寬字元路徑開檔時不認得 std::ios::noreplace（一律失敗、errno 是 0），所以先以 CREATE_NEW 佔住名字；
      // 不給 FILE_SHARE_DELETE，開成串流之前沒有人能把它換掉
      const HANDLE placed = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (placed == INVALID_HANDLE_VALUE) {
        return GetLastError();
      }
      out.open(path, std::ios::binary | std::ios::trunc);
      const unsigned long err = out.is_open() ? 0 : ERROR_OPEN_FAILED;
      CloseHandle(placed);
      if (err) {
        DeleteFileW(path.c_str());  // 沒開成就不要留一個空檔
      }
      return err;
#else
  #ifdef __cpp_lib_ios_noreplace
      constexpr auto mode = std::ios::binary | std::ios::noreplace;  // 不可以再加 trunc：libstdc++ 沒有這個組合，會一律失敗
  #else
      constexpr auto mode = std::ios::binary | std::ios::trunc;
  #endif
      errno = 0;
      out.open(path, mode);
      return out.is_open() ? 0 : errno ? errno : EIO;
#endif
    }

    /// §XFER-CHUNK：rename_no_replace 的結果
    enum class rename_rc {
      ok,
      exists,  ///< 目的地已經有東西（檔案、資料夾或連結）：重挑名字
      error,
    };

    /**
     * §XFER-CHUNK：把收完的暫存檔改名成目的檔，目的地已經有東西就失敗、絕不蓋掉。
     * resolve_collision 挑名字到改名之間，別的上傳（或使用者）可能剛好用了同一個名字；std::filesystem::rename
     * 在 Linux 會直接覆寫，所以不用它。在 as_owner 裡呼叫，不寫 log。
     */
    rename_rc rename_no_replace(const std::filesystem::path &from, const std::filesystem::path &to) {
#ifdef _WIN32
      // 不帶 MOVEFILE_REPLACE_EXISTING：目的地存在就回 ERROR_ALREADY_EXISTS；不帶 COPY_ALLOWED：暫存檔在同一個資料夾，只會是改名
      if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) {
        return rename_rc::ok;
      }
      const DWORD err = GetLastError();
      return (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) ? rename_rc::exists : rename_rc::error;
#else
  #if defined(__APPLE__) && defined(RENAME_EXCL)
      if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) {
        return rename_rc::ok;
      }
      if (errno == EEXIST) {
        return rename_rc::exists;
      }
      if (errno != ENOTSUP && errno != EINVAL) {
        return rename_rc::error;
      }
  #elif defined(RENAME_NOREPLACE)
      if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
        return rename_rc::ok;
      }
      if (errno == EEXIST) {
        return rename_rc::exists;
      }
      if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP) {  // 只有檔案系統不支援時才往下退
        return rename_rc::error;
      }
  #endif
      // 硬連結不會蓋掉既有的名字；連上了再拿掉暫存名
      if (::link(from.c_str(), to.c_str()) == 0) {
        ::unlink(from.c_str());
        return rename_rc::ok;
      }
      if (errno == EEXIST) {
        return rename_rc::exists;
      }
      // FAT／exFAT 之類不支援硬連結也不支援 RENAME_NOREPLACE：只能先查再改名（中間有極短的空窗）
      std::error_code ec;
      if (std::filesystem::exists(std::filesystem::symlink_status(to, ec))) {
        return rename_rc::exists;
      }
      std::filesystem::rename(from, to, ec);
      return ec ? rename_rc::error : rename_rc::ok;
#endif
    }

    /// §REVIEW-1224 S4-4：檔名與路徑是使用者的內容，info 以上只印副檔名與長度；要對照時開 debug（排入與綁定時各印一次完整路徑）
    std::string log_file(const std::filesystem::path &p) {
      return loggable::file(p.filename().string());
    }

    /// §XFER-CHUNK：log 只印 token 前 8 碼（token 是 /transfer/* 的存取憑證）
    std::string short_token(const std::string &token) {
      return token.size() <= 8 ? token : token.substr(0, 8) + "...";
    }

    // §XFER-LEFTOVER：清殘留的本體在 xfer_chunk.h（純 std::filesystem，單元測試直接跑它）
    using xfer_chunk::leftover_sweep_t;
    using xfer_chunk::sweep_leftover_temps;

    /// §XFER-CHUNK：MB/s（log 用）
    double mb_per_s(std::uint64_t bytes, std::chrono::steady_clock::duration d) {
      const double secs = std::chrono::duration<double>(d).count();
      return secs > 0.0 ? static_cast<double>(bytes) / (1024.0 * 1024.0) / secs : 0.0;
    }

    /**
     * 找收檔的資料夾。Sunshine 以 LocalSystem 服務跑時要放互動使用者的 Downloads（服務自己的在 systemprofile 底下，
     * 使用者看不到）；沒有人登入、或查不到時才退回服務自己的（那裡一般使用者動不了，用服務的身分寫沒有問題）。
     */
    receive_folder_t receive_folder() {
#ifdef _WIN32
      const auto known_folder = [](HANDLE token, DWORD flags) {
        std::filesystem::path out;
        PWSTR path_w = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, flags, token, &path_w))) {
          out = std::filesystem::path(std::wstring(path_w));
        }
        CoTaskMemFree(path_w);
        return out;
      };
      if (platf::is_running_as_system()) {
        if (HANDLE token = platf::retrieve_users_token(false)) {
          folder_owner_t owner {true, std::shared_ptr<void> {token, [](void *h) {
                                                               CloseHandle(h);
                                                             }}};
          // DONT_VERIFY：這裡是服務的身分，只問位置。位置是使用者自己設的，不可以由服務去檢查或建立——
          // 可能指向受保護的地方；在網路磁碟上時服務也連不到，檢查只會失敗、退回服務自己的資料夾
          if (auto path = known_folder(token, KF_FLAG_DONT_VERIFY); !path.empty()) {
            return {std::move(path), std::move(owner)};
          }
          BOOST_LOG(warning) << "[VIPLE-XFER] could not look up the signed-in user's Downloads folder";
        }
      }
      if (auto path = known_folder(nullptr, KF_FLAG_CREATE); !path.empty()) {
        return {std::move(path), {}};
      }
      if (const char *up = std::getenv("USERPROFILE")) {
        return {std::filesystem::path(up) / "Downloads", {}};
      }
      return {};  // 原本最後退到 C:\Downloads：磁碟根目錄下任何人都能先建好一個連結，服務不可以寫進去
#else
      // Linux：XDG_DOWNLOAD_DIR 不一定存在，fallback HOME/Downloads
      if (const char *xdg = std::getenv("XDG_DOWNLOAD_DIR")) {
        if (*xdg) {
          return {std::filesystem::path(xdg), {}};
        }
      }
      if (const char *home = std::getenv("HOME")) {
        return {std::filesystem::path(home) / "Downloads", {}};
      }
      return {std::filesystem::path("/tmp"), {}};
#endif
    }

    /**
     * §XFER-SEND-AS-USER：取得送檔用的身分。行程是 Windows 服務（LocalSystem）時一律標成 signed_in_user=true，
     * 就算目前取不到登入使用者的權杖也不退回服務身分（交給 xfer_as_user::act 拒絕）。非服務行程則維持 self。
     */
    folder_owner_t signed_in_user_owner() {
#ifdef _WIN32
      if (platf::is_running_as_system()) {
        folder_owner_t owner;
        owner.signed_in_user = true;
        if (HANDLE token = platf::retrieve_users_token(false)) {
          owner.token = std::shared_ptr<void> {token, [](void *h) {
                                                 CloseHandle(h);
                                               }};
        }
        return owner;
      }
#endif
      return {};
    }

  }  // namespace

  manager &manager::instance() {
    static manager s;
    return s;
  }

  std::string manager::make_token() {
    // §REVIEW-1219：原本用 uuid_util::uuid_t::generate()，它只拿一個 32 位元的 random_device 值當
    // std::default_random_engine 的種子（libstdc++ 是 minstd_rand0，狀態不到 2^31 種），整個 token 由種子決定，
    // 實際只有約 31 位元、也不是密碼學亂數。token 是 /transfer/* 的存取憑證，改成 16 B 的 RAND_bytes。
    // 取不到亂數時回空字串（不退回可預測的值），queue_* 會放棄這一筆。
    const auto raw = crypto::rand(xfer_chunk::k_token_random_bytes);
    auto token = xfer_chunk::format_token(raw);
    if (token.empty()) {
      BOOST_LOG(error) << "[VIPLE-XFER] make_token: no secure random bytes available, transfer not queued";
    }
    return token;
  }

  std::string manager::sanitize_filename(const std::string &raw) {
    return sanitize_impl(raw);
  }

  std::filesystem::path manager::downloads_dir() {
    return receive_folder().path;
  }

  namespace {
    void init_cmd(command &cmd) {
      cmd.size = 0;
      cmd.chunk_size = 0;
    }
  }

  std::string manager::queue_send_to_client(const std::string &client_uuid,
                                            const std::filesystem::path &local_path) {
    // §XFER-SEND-AS-USER：送檔的存在檢查與取大小也要用登入使用者的身分做，避免服務洩漏使用者無權讀取的檔案資訊
    auto owner = signed_in_user_owner();
    std::error_code ec;
    bool exists = false;
    std::uintmax_t size = 0;
    const bool acted = as_owner(owner, [&]() {
      exists = std::filesystem::exists(local_path, ec);
      if (!ec && exists) {
        size = std::filesystem::file_size(local_path, ec);
      }
    });
    if (!acted) {
      BOOST_LOG(warning) << "[VIPLE-XFER] queue_send_to_client: cannot inspect the file ("
                         << log_file(local_path) << ") as=signed-in user ("
                         << (owner.token ? "impersonation failed" : "no signed-in user token") << ")";
      return {};
    }
    if (ec || !exists) {
      BOOST_LOG(warning) << "[VIPLE-XFER] queue_send_to_client: file_size failed ("
                         << log_file(local_path)
                         << ") as=" << (owner.signed_in_user ? "signed-in user" : "self")
                         << ": " << (ec ? utf_utils::errmsg(ec) : std::string("file does not exist"));
      return {};
    }

    auto token = make_token();
    if (token.empty()) {
      return {};  // §REVIEW-1219：沒有亂數就不排這一筆（呼叫端把空字串當失敗）
    }
    auto t = std::make_shared<transfer>();
    t->token = token;
    t->dir = direction::to_client;
    t->st = state::pending;
    t->local_path = local_path;
    t->display_name = local_path.filename().string();
    t->total_bytes = size;
    t->bytes_done = 0;
    t->client_uuid = client_uuid;
    t->owner = std::move(owner);

    {
      std::lock_guard lk {m_mutex};
      // §N.5.bug — 防衛性 sweep：避免上次 stale pending 沒被 busy() 路徑
      // 觸發過 sweep (例如 tray callback 沒先 check busy() 直接走 queue)。
      sweep_stale_locked();
      m_active.emplace(token, t);
      command cmd;
      init_cmd(cmd);
      cmd.type = command_type::download_to_client;
      cmd.token = token;
      cmd.filename = t->display_name;
      cmd.size = size;
      m_queues[client_uuid].push(std::move(cmd));
    }
    m_cv.notify_all();

    // §REVIEW-1219：token 是傳輸端點的存取憑證，log 只留前 8 碼（log 可能被匿名上傳）
    BOOST_LOG(info) << "[VIPLE-XFER] queued send-to-client token=" << short_token(token)
                    << ' ' << log_file(local_path) << " size=" << size
                    << " as=" << (t->owner.signed_in_user ? "signed-in user" : "self");
    BOOST_LOG(debug) << "[VIPLE-XFER] token=" << short_token(token) << " source=" << local_path.string();
    return token;
  }

  std::string manager::queue_pick_upload(const std::string &client_uuid) {
    // §XFER-PICK：目標檔名、大小都還不知道，等 client 選好檔、POST blob 時由 bind_pick_target 決定
    auto token = make_token();
    if (token.empty()) {
      return {};  // §REVIEW-1219：同 queue_send_to_client
    }
    auto t = std::make_shared<transfer>();
    t->token = token;
    t->dir = direction::from_client;
    t->st = state::pending;
    t->total_bytes = 0;
    t->bytes_done = 0;
    t->pick_mode = true;
    t->client_uuid = client_uuid;

    {
      std::lock_guard lk {m_mutex};
      sweep_stale_locked();
      m_active.emplace(token, t);
      command cmd;
      init_cmd(cmd);
      cmd.type = command_type::pick_upload;
      cmd.token = token;
      cmd.chunk_size = xfer_chunk::k_segment_bytes;  // §XFER-CHUNK：宣告支援分段上傳
      m_queues[client_uuid].push(std::move(cmd));
    }
    m_cv.notify_all();

    BOOST_LOG(info) << "[VIPLE-XFER] queued pick_upload token=" << token.substr(0, 8) << "... client=" << client_uuid;
    return token;
  }

  void manager::ack_picking(const std::string &client_uuid, const std::string &token) {
    std::lock_guard lk {m_mutex};
    auto it = m_active.find(token);
    if (it == m_active.end()) {
      return;
    }
    auto &t = *it->second;
    if (!t.pick_mode || t.pick_bound || t.client_uuid != client_uuid || t.st != state::pending) {
      return;
    }
    t.pick_acked = true;
    t.started_at = std::chrono::steady_clock::now();  // 從選檔視窗開起來的時候重新計時
    BOOST_LOG(info) << "[VIPLE-XFER] pick_upload acked token=" << token.substr(0, 8) << "... (client picker open)";
  }

  pick_bind_result manager::bind_pick_target(const std::string &token,
                                             const std::string &client_uuid,
                                             const std::string &raw_filename,
                                             std::uint64_t size,
                                             std::filesystem::path *out_target) {
    std::lock_guard lk {m_mutex};
    auto it = m_active.find(token);
    if (it == m_active.end()) {
      return pick_bind_result::not_found;
    }
    auto &t = *it->second;
    if (!t.pick_mode || t.pick_bound) {
      return pick_bind_result::not_pick;
    }
    if (t.client_uuid != client_uuid) {
      BOOST_LOG(warning) << "[VIPLE-XFER] bind_pick_target: blob from a different client rejected token="
                         << token.substr(0, 8) << "...";
      return pick_bind_result::wrong_client;
    }
    if (t.cancel_flag.load()) {
      return pick_bind_result::not_pending;
    }
    // sweep_stale 只是為了放掉 busy()：使用者選檔或上傳本體（SimpleWeb 收完整個本體才呼叫 handler）超過上限時
    // 會被標成 failed／stale_pending_timeout。§REVIEW-1215 R002：open_for_receive 只接受 pending，這裡把被 sweep 的那筆復活回 pending。
    const bool swept = (t.st == state::failed && t.error_msg == "stale_pending_timeout");
    if (t.st != state::pending && !swept) {
      return pick_bind_result::not_pending;
    }
    auto sanitized = sanitize_impl(raw_filename);
    if (sanitized.empty()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] bind_pick_target: rejected filename (" << loggable::file(raw_filename) << ')';
      return pick_bind_result::bad_filename;
    }
    // §XFER-AS-USER（R002）：資料夾是誰的就用誰的身分建立與檢查，之後開檔、刪檔也用同一個
    auto folder = receive_folder();
    std::filesystem::path target;
    if (folder.path.empty() || !as_owner(folder.owner, [&]() {
          std::error_code ec;
          std::filesystem::create_directories(folder.path, ec);
          target = resolve_collision(folder.path, sanitized);
        })) {
      BOOST_LOG(warning) << "[VIPLE-XFER] bind_pick_target: cannot use the Downloads folder"
                         << (folder.path.empty() ? " (not found)" : folder.owner.signed_in_user ? " as the signed-in user" : "");
      return pick_bind_result::no_folder;
    }
    t.owner = folder.owner;
    t.pick_name = sanitized;  // §XFER-CHUNK：改名撞到別人時拿它重挑
    t.local_path = target;
    t.display_name = target.filename().string();
    t.total_bytes = size;
    t.pick_bound = true;
    if (swept) {
      t.st = state::pending;
      t.error_msg.clear();
    }
    t.started_at = std::chrono::steady_clock::now();
    if (out_target != nullptr) {
      *out_target = target;
    }
    BOOST_LOG(info) << "[VIPLE-XFER] pick_upload bound token=" << short_token(token) << ' '
                    << log_file(target) << " size=" << size << " as=" << (t.owner.signed_in_user ? "signed-in user" : "self")
                    << (swept ? " (revived after sweep)" : "");
    BOOST_LOG(debug) << "[VIPLE-XFER] token=" << short_token(token) << " target=" << target.string();
    return pick_bind_result::ok;
  }

  void manager::cancel(const std::string &client_uuid, const std::string &token) {
    std::vector<chunk_cleanup_t> cleanups;
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      // §REVIEW-1103：已結束（done／failed）的不再改成 canceled
      if (it != m_active.end() && (it->second->st == state::pending || it->second->st == state::running)) {
        it->second->cancel_flag.store(true);
        it->second->st = state::canceled;
        // §XFER-CHUNK：分段上傳在兩段之間沒有連線，暫存檔要由這裡刪（有段在寫的話由那一段收尾時刪）
        take_chunk_cleanup_locked(*it->second, "canceled", cleanups);
        release_owner_locked(*it->second);
        BOOST_LOG(info) << "[VIPLE-XFER] cancel flagged token=" << short_token(token);
      }
      command cmd;
      init_cmd(cmd);
      cmd.type = command_type::cancel;
      cmd.token = token;
      m_queues[client_uuid].push(std::move(cmd));
    }
    m_cv.notify_all();
    run_chunk_cleanups(cleanups);
  }

  std::optional<command> manager::poll(const std::string &client_uuid,
                                       std::chrono::milliseconds timeout) {
    // timeout == 0 ⇒ 真正的 non-blocking check（給 nvhttp poll endpoint 用，
    // 每 2s 由 client 重撥；無 cmd 立即回 204）。負值才用 default。
    if (timeout.count() < 0) {
      timeout = k_default_poll_timeout;
    }

    std::unique_lock lk {m_mutex};
    auto &q = m_queues[client_uuid];
    if (timeout.count() == 0) {
      if (q.empty()) {
        return std::nullopt;
      }
    } else {
      if (!m_cv.wait_for(lk, timeout, [&] { return !q.empty(); })) {
        return std::nullopt;
      }
    }
    auto cmd = q.front();
    q.pop();
    return cmd;
  }

  std::optional<transfer_snapshot> manager::get_transfer(const std::string &token) {
    std::lock_guard lk {m_mutex};
    auto it = m_active.find(token);
    if (it == m_active.end()) {
      return std::nullopt;
    }
    transfer_snapshot snap;
    snap.token = it->second->token;
    snap.dir = it->second->dir;
    snap.st = it->second->st;
    snap.local_path = it->second->local_path;
    snap.display_name = it->second->display_name;
    snap.total_bytes = it->second->total_bytes;
    snap.bytes_done = it->second->bytes_done;
    snap.error_msg = it->second->error_msg;
    snap.cancel_flag = it->second->cancel_flag.load();
    snap.pick_mode = it->second->pick_mode;
    snap.pick_bound = it->second->pick_bound;
    snap.client_uuid = it->second->client_uuid;
    snap.owner = it->second->owner;
    snap.chunked = it->second->chunked;
    return snap;
  }

  bool manager::open_for_send(const std::string &token, std::ifstream &out_stream) {
    std::shared_ptr<transfer> t;
    folder_owner_t owner;
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end()) {
        return false;
      }
      t = it->second;
      if (t->dir != direction::to_client) {
        return false;
      }
      // §REVIEW-1103：已取消（client 晚到）就不開始，也不可把狀態從 canceled 改回 running
      // §REVIEW-1215 R002：狀態檢查與 pending→running 轉換必須在同一把鎖內，只允許 pending 開始，避免重送或並行 GET 覆寫已結束的 transfer。
      // 被 sweep_stale 標成 stale_pending_timeout 的那筆仍可開始（client 只是晚到，與修正前相同）；
      // running／completed／其他 failed 一律拒絕。
      const bool swept = (t->st == state::failed && t->error_msg == "stale_pending_timeout");
      if (t->cancel_flag.load() || (t->st != state::pending && !swept)) {
        return false;
      }
      t->st = state::running;
      t->error_msg.clear();
      owner = t->owner;
    }
    // §XFER-SEND-AS-USER：用登記時的登入使用者身分開檔，不可讓服務（LocalSystem）替使用者讀他無權存取的檔案
    unsigned long open_err = 0;
    const bool acted = as_owner(owner, [&]() {
#ifdef _WIN32
      SetLastError(0);
      out_stream.open(t->local_path, std::ios::binary);
      open_err = out_stream.is_open() ? 0 : GetLastError();
#else
      errno = 0;
      out_stream.open(t->local_path, std::ios::binary);
      open_err = out_stream.is_open() ? 0 : static_cast<unsigned long>(errno ? errno : EIO);
#endif
    });
    if (!acted || !out_stream.is_open()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] open_for_send failed (" << log_file(t->local_path)
                         << ") as=" << (owner.signed_in_user ? "signed-in user" : "self")
                         << (acted ? (" err=" + std::to_string(open_err))
                                   : (owner.token ? std::string(" (could not act as that user)")
                                                  : std::string(" (no signed-in user token)")));
      finalize(token, false, "open failed");
      return false;
    }
    {
      std::lock_guard lk {m_mutex};
      if (t->cancel_flag.load()) {  // §REVIEW-1103：開檔期間被取消
        return false;
      }
    }
    return true;
  }

  bool manager::open_for_receive(const std::string &token, std::ofstream &out_stream) {
    std::shared_ptr<transfer> t;
    folder_owner_t owner;
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end()) {
        return false;
      }
      t = it->second;
      if (t->dir != direction::from_client) {
        return false;
      }
      if (t->pick_mode && !t->pick_bound) {  // §XFER-PICK：目標還沒決定（local_path 是空的）
        return false;
      }
      if (t->chunked) {  // §XFER-CHUNK：已經走分段上傳，同一筆不可再整檔上傳
        return false;
      }
      // §REVIEW-1103：同 open_for_send
      // §REVIEW-1215 R002：只允許 pending 開始並在同一把鎖內轉成 running，後續重送或並行 POST 直接失敗，不再截斷已完成的檔。
      // 上傳本體要整個收完 handler 才會被呼叫，大檔一定超過 STALE_PENDING_TIMEOUT 而被 sweep_stale
      // 標成 stale_pending_timeout；這一筆仍要收（與修正前相同），running／completed／其他 failed 才拒絕。
      const bool swept = (t->st == state::failed && t->error_msg == "stale_pending_timeout");
      if (t->cancel_flag.load() || (t->st != state::pending && !swept)) {
        return false;
      }
      t->st = state::running;
      t->error_msg.clear();
      owner = t->owner;
    }
    // §REVIEW-1219：不修——整檔上傳（舊 client）直接寫最終檔名，服務當掉會留下半個檔；它和使用者自己的檔分不出來，不可自動清。
    // 不會被續寫（下次同名由 resolve_collision 改名）。新 client 都走分段上傳（暫存檔＋§XFER-LEFTOVER 清殘留）。
    // §XFER-AS-USER（R002）：用資料夾主人的身分開檔（為什麼見 xfer_as_user.h）。存取權只在開檔時檢查，開好之後照常寫
    unsigned long open_err = 0;
    const bool acted = as_owner(owner, [&]() {
      open_err = create_new_file(t->local_path, out_stream);
    });
    if (!acted || !out_stream.is_open()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] open_for_receive failed (" << log_file(t->local_path)
                         << ") as=" << (owner.signed_in_user ? "signed-in user" : "self")
                         << (acted ? " err=" + std::to_string(open_err) : std::string(" (could not act as that user)"));
      finalize(token, false, "open failed");
      return false;
    }
    {
      std::lock_guard lk {m_mutex};
      if (t->cancel_flag.load()) {  // §REVIEW-1103：開檔期間被取消
        return false;
      }
    }
    return true;
  }

  void manager::discard_received(const transfer_snapshot &t) {
    if (t.dir != direction::from_client || t.local_path.empty()) {
      return;
    }
    std::error_code ec;
    if (!as_owner(t.owner, [&]() {
          std::filesystem::remove(t.local_path, ec);
        })) {
      ec = std::make_error_code(std::errc::permission_denied);
    }
    if (ec) {
      BOOST_LOG(warning) << "[VIPLE-XFER] could not delete the partial file (" << log_file(t.local_path) << "): " << utf_utils::errmsg(ec);
    }
  }

  std::optional<std::uint64_t> manager::receive_space(const transfer_snapshot &t) {
    std::error_code ec;
    std::filesystem::space_info space {};
    // 結尾要有分隔符號：Windows 的 libstdc++ 查的是「去掉最後一段」的路徑，不加就查到上一層——
    // 下載資料夾連到別的磁碟時會查錯磁碟
    const auto folder = t.local_path.parent_path() / "";
    if (!as_owner(t.owner, [&]() {
          space = std::filesystem::space(folder, ec);
        }) ||
        ec) {
      return std::nullopt;
    }
    return static_cast<std::uint64_t>(space.available);
  }

  void manager::set_client_progress(const std::string &token, std::uint64_t bytes_done) {
    std::lock_guard lk {m_mutex};
    auto it = m_active.find(token);
    if (it == m_active.end() || it->second->dir != direction::to_client) {
      return;
    }
    auto &t = *it->second;
    if (t.st != state::pending && t.st != state::running) {
      return;
    }
    if (t.total_bytes > 0 && bytes_done > t.total_bytes) {
      bytes_done = t.total_bytes;
    }
    t.bytes_done = bytes_done;
  }

  bool manager::is_canceled(const std::string &token) const {
    std::lock_guard lk {m_mutex};
    auto it = m_active.find(token);
    return it == m_active.end() || it->second->cancel_flag.load();
  }

  void manager::report_progress(const std::string &token, std::uint64_t delta_bytes) {
    std::lock_guard lk {m_mutex};
    auto it = m_active.find(token);
    if (it == m_active.end()) {
      return;
    }
    it->second->bytes_done += delta_bytes;
  }

  void manager::finalize(const std::string &token, bool success, std::string error_msg) {
    std::vector<chunk_cleanup_t> cleanups;
    std::shared_ptr<transfer> t;
    // §REVIEW-1215 SV-R002：log 要印的值在鎖內複製。原本解鎖後才讀 t->error_msg／bytes_done，
    // 和 abort_all／sweep_stale_locked／report_progress 在鎖內的寫入是資料競爭（std::string 可能正被換掉）。
    std::uint64_t log_done = 0;
    std::uint64_t log_total = 0;
    std::string log_err;
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end()) {
        return;
      }
      t = it->second;
      // §XFER-CHUNK：分段上傳只有 chunk_finish 改名成功才算完成；client 自己送 kind=done 不算（暫存檔還在）
      if (success && t->chunked && !t->chunk.finished) {
        success = false;
        error_msg = "not_finished";
      }
      // §REVIEW-1103：Web UI 取消後，上傳完成（blob_post）或 client 晚到的 done 原本會把 canceled 蓋回 done。
      // 已取消的維持 canceled；client 自己回報的 canceled（kind=canceled）也記成 canceled 而不是 failed。
      // §XFER-PICK：client 選檔視窗按取消回報的是 kind=failed error=cancelled，同樣記成 canceled。
      if (t->cancel_flag.load() || t->st == state::canceled || (!success && (error_msg == "canceled" || error_msg == "cancelled"))) {
        t->st = state::canceled;
        if (t->error_msg.empty()) {
          t->error_msg = error_msg.empty() ? std::string("canceled") : std::move(error_msg);
        }
      } else {
        t->st = success ? state::done : state::failed;
        t->error_msg = std::move(error_msg);
      }
      log_done = t->bytes_done;
      log_total = t->total_bytes;
      log_err = t->error_msg;
      if (t->st != state::done) {
        take_chunk_cleanup_locked(*t, t->error_msg, cleanups);  // §XFER-CHUNK
      }
      release_owner_locked(*t);  // §XFER-AS-USER：m_active 不會清，權杖不可以跟著留到服務結束
    }
    BOOST_LOG(info) << "[VIPLE-XFER] finalize token=" << short_token(token)
                    << " success=" << success
                    << " bytes=" << log_done << "/" << log_total
                    << (log_err.empty() ? "" : (" err=" + log_err));
    run_chunk_cleanups(cleanups);
  }

  bool manager::busy() const {
    std::lock_guard lk {m_mutex};
    sweep_stale_locked();
    for (const auto &[tok, t] : m_active) {
      if (t->st == state::pending || t->st == state::running) {
        return true;
      }
    }
    return false;
  }

  // §N.5.bug (2026-05-13) — 見 file_transfer.h decl 註解。pending 超過
  // STALE_PENDING_TIMEOUT 仍沒被 `open_for_send` / `open_for_receive` 切到
  // running，視為 client side 沒抵達 server handler (SSL fail / app crash /
  // network drop)，標 failed 讓 `busy()` 釋出鎖，使用者下個 send 不被擋.
  void manager::sweep_stale_locked() const {
    const auto now = std::chrono::steady_clock::now();
    for (auto &[tok, t] : m_active) {
      if (t->st != state::pending) continue;
      const auto age = now - t->started_at;
      // §XFER-PICK：client 回報選檔視窗已開之後，給使用者較長的時間選檔。舊 client 不認得 pick_upload、
      // 不會回報（log 一行後忽略），30 秒後照舊收掉，tray 的「另一個傳輸進行中」不會卡住
      const auto limit = (t->pick_mode && t->pick_acked && !t->pick_bound)
                           ? std::chrono::duration_cast<std::chrono::steady_clock::duration>(PICK_SELECT_TIMEOUT)
                           : std::chrono::duration_cast<std::chrono::steady_clock::duration>(STALE_PENDING_TIMEOUT);
      if (age <= limit) continue;
      const auto age_s = std::chrono::duration_cast<std::chrono::seconds>(age).count();
      BOOST_LOG(warning) << "[VIPLE-XFER] sweep_stale token=" << short_token(tok)
                         << " age=" << age_s << "s pending→failed"
                         << " (client never reached /transfer/blob handler;"
                         << " typical cause: SSL fail / app crash / network drop)";
      t->st = state::failed;
      t->error_msg = "stale_pending_timeout";
    }
  }

  void manager::abort_all(const std::string &reason) {
    std::vector<chunk_cleanup_t> cleanups;
    {
      std::lock_guard lk {m_mutex};
      for (auto &[tok, t] : m_active) {
        if (t->st == state::pending || t->st == state::running) {
          t->cancel_flag.store(true);
          t->st = state::canceled;
          t->error_msg = reason;
          take_chunk_cleanup_locked(*t, reason, cleanups);  // §XFER-CHUNK
          release_owner_locked(*t);
          BOOST_LOG(info) << "[VIPLE-XFER] abort_all token=" << short_token(tok) << " reason=" << reason;
        } else {
          // §XFER-AS-USER：已經結束的（含 client 一直沒來拉、被標成逾時的送檔）也放掉使用者權杖；m_active 不會清，
          // 不放的話每一筆都把使用者的登入工作階段留到服務結束。逾時當下不放：晚到的 client 還可以開檔
          release_owner_locked(*t);
        }
      }
      m_queues.clear();
    }
    run_chunk_cleanups(cleanups);
  }

  // ── §XFER-CHUNK：分段上傳（2026-12-18；協定與規則在 xfer_chunk.h）────────────
  //
  // 鎖的規則：段的狀態（xfer_chunk::progress_t）只在 m_mutex 內改；寫檔、建檔、刪檔、改名一律在鎖外。
  // 同一筆同時只會有一個請求在寫（progress_t::in_flight），寫的那一方獨佔 chunk_out。
  // 暫存檔由誰刪：沒有請求在寫時，取消／失敗／閒置的那一方（take_chunk_cleanup_locked）；有請求在寫時，
  // 由那個請求結束時刪（chunk_end／chunk_finish 看到已取消或失敗）。chunk_cleaned 保證只刪一次。

  void manager::release_owner_locked(transfer &t) {
    if (t.chunked && t.chunk.in_flight) {
      return;
    }
    t.owner.token.reset();
  }

  void manager::take_chunk_cleanup_locked(transfer &t, const std::string &reason, std::vector<chunk_cleanup_t> &out) {
    if (!t.chunked || t.chunk_cleaned || t.chunk.in_flight || t.chunk.finished) {
      return;
    }
    t.chunk_cleaned = true;
    chunk_cleanup_t c;
    c.token = t.token;
    c.temp_path = t.temp_path;
    c.out = std::move(t.chunk_out);
    c.owner = t.owner;  // 複製：之後 t.owner 的權杖會被放掉，刪檔還要用
    c.bytes = t.chunk.next;
    c.reason = reason;
    out.push_back(std::move(c));
  }

  void manager::run_chunk_cleanups(std::vector<chunk_cleanup_t> &items) {
    for (auto &c : items) {
      if (c.out) {
        c.out->close();  // Windows 上開著的檔刪不掉
        c.out.reset();
      }
      bool removed = false;
      std::error_code ec;
      if (!c.temp_path.empty()) {
        if (!as_owner(c.owner, [&]() {
              removed = std::filesystem::remove(c.temp_path, ec);
            })) {
          ec = std::make_error_code(std::errc::permission_denied);
        }
      }
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-XFER] chunk cleanup token=" << short_token(c.token) << " reason=" << c.reason
                           << " could not delete the temp file " << c.temp_path.filename().string() << ": " << utf_utils::errmsg(ec);
      } else {
        BOOST_LOG(info) << "[VIPLE-XFER] chunk cleanup token=" << short_token(c.token) << " reason=" << c.reason
                        << " bytes=" << c.bytes << " temp_removed=" << (removed ? 1 : 0);
      }
      c.owner.token.reset();
    }
    items.clear();
  }

  chunk_begin_t manager::chunk_begin(const std::string &token, const std::string &client_uuid, std::uint64_t offset, std::uint64_t len, std::uint64_t declared_cap) {
    chunk_begin_t r;
    std::shared_ptr<transfer> t;
    folder_owner_t owner;
    std::filesystem::path temp;
    std::vector<std::string> temps_in_use;  // §XFER-LEFTOVER：這個行程還在收的暫存檔名
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end()) {
        r.status = chunk_begin_status::not_found;
        return r;
      }
      t = it->second;
      if (t->client_uuid != client_uuid) {
        r.status = chunk_begin_status::wrong_client;
        return r;
      }
      if (t->dir != direction::from_client || (t->pick_mode && !t->pick_bound) || t->local_path.empty()) {
        r.status = chunk_begin_status::wrong_mode;
        return r;
      }
      if (t->cancel_flag.load() || t->st == state::canceled || t->st == state::done) {
        r.status = chunk_begin_status::gone;
        return r;
      }
      const auto now = std::chrono::steady_clock::now();
      if (t->chunked) {
        if (t->st != state::running || t->chunk_cleaned) {
          r.status = chunk_begin_status::gone;
          return r;
        }
        auto res = xfer_chunk::check_begin(t->chunk, offset, len);
        if (res == xfer_chunk::begin_result::busy && xfer_chunk::can_take_over(t->chunk, t->chunk_last_activity, now)) {
          // §XFER-TAKEOVER：半開連線卡在 in_flight，超過 k_takeover_idle 沒資料就接手（已寫進暫存檔的照算、世代加一）
          const auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - t->chunk_last_activity).count();
          const auto kept = t->chunk.seg_written;
          xfer_chunk::take_over(t->chunk);
          t->bytes_done = t->chunk.next;
          t->chunk_last_activity = now;
          BOOST_LOG(info) << "[VIPLE-XFER] chunk takeover token=" << short_token(token)
                          << " idle=" << idle_ms << " ms kept=" << kept << " next=" << t->chunk.next;
          res = xfer_chunk::check_begin(t->chunk, offset, len);
        }
        r.next = t->chunk.next;
        switch (res) {
          case xfer_chunk::begin_result::ok:
            break;
          case xfer_chunk::begin_result::busy:
            r.status = chunk_begin_status::busy;
            return r;
          case xfer_chunk::begin_result::offset_mismatch:
            r.status = chunk_begin_status::offset_mismatch;
            return r;
          case xfer_chunk::begin_result::too_large:
            r.status = chunk_begin_status::too_large;
            return r;
          case xfer_chunk::begin_result::finished:
            r.status = chunk_begin_status::gone;
            return r;
        }
        if (!t->chunk_out) {
          r.status = chunk_begin_status::gone;
          return r;
        }
        t->chunk.in_flight = true;
        t->chunk.seg_written = 0;
        t->chunk_last_activity = now;
        r.gen = t->chunk.gen;
        r.status = chunk_begin_status::ok;
        return r;
      }
      // 第一段：只有還沒開始的才可以（整檔上傳已開始的是 running、不是 chunked）。被 sweep_stale 標成
      // stale_pending_timeout 的那筆與 open_for_receive 一樣仍可開始（client 只是晚到）
      const bool swept = (t->st == state::failed && t->error_msg == "stale_pending_timeout");
      if (t->st != state::pending && !swept) {
        r.status = t->st == state::running ? chunk_begin_status::wrong_mode : chunk_begin_status::gone;
        return r;
      }
      xfer_chunk::progress_t p;
      p.declared = t->total_bytes;
      p.cap = t->total_bytes > 0 ? 0 : declared_cap;
      switch (xfer_chunk::check_begin(p, offset, len)) {
        case xfer_chunk::begin_result::ok:
          break;
        case xfer_chunk::begin_result::offset_mismatch:
          r.status = chunk_begin_status::offset_mismatch;
          r.next = 0;
          return r;
        case xfer_chunk::begin_result::too_large:
          r.status = chunk_begin_status::too_large;
          return r;
        default:
          r.status = chunk_begin_status::gone;
          return r;
      }
      // 佔住這一筆（running＋in_flight），鎖外建暫存檔。暫存檔放在目的資料夾：同一個磁碟才能原子改名。
      // 名字先算好再改狀態（rand_alphabet 失敗會丟例外，不可以留下一筆卡在 in_flight 的傳輸）
      const auto temp_name = std::string(xfer_chunk::k_temp_prefix) + crypto::rand_alphabet(xfer_chunk::k_temp_random_len, xfer_chunk::k_temp_alphabet) + std::string(xfer_chunk::k_temp_suffix);
      t->chunked = true;
      t->st = state::running;
      t->error_msg.clear();
      t->chunk = p;
      t->chunk.in_flight = true;
      t->chunk.writing = true;  // 建暫存檔與清殘留期間不可被接手
      t->chunk_started = now;
      t->chunk_last_activity = now;
      t->temp_path = t->local_path.parent_path() / temp_name;
      temp = t->temp_path;
      owner = t->owner;
      // §XFER-LEFTOVER：含這一筆自己。名字是我們產生的（純 ASCII），string() 不會丟例外
      for (const auto &[tok, other] : m_active) {
        if (other->chunked && !other->temp_path.empty()) {
          temps_in_use.push_back(other->temp_path.filename().string());
        }
      }
    }

    // §XFER-AS-USER：用資料夾主人的身分建檔；名字已存在（被人搶先建了檔或連結）就失敗，不會寫進別人的東西
    auto out = std::make_shared<std::ofstream>();
    unsigned long open_err = 0;
    const bool acted = as_owner(owner, [&]() {
      open_err = create_new_file(temp, *out);
    });
    if (!acted || !out->is_open()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk start: could not create the temp file " << temp.filename().string()
                         << " as=" << (owner.signed_in_user ? "signed-in user" : "self")
                         << (acted ? " err=" + std::to_string(open_err) : std::string(" (could not act as that user)"));
      {
        std::lock_guard lk {m_mutex};
        t->chunk.writing = false;
        t->chunk.in_flight = false;
        t->chunk_cleaned = true;  // 沒有建出來，沒有東西要刪
      }
      finalize(token, false, "open failed");
      r.status = chunk_begin_status::open_failed;
      return r;
    }
    std::vector<chunk_cleanup_t> cleanups;
    std::uint64_t declared = 0;
    {
      std::lock_guard lk {m_mutex};
      t->chunk_out = out;
      declared = t->chunk.declared;
      if (t->cancel_flag.load() || t->st != state::running) {  // 建檔期間被取消：cancel 看到 in_flight 沒動暫存檔，這裡收
        t->chunk.writing = false;
        t->chunk.in_flight = false;
        take_chunk_cleanup_locked(*t, t->error_msg.empty() ? std::string("canceled") : t->error_msg, cleanups);
        release_owner_locked(*t);
      }
    }
    if (!cleanups.empty()) {
      run_chunk_cleanups(cleanups);
      r.status = chunk_begin_status::gone;
      return r;
    }
    // §XFER-LEFTOVER（§REVIEW-1219）：順手清掉以前服務當掉留下的暫存檔。放在這裡是因為這時才確定有資料夾與主人的身分
    // （服務啟動時可能還沒有人登入）；只清這次收檔的資料夾。失敗不影響這次上傳
    {
      leftover_sweep_t swept;
      const bool swept_ok = as_owner(owner, [&]() {
        swept = sweep_leftover_temps(temp.parent_path(), temps_in_use);
      });
      if (swept_ok && (swept.removed > 0 || swept.failed > 0)) {
        BOOST_LOG(info) << "[VIPLE-XFER] leftover sweep removed=" << swept.removed << " bytes=" << swept.bytes
                        << " kept=" << swept.kept << " failed=" << swept.failed;
      }
    }
    std::uint32_t gen = 0;
    {
      std::lock_guard lk {m_mutex};
      t->chunk.writing = false;
      t->chunk_last_activity = std::chrono::steady_clock::now();
      gen = t->chunk.gen;
      if (t->cancel_flag.load() || t->st != state::running) {  // 清殘留期間被取消：同樣由這裡收掉剛建的暫存檔
        t->chunk.in_flight = false;
        take_chunk_cleanup_locked(*t, t->error_msg.empty() ? std::string("canceled") : t->error_msg, cleanups);
        release_owner_locked(*t);
      }
    }
    if (!cleanups.empty()) {
      run_chunk_cleanups(cleanups);
      r.status = chunk_begin_status::gone;
      return r;
    }
    BOOST_LOG(info) << "[VIPLE-XFER] chunk start token=" << short_token(token) << " size=" << declared
                    << " seg=" << xfer_chunk::k_segment_bytes << " temp=" << temp.filename().string()
                    << " as=" << (owner.signed_in_user ? "signed-in user" : "self");
    r.status = chunk_begin_status::ok;
    r.next = 0;
    r.gen = gen;
    r.first = true;
    return r;
  }

  chunk_write_status manager::chunk_write(const std::string &token, std::uint32_t gen, const char *data, std::size_t n) {
    std::shared_ptr<transfer> t;
    std::shared_ptr<std::ofstream> out;
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end() || !it->second->chunked) {
        return chunk_write_status::canceled;
      }
      t = it->second;
      if (t->chunk.gen != gen) {
        return chunk_write_status::superseded;
      }
      if (t->cancel_flag.load() || t->st != state::running || t->chunk_cleaned ||
          !t->chunk.in_flight || t->chunk.finishing || t->chunk.writing || !t->chunk_out) {
        return chunk_write_status::canceled;
      }
      // writing=true 期間不准接手，所以鎖外寫磁碟時世代不會變、不會有另一條連線碰同一個串流
      t->chunk.writing = true;
      out = t->chunk_out;
    }
    out->write(data, static_cast<std::streamsize>(n));
    const bool ok = out->good();
    out.reset();
    {
      std::lock_guard lk {m_mutex};
      t->chunk.writing = false;
      if (ok) {
        const auto bytes = static_cast<std::uint64_t>(n);
        t->chunk.seg_written += bytes;
        t->chunk_last_activity = std::chrono::steady_clock::now();
        t->bytes_done += bytes;
      }
    }
    return ok ? chunk_write_status::ok : chunk_write_status::write_failed;
  }

  std::uint64_t manager::chunk_end(const std::string &token, std::uint32_t gen, bool stream_ok, bool *out_ok) {
    std::vector<chunk_cleanup_t> cleanups;
    std::shared_ptr<transfer> t;
    std::shared_ptr<std::ofstream> out;
    bool need_flush = false;
    std::uint64_t next = 0;
    bool log_progress = false;
    std::uint32_t segs = 0;
    std::chrono::steady_clock::duration elapsed {};
    auto commit_locked = [&]() {
      xfer_chunk::commit(t->chunk, t->chunk.seg_written);
      const auto now = std::chrono::steady_clock::now();
      t->chunk_last_activity = now;
      t->bytes_done = t->chunk.next;  // web UI／托盤的進度
      next = t->chunk.next;
      segs = t->chunk.segments;
      elapsed = now - t->chunk_started;
      log_progress = (segs % 64) == 0;  // 8 MiB 一段＝每 512 MiB 一行
      if (stream_ok && (t->cancel_flag.load() || t->st != state::running)) {
        // 這一段寫的期間被取消（或閒置逾時、串流結束）：當時有段在寫，暫存檔留給這裡刪
        take_chunk_cleanup_locked(*t, t->error_msg.empty() ? std::string("canceled") : t->error_msg, cleanups);
        release_owner_locked(*t);
      }
    };
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end()) {
        return 0;
      }
      t = it->second;
      // §XFER-TAKEOVER：先看世代，被接手的舊請求直接退出、絕對不可再碰 chunk_out
      if (!t->chunked || !t->chunk.in_flight || t->chunk.finishing || t->chunk.gen != gen) {
        return t->chunk.next;
      }
      if (stream_ok && t->chunk_out) {
        t->chunk.writing = true;
        out = t->chunk_out;
        need_flush = true;
      } else {
        commit_locked();
      }
    }
    if (need_flush) {
      out->flush();
      stream_ok = out->good();
      out.reset();
      std::lock_guard lk {m_mutex};
      t->chunk.writing = false;
      commit_locked();
    }
    if (out_ok != nullptr) {
      *out_ok = stream_ok;
    }
    if (!stream_ok) {
      // 磁碟滿、寫入錯誤：整筆失敗，finalize 會刪暫存檔（in_flight 已放掉）
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk write failed token=" << short_token(token) << " bytes_so_far=" << next;
      finalize(token, false, "write_failed");
      return next;
    }
    const bool cleaned = !cleanups.empty();
    run_chunk_cleanups(cleanups);
    if (log_progress && !cleaned) {
      BOOST_LOG(info) << "[VIPLE-XFER] chunk progress token=" << short_token(token) << " segs=" << segs << " bytes=" << next
                      << " MBps=" << mb_per_s(next, elapsed);
    }
    return next;
  }

  chunk_finish_t manager::chunk_finish(const std::string &token, const std::string &client_uuid, std::uint64_t claimed_total) {
    chunk_finish_t r;
    std::shared_ptr<transfer> t;
    std::shared_ptr<std::ofstream> out;
    folder_owner_t owner;
    std::filesystem::path temp;
    std::filesystem::path target;
    std::string name;
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      if (it == m_active.end()) {
        r.status = chunk_finish_status::not_found;
        return r;
      }
      t = it->second;
      if (t->client_uuid != client_uuid) {
        r.status = chunk_finish_status::wrong_client;
        return r;
      }
      if (!t->chunked) {
        r.status = chunk_finish_status::wrong_mode;
        return r;
      }
      if (t->chunk.finished && t->st == state::done && claimed_total == t->chunk.next) {
        // 已經收尾成功、client 沒收到回應又送了一次：照樣回成功，不要讓 client 顯示失敗
        r.status = chunk_finish_status::ok;
        r.bytes = t->chunk.next;
        r.target = t->local_path;
        return r;
      }
      if (t->cancel_flag.load() || t->st != state::running || t->chunk_cleaned) {
        r.status = chunk_finish_status::gone;
        return r;
      }
      r.bytes = t->chunk.next;
      switch (xfer_chunk::check_finish(t->chunk, claimed_total)) {
        case xfer_chunk::finish_result::ok:
          break;
        case xfer_chunk::finish_result::busy:
          r.status = chunk_finish_status::busy;
          return r;
        case xfer_chunk::finish_result::finished:
          r.status = chunk_finish_status::gone;
          return r;
        case xfer_chunk::finish_result::length_mismatch:
        case xfer_chunk::finish_result::short_of_declared:
          r.status = chunk_finish_status::length_mismatch;
          break;
      }
      if (r.status == chunk_finish_status::length_mismatch) {
        // 兩邊對總長的認知不一樣＝協定錯誤，不猜：整筆失敗（finalize 會刪暫存檔）
      } else {
        t->chunk.in_flight = true;  // 收尾期間不收段、取消也不動暫存檔
        t->chunk.finishing = true;  // §XFER-TAKEOVER：收尾不可被新連線接手
        out = t->chunk_out;
        owner = t->owner;
        temp = t->temp_path;
        target = t->local_path;
        name = t->pick_name.empty() ? t->local_path.filename().string() : t->pick_name;
      }
    }
    if (r.status == chunk_finish_status::length_mismatch) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk finish length mismatch token=" << short_token(token)
                         << " claimed=" << claimed_total << " received=" << r.bytes;
      finalize(token, false, "short");
      return r;
    }

    // 關檔：ofstream 有緩衝，close 失敗（磁碟滿）也算寫入失敗
    bool write_ok = true;
    if (out) {
      out->flush();
      write_ok = out->good();
      out->close();
      write_ok = write_ok && !out->fail();
    }
    const auto fail_locked_release = [&](const char *reason) {
      {
        std::lock_guard lk {m_mutex};
        t->chunk.finishing = false;
        t->chunk.in_flight = false;
      }
      finalize(token, false, reason);  // 刪暫存檔
    };
    if (!write_ok) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk finish write failed at close token=" << short_token(token);
      fail_locked_release("write_failed");
      r.status = chunk_finish_status::write_failed;
      return r;
    }

    // 改名成目的檔：不覆寫，撞名（別的上傳剛好挑了同一個名字、或使用者剛建了同名檔）就在同一個資料夾重挑
    const auto folder = target.parent_path();
    rename_rc rc = rename_rc::error;
    std::filesystem::path final_path = target;
    // 亂數在換身分之前先拿（as_owner 裡不可以做可能丟例外、載入模組的事）
    const auto alt_suffix = crypto::rand_alphabet(8, xfer_chunk::k_temp_alphabet);
    for (int attempt = 0; attempt < 5; ++attempt) {
      const bool acted = as_owner(owner, [&]() {
        rc = rename_no_replace(temp, final_path);
        if (rc == rename_rc::exists) {
          // resolve_collision 看不到懸空的連結（exists 會跟著連結走）；連撞兩次就改用帶亂數的名字
          if (attempt == 0) {
            final_path = resolve_collision(folder, name);
          } else {
            const std::filesystem::path n {name};
            final_path = folder / (n.stem().string() + "-" + alt_suffix + std::to_string(attempt) + n.extension().string());
          }
        }
      });
      if (!acted) {
        rc = rename_rc::error;
        break;
      }
      if (rc != rename_rc::exists) {
        break;
      }
    }
    if (rc != rename_rc::ok) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk finish could not rename the temp file to its final name (" << log_file(final_path)
                         << ") token=" << short_token(token) << (rc == rename_rc::exists ? " (name kept colliding)" : "");
      fail_locked_release("rename_failed");
      r.status = chunk_finish_status::rename_failed;
      return r;
    }

    bool canceled_meanwhile = false;
    std::uint32_t segs = 0;
    std::chrono::steady_clock::duration elapsed {};
    {
      std::lock_guard lk {m_mutex};
      t->chunk.finishing = false;
      t->chunk.in_flight = false;
      t->chunk.finished = true;
      t->chunk_cleaned = true;  // 暫存檔已經改名走了
      t->chunk_out.reset();
      t->local_path = final_path;
      t->display_name = final_path.filename().string();
      t->bytes_done = t->chunk.next;
      segs = t->chunk.segments;
      elapsed = std::chrono::steady_clock::now() - t->chunk_started;
      canceled_meanwhile = t->cancel_flag.load() || t->st != state::running;
    }
    if (canceled_meanwhile) {
      // 收尾期間被取消（或串流結束）：跟整檔上傳的 410_canceled_at_end 一樣不算完成，刪掉剛改名的檔
      transfer_snapshot snap;
      snap.dir = direction::from_client;
      snap.local_path = final_path;
      snap.owner = owner;
      discard_received(snap);
      BOOST_LOG(info) << "[VIPLE-XFER] chunk finish canceled at the end token=" << short_token(token) << " bytes=" << r.bytes;
      finalize(token, false, "canceled");
      r.status = chunk_finish_status::gone;
      return r;
    }
    finalize(token, true);
    BOOST_LOG(info) << "[VIPLE-XFER] chunk done token=" << short_token(token) << " segs=" << segs << " bytes=" << r.bytes
                    << " secs=" << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() / 1000.0
                    << " MBps=" << mb_per_s(r.bytes, elapsed) << ' ' << log_file(final_path);
    r.status = chunk_finish_status::ok;
    r.target = final_path;
    return r;
  }

  void manager::sweep_chunk_idle() {
    std::vector<std::pair<std::string, std::uint64_t>> expired;
    {
      std::lock_guard lk {m_mutex};
      const auto now = std::chrono::steady_clock::now();
      for (const auto &[tok, t] : m_active) {
        if (t->chunked && t->st == state::running && !t->chunk_cleaned &&
            xfer_chunk::idle_expired(t->chunk, t->chunk_last_activity, now)) {
          expired.emplace_back(tok, t->chunk.next);
        }
      }
    }
    for (const auto &[tok, bytes] : expired) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk idle_timeout token=" << short_token(tok) << " bytes=" << bytes
                         << " idle>" << xfer_chunk::k_idle_timeout.count() << "s";
      finalize(tok, false, "idle_timeout");  // 會刪暫存檔；剛好又有段進來的話由那一段收尾時刪
    }
  }

}  // namespace file_transfer
