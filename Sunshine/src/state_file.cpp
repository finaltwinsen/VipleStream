/**
 * @file src/state_file.cpp
 * @brief 配對清單與 Web UI 帳密檔的安全讀寫（說明見 state_file.h）。
 */
// standard includes
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

// platform includes
#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #ifdef _MSC_VER
    #pragma comment(lib, "advapi32.lib")
  #endif
#else
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

// local includes
#include "state_file.h"

namespace fs = std::filesystem;

namespace state_file {
  namespace {
    /// blocked＝不准在這裡建檔或改名（權限、檔案被單獨掛進容器、被別的程式開著），可以改成直接覆寫。
    /// failed＝其他失敗（例如磁碟滿）：這時直接覆寫會把還好好的舊檔也弄壞，所以不可以。
    enum class step_e {
      ok,
      blocked,
      failed
    };

    // 讀不到回 nullopt（沒有權限、被鎖住、磁碟錯誤、路徑是目錄），空檔回空字串。
    // 一定要用 istream::read：它會把 filebuf 丟的例外轉成 badbit；istreambuf_iterator 會讓例外一路往外丟，server 就起不來了
    std::optional<std::string> slurp(const fs::path &file) {
      std::ifstream in(file, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::string text;
      char chunk[16384];
      do {
        in.read(chunk, sizeof(chunk));
        text.append(chunk, (std::size_t) in.gcount());
      } while (in);
      if (in.bad()) {
        return std::nullopt;
      }
      // 有的標準函式庫把讀取錯誤當成檔案結尾：讀到的比檔案短就當成讀不到，不可以當成「內容壞了」
      std::error_code ec;
      const auto size = fs::file_size(file, ec);
      if (!ec && text.size() < size) {
        return std::nullopt;
      }
      return text;
    }

    fs::path with_suffix(const fs::path &file, const std::string &suffix) {
      fs::path out = file;
      out += suffix;
      return out;
    }

#ifdef _WIN32
    // §REVIEW-1204 U012#1：新建檔案的權限提供者（見 state_file.h）。常數初始化：config_acl.cpp 在靜態初始化期間登記時，
    // 不論兩個檔案誰先初始化，這裡都已經是 nullptr
    constinit std::atomic<new_file_sd_t> g_new_file_sd {nullptr};

    unsigned long process_id() {
      return GetCurrentProcessId();
    }

    std::string win_error(const char *what, DWORD code) {
      return std::string {what} + " failed (" + std::to_string(code) + ")";
    }

    // 暫存檔要帶和既有檔案一樣的權限：這個目錄的繼承權限可能讓一般使用者讀得到，而檔案裡有密碼雜湊
    std::vector<unsigned char> dacl_of(const fs::path &file) {
      DWORD need = 0;
      GetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION, nullptr, 0, &need);
      if (need == 0) {
        return {};
      }
      std::vector<unsigned char> sd(need);
      if (!GetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION, sd.data(), need, &need)) {
        return {};
      }
      return sd;
    }

    bool is_link(const fs::path &file) {
      const DWORD attributes = GetFileAttributesW(file.c_str());
      return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
    }

    fs::path real_path(const fs::path &file) {
      return file;  // Windows 的連結在 put() 裡改成直接覆寫
    }

