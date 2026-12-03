/**
 * @file src/state_file.cpp
 * @brief 配對清單與 Web UI 帳密檔的安全讀寫（說明見 state_file.h）。
 */
// standard includes
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <system_error>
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
    /// 寫暫存檔的結果。no_access＝這個目錄不准建檔（可以改成直接覆寫）；failed＝寫到一半失敗（例如磁碟滿），
    /// 這時直接覆寫會把還好好的舊檔也弄壞，所以不可以退回覆寫。
    enum class wrote_e {
      ok,
      no_access,
      failed
    };

    std::optional<std::string> slurp(const fs::path &file) {
      std::ifstream in(file, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (in.bad()) {
        return std::nullopt;
      }
      return text;
    }

    fs::path with_suffix(const fs::path &file, const char *suffix) {
      fs::path out = file;
      out += suffix;
      return out;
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

#ifdef _WIN32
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

    wrote_e write_new(const fs::path &tmp, const fs::path &like, std::string_view text, std::string &error) {
      DeleteFileW(tmp.c_str());  // CREATE_ALWAYS 開到既有檔案時不會套用新的權限
      auto sd = dacl_of(like);
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd.empty() ? nullptr : sd.data(), FALSE};
      HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = win_error("creating the temporary file", code);
        return code == ERROR_ACCESS_DENIED || code == ERROR_WRITE_PROTECT ? wrote_e::no_access : wrote_e::failed;
      }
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
        return wrote_e::failed;
      }
      return wrote_e::ok;
    }

    bool move_into_place(const fs::path &tmp, const fs::path &file, std::string &error) {
      std::error_code ec;
      if (fs::exists(file, ec)) {
        // ReplaceFileW 會保留被取代檔案的權限
        if (ReplaceFileW(file.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) {
          return true;
        }
        error = win_error("replacing the file", GetLastError());
        return false;
      }
      if (MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
      }
      error = win_error("renaming the file", GetLastError());
      return false;
    }
#else
    std::string posix_error(const char *what, int code) {
      return std::string {what} + " failed: " + std::strerror(code);
    }

    wrote_e write_new(const fs::path &tmp, const fs::path &like, std::string_view text, std::string &error) {
      mode_t mode = 0600;
      struct stat st {};
      const bool have_like = ::stat(like.c_str(), &st) == 0;
      if (have_like) {
        mode = st.st_mode & 0777;
      }
      ::unlink(tmp.c_str());
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (fd < 0) {
        const int code = errno;
        error = posix_error("creating the temporary file", code);
        return code == EACCES || code == EPERM || code == EROFS ? wrote_e::no_access : wrote_e::failed;
      }
      // 用 root 執行 --creds 時，檔案要留給原本的擁有者，否則以使用者身分跑的 server 下次就讀不到。不是 root 時改不了，維持自己的
      if (have_like && (st.st_uid != ::geteuid() || st.st_gid != ::getegid()) && ::fchown(fd, st.st_uid, st.st_gid) != 0) {
        errno = 0;
      }
      ::fchmod(fd, mode);
      int code = 0;
      const char *p = text.data();
      std::size_t left = text.size();
      while (left > 0) {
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
        return wrote_e::failed;
      }
      return wrote_e::ok;
    }

    bool move_into_place(const fs::path &tmp, const fs::path &file, std::string &error) {
      if (::rename(tmp.c_str(), file.c_str()) == 0) {
        return true;
      }
      error = posix_error("renaming the file", errno);
      return false;
    }
#endif

    // 不准在這個目錄建檔，或替換不了（檔案被單獨掛進容器、被別的程式開著）時照舊直接覆寫，至少不會讓配對存不進去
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
      const fs::path tmp = with_suffix(file, ".tmp");
      std::string why;
      switch (write_new(tmp, like, text, why)) {
        case wrote_e::failed:
          error = why;
          return false;
        case wrote_e::no_access:
          return write_in_place(file, text, why, error);
        case wrote_e::ok:
          break;
      }
      std::error_code ec;
      const auto check = slurp(tmp);
      if (!check || *check != text || !valid(*check)) {
        fs::remove(tmp, ec);
        error = "the temporary file did not read back correctly";
        return false;
      }
      if (move_into_place(tmp, file, why)) {
        return true;
      }
      fs::remove(tmp, ec);
      return write_in_place(file, text, why, error);
    }
  }  // namespace

  std::mutex &rmw_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  fs::path backup_path(const fs::path &file) {
    return with_suffix(file, ".bak");
  }

  loaded_t load(const fs::path &file, const validator_t &valid) {
    loaded_t result;
    std::error_code ec;
    result.existed = fs::exists(file, ec);
    if (!result.existed) {
      return result;
    }
    if (auto text = slurp(file); text && !text->empty() && valid(*text)) {
      result.from = source_e::main;
      result.text = std::move(*text);
      return result;
    }
    if (auto text = slurp(backup_path(file)); text && !text->empty() && valid(*text)) {
      result.from = source_e::backup;
      result.text = std::move(*text);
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
    if (!put(target, target, text, valid, error)) {
      return false;
    }
    std::string why;
    if (!put(backup_path(file), target, text, valid, why)) {
      error += (error.empty() ? "" : "; ") + ("the backup copy was not written: " + why);
    }
    return true;
  }

  bool ensure_backup(const fs::path &file, std::string_view text, const validator_t &valid, std::string &error) {
    error.clear();
    if (const auto have = slurp(backup_path(file)); have && *have == text) {
      return true;
    }
    return put(backup_path(file), real_path(file), text, valid, error);
  }
}  // namespace state_file
