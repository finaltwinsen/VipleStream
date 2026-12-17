/**
 * @file src/file_transfer.cpp
 * @brief In-stream 雙向檔案傳輸 manager 實作。對應 plan VipleStream §N。
 */

#include "file_transfer.h"

#include "logging.h"
#include "utility.h"  // 必須先於 uuid.h — uuid_t::string() 用了 util::hex()

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>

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

  }  // namespace

  manager &manager::instance() {
    static manager s;
    return s;
  }

  std::string manager::make_token() {
    return uuid_util::uuid_t::generate().string();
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
    }
  }

  std::string manager::queue_send_to_client(const std::string &client_uuid,
                                            const std::filesystem::path &local_path) {
    std::error_code ec;
    auto size = std::filesystem::file_size(local_path, ec);
    if (ec) {
      BOOST_LOG(warning) << "[VIPLE-XFER] queue_send_to_client: file_size failed for "
                         << local_path.string() << ": " << ec.message();
      return {};
    }

    auto token = make_token();
    auto t = std::make_shared<transfer>();
    t->token = token;
    t->dir = direction::to_client;
    t->st = state::pending;
    t->local_path = local_path;
    t->display_name = local_path.filename().string();
    t->total_bytes = size;
    t->bytes_done = 0;
    t->client_uuid = client_uuid;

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

    BOOST_LOG(info) << "[VIPLE-XFER] queued send-to-client token=" << token
                    << " file=" << local_path.string() << " size=" << size;
    return token;
  }

  std::string manager::queue_pick_upload(const std::string &client_uuid) {
    // §XFER-PICK：目標檔名、大小都還不知道，等 client 選好檔、POST blob 時由 bind_pick_target 決定
    auto token = make_token();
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
      BOOST_LOG(warning) << "[VIPLE-XFER] bind_pick_target: rejected filename '" << raw_filename << "'";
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
    BOOST_LOG(info) << "[VIPLE-XFER] pick_upload bound token=" << token.substr(0, 8) << "... target="
                    << target.string() << " size=" << size << " as=" << (t.owner.signed_in_user ? "signed-in user" : "self")
                    << (swept ? " (revived after sweep)" : "");
    return pick_bind_result::ok;
  }

  void manager::cancel(const std::string &client_uuid, const std::string &token) {
    {
      std::lock_guard lk {m_mutex};
      auto it = m_active.find(token);
      // §REVIEW-1103：已結束（done／failed）的不再改成 canceled
      if (it != m_active.end() && (it->second->st == state::pending || it->second->st == state::running)) {
        it->second->cancel_flag.store(true);
        it->second->st = state::canceled;
        it->second->owner.token.reset();
        BOOST_LOG(info) << "[VIPLE-XFER] cancel flagged token=" << token;
      }
      command cmd;
      init_cmd(cmd);
      cmd.type = command_type::cancel;
      cmd.token = token;
      m_queues[client_uuid].push(std::move(cmd));
    }
    m_cv.notify_all();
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
    return snap;
  }

  bool manager::open_for_send(const std::string &token, std::ifstream &out_stream) {
    std::shared_ptr<transfer> t;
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
    }
    out_stream.open(t->local_path, std::ios::binary);
    if (!out_stream.is_open()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] open_for_send failed: " << t->local_path.string();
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
    // §XFER-AS-USER（R002）：用資料夾主人的身分開檔（為什麼見 xfer_as_user.h）。存取權只在開檔時檢查，開好之後照常寫
    unsigned long open_err = 0;
    const bool acted = as_owner(owner, [&]() {
      open_err = create_new_file(t->local_path, out_stream);
    });
    if (!acted || !out_stream.is_open()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] open_for_receive failed: " << t->local_path.string()
                         << " as=" << (owner.signed_in_user ? "signed-in user" : "self")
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
      BOOST_LOG(warning) << "[VIPLE-XFER] could not delete the partial file " << t.local_path.string() << ": " << ec.message();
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
      t->owner.token.reset();  // §XFER-AS-USER：m_active 不會清，權杖不可以跟著留到服務結束
    }
    BOOST_LOG(info) << "[VIPLE-XFER] finalize token=" << token
                    << " success=" << success
                    << " bytes=" << log_done << "/" << log_total
                    << (log_err.empty() ? "" : (" err=" + log_err));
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
      BOOST_LOG(warning) << "[VIPLE-XFER] sweep_stale token=" << tok
                         << " age=" << age_s << "s pending→failed"
                         << " (client never reached /transfer/blob handler;"
                         << " typical cause: SSL fail / app crash / network drop)";
      t->st = state::failed;
      t->error_msg = "stale_pending_timeout";
    }
  }

  void manager::abort_all(const std::string &reason) {
    std::lock_guard lk {m_mutex};
    for (auto &[tok, t] : m_active) {
      if (t->st == state::pending || t->st == state::running) {
        t->cancel_flag.store(true);
        t->st = state::canceled;
        t->error_msg = reason;
        t->owner.token.reset();
        BOOST_LOG(info) << "[VIPLE-XFER] abort_all token=" << tok << " reason=" << reason;
      }
    }
    m_queues.clear();
  }

}  // namespace file_transfer