    // use_secret：沒有既有檔的權限可沿用時，要不要套用收緊的權限；restricted：這次有沒有真的套用
    step_e write_new(const fs::path &tmp, const fs::path &like, std::string_view text, std::string &error, bool use_secret, bool &restricted) {
      restricted = false;
      DeleteFileW(tmp.c_str());  // CREATE_ALWAYS 開到既有檔案時不會套用新的權限
      auto sd = dacl_of(like);
      // §REVIEW-1204 U012#1：like 還不存在（第一次配對或設帳密、刪檔重設配對之後）時原本給 nullptr，新檔繼承 config 目錄的
      // Users:(RX)，到下一次服務啟動收緊之前一般使用者讀得到密碼雜湊與配對清單。改問 config_acl（同一套身分規則）；
      // 身分不符或不在 config 目錄頂層時它回空，照舊繼承。
      bool secret_sd = false;
      if (sd.empty() && use_secret) {
        if (const auto provider = g_new_file_sd.load(std::memory_order_acquire)) {
          sd = provider(tmp);
          secret_sd = !sd.empty();
        }
      }
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd.empty() ? nullptr : sd.data(), FALSE};
      HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE && secret_sd) {
        // 套不上（例如 owner 設不了）就退回原本的繼承權限：不可以因為收緊失敗就存不了配對
        sa.lpSecurityDescriptor = nullptr;
        h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        secret_sd = false;
      }
      if (h == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = win_error("creating the temporary file", code);
        return code == ERROR_ACCESS_DENIED || code == ERROR_WRITE_PROTECT ? step_e::blocked : step_e::failed;
      }
      restricted = secret_sd;
      DWORD written = 0;
      bool ok = WriteFile(h, text.data(), (DWORD) text.size(), &written, nullptr) && written == text.size();
      if (ok) {
        ok = FlushFileBuffers(h);
      }
      const DWORD code = ok ? 0 : GetLastError();
      CloseHandle(h);
      if (!ok) {
        error = win_error("writing the temporary file", code);
        DeleteFileW(tmp.c_str());
        return step_e::failed;
      }
      return step_e::ok;
    }

    step_e move_into_place(const fs::path &tmp, const fs::path &file, std::string &error) {
      // 一次改名就換好。不先用 ReplaceFileW：它是兩次改名，中間有一瞬間主檔名不存在，那時被中止，
      // 下次啟動會以為使用者刪檔重設配對。權限已經在 write_new 帶好。目標短暫被別的程式開著時會失敗，稍等再試
      DWORD code = 0;
      for (int i = 0; i < 10; ++i) {
        if (MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
          return step_e::ok;
        }
        code = GetLastError();
        if (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION) {
          break;
        }
        Sleep(20);
      }
      error = win_error("replacing the file", code);
      if (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION) {
        return step_e::failed;
      }
      // 一直有人以允許刪除的方式開著時，ReplaceFileW 還換得掉
      if (ReplaceFileW(file.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) {
        error.clear();
        return step_e::ok;
      }
      return step_e::blocked;
    }
#else
    unsigned long process_id() {
      return (unsigned long) ::getpid();
    }

    std::string posix_error(const char *what, int code) {
      return std::string {what} + " failed: " + std::strerror(code);
    }

    bool is_link(const fs::path &file) {  // 這裡是「不是一般檔案」：裝置節點（連到 /dev/null）換掉就壞了
      struct stat st {};
      return ::stat(file.c_str(), &st) == 0 && !S_ISREG(st.st_mode);
    }

    // 檔案是符號連結時（設定放在別處再連過來）改寫它指到的檔案；直接替換會把連結本身換成一般檔案
    fs::path real_path(const fs::path &file) {
      std::error_code ec;
      if (!fs::is_symlink(file, ec)) {
        return file;
      }
      fs::path target = fs::canonical(file, ec);
      return ec ? file : target;
    }

    step_e write_new(const fs::path &tmp, const fs::path &like, std::string_view text, std::string &error, bool, bool &restricted) {
      restricted = false;  // 這裡的權限規則只照既有檔案，沒有可退回的另一套（參數只給 Windows 用）
      // 權限與擁有者照既有的檔案；第一次建檔時只有擁有者可讀寫，擁有者跟著所在目錄。用 root 執行 --creds 時才不會留下
      // 以使用者身分跑的 server 讀不到的檔案
      mode_t mode = 0600;
      struct stat st {};
      bool have_owner = ::stat(like.c_str(), &st) == 0;
      if (have_owner) {
        mode = st.st_mode & 0777;
      } else {
        have_owner = ::stat(like.parent_path().c_str(), &st) == 0;
      }
      ::unlink(tmp.c_str());
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (fd < 0) {
        const int code = errno;
        error = posix_error("creating the temporary file", code);
        return code == EACCES || code == EPERM || code == EROFS ? step_e::blocked : step_e::failed;
      }
      if (have_owner && (st.st_uid != ::geteuid() || st.st_gid != ::getegid()) && ::fchown(fd, st.st_uid, st.st_gid) != 0) {
        errno = 0;  // 不是 root 時改不了，維持自己的
      }
      ::fchmod(fd, mode);  // 擁有者固定不是自己的掛載（NTFS／exFAT 資料碟）改不了，不影響存檔；建檔時已經是 0600
      int code = 0;
      const char *p = text.data();
      std::size_t left = text.size();
      while (code == 0 && left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          code = n < 0 ? errno : ENOSPC;
          break;
        }
        p += n;
        left -= (std::size_t) n;
      }
      if (code == 0 && ::fsync(fd) != 0) {
        code = errno;
      }
      ::close(fd);
      if (code != 0) {
        error = posix_error("writing the temporary file", code);
        ::unlink(tmp.c_str());
        return step_e::failed;
      }
      return step_e::ok;
    }

    step_e move_into_place(const fs::path &tmp, const fs::path &file, std::string &error) {
      if (::rename(tmp.c_str(), file.c_str()) == 0) {
        return step_e::ok;
      }
      const int code = errno;
      error = posix_error("renaming the file", code);
      return code == EBUSY || code == EXDEV || code == EACCES || code == EPERM ? step_e::blocked : step_e::failed;
    }
#endif

    // 照舊直接覆寫（不是原子的）：只用在不准建檔、換不了檔案的地方，至少不會讓配對存不進去
    bool write_in_place(const fs::path &file, std::string_view text, const std::string &reason, std::string &error) {
      std::ofstream out(file, std::ios::binary | std::ios::trunc);
      out.write(text.data(), (std::streamsize) text.size());
      out.flush();
      if (!out) {
        error = reason + "; writing in place also failed";
        return false;
      }
      error = reason + "; wrote in place instead";
      return true;
    }

    bool put(const fs::path &file, const fs::path &like, std::string_view text, const validator_t &valid, std::string &error) {
      if (is_link(file)) {
        return write_in_place(file, text, "the file is a link or not a regular file", error);
      }
      // 檔名帶行程編號：server 和 --creds 同時寫時不會互相踩到暫存檔
      const fs::path tmp = with_suffix(file, ".tmp" + std::to_string(process_id()));
      std::string why;
      bool restricted = false;
      switch (write_new(tmp, like, text, why, true, restricted)) {
        case step_e::failed:
          error = why;
          return false;
        case step_e::blocked:
          return write_in_place(file, text, why, error);
        case step_e::ok:
          break;
      }
      std::error_code ec;
      auto check = slurp(tmp);
      if (restricted && (!check || *check != text || !valid(*check))) {
        // §REVIEW-1204：收緊的權限讓這個行程自己讀不回來時，用繼承的權限重寫一次。任何情況都不可以因為權限存不了配對
        fs::remove(tmp, ec);
        if (write_new(tmp, like, text, why, false, restricted) == step_e::ok) {
          check = slurp(tmp);
        }
      }
      if (!check || *check != text || !valid(*check)) {
        fs::remove(tmp, ec);
        error = "the temporary file did not read back correctly";
        return false;
      }
      const step_e moved = move_into_place(tmp, file, why);
      if (moved == step_e::ok) {
        return true;
      }
      fs::remove(tmp, ec);
      if (moved == step_e::blocked) {
        return write_in_place(file, text, why, error);
      }
      error = why;
      return false;
    }

    // 更新 .bak；更新不了就刪掉舊的。舊的可能還有剛取消配對的裝置或舊密碼，寧可沒有備份
    bool refresh_backup(const fs::path &file, const fs::path &like, std::string_view text, const validator_t &valid, std::string &error) {
      const fs::path backup = backup_path(file);
      if (put(backup, like, text, valid, error)) {
        error.clear();
        return true;
      }
      std::error_code ec;
      fs::remove(backup, ec);
      error = "the backup copy was not written: " + error;
      if (fs::exists(backup, ec)) {
        error += " (and the outdated one could not be removed)";
      }
      return false;
    }
  }  // namespace

  std::mutex &rmw_mutex() {
    static std::mutex mutex;
    return mutex;
  }

#ifdef _WIN32
  void set_new_file_sd(new_file_sd_t provider) {
    g_new_file_sd.store(provider, std::memory_order_release);
  }
#endif

  fs::path backup_path(const fs::path &file) {
    return with_suffix(file, ".bak");
  }

  loaded_t load(const fs::path &file, const validator_t &valid) {
    loaded_t result;
    std::error_code ec;
    result.existed = fs::exists(file, ec) || ec;  // 查不出來時當成存在：寧可不寫，也不要當成第一次安裝
    if (!result.existed) {
      return result;
    }
    auto text = slurp(file);
    for (int i = 0; !text && i < 5; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      text = slurp(file);
    }
    result.unreadable = !text;
    if (text && !text->empty() && valid(*text)) {
      result.from = source_e::main;
      result.text = std::move(*text);
      return result;
    }
    if (auto backup = slurp(backup_path(file)); backup && !backup->empty() && valid(*backup)) {
      result.from = source_e::backup;
      result.text = std::move(*backup);
    }
    return result;
  }

  bool store(const fs::path &file, std::string_view text, const validator_t &valid, std::string &error) {
    error.clear();
    if (text.empty() || !valid(std::string {text})) {
      error = "the new content is not valid";
      return false;
    }
    const fs::path target = real_path(file);
    if (const auto old = slurp(target); old && !old->empty() && !valid(*old)) {
      // 手改時少打一個符號也會走到這裡：覆寫之前把原本的內容另存一份，使用者的修改才不會不見
      const auto anything = [](const std::string &) {
        return true;
      };
      std::string ignored;
      put(with_suffix(file, ".damaged"), target, *old, anything, ignored);
    }
    // §REVIEW-1215 R021：不修——改成備份更新失敗就讓整次儲存失敗，會在 .bak 暫時被別的程式鎖住時連配對與密碼都存不進主檔
    if (!put(target, target, text, valid, error)) {
      return false;
    }
    if (std::string why; !refresh_backup(file, target, text, valid, why)) {
      error += (error.empty() ? "" : "; ") + why;
    }
    return true;
  }

  bool ensure_backup(const fs::path &file, std::string_view text, const validator_t &valid, std::string &error) {
    error.clear();
    if (const auto have = slurp(backup_path(file)); have && *have == text) {
      return true;
    }
    return refresh_backup(file, real_path(file), text, valid, error);
  }

  void remove_leftovers(const fs::path &file) {
    const fs::path::string_type base = file.filename().native();
    const fs::path::string_type mark = fs::path(".tmp").native();
    std::error_code ec;
    for (fs::directory_iterator it(file.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
      const fs::path::string_type name = it->path().filename().native();
      if (name.size() <= base.size() || name.compare(0, base.size(), base) != 0 || name.find(mark, base.size()) == fs::path::string_type::npos) {
        continue;
      }
      std::error_code ignored;
      const auto written = fs::last_write_time(it->path(), ignored);
      if (!ignored && fs::file_time_type::clock::now() - written > std::chrono::minutes(1)) {
        fs::remove(it->path(), ignored);
      }
    }
  }
}  // namespace state_file
