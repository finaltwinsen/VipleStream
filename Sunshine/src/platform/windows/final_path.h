/**
 * @file src/platform/windows/final_path.h
 * @brief §REVIEW-1224 S2-4、R014：開檔之後問系統「開到的到底是哪一個」，用來確認路徑沒有經過連結跑到別的資料夾。
 *
 * MinGW 的 fs::canonical／weakly_canonical 只整理字串，不解開目錄連結（junction），fs::is_symlink 也認不出來
 * （2026-12-22、12-23 實測，GCC 15.2）。凡是「這個檔真的在某個資料夾底下嗎」的檢查都要用這裡的，不能只比字串。
 */
#pragma once

#ifdef _WIN32

  #include <array>
  #include <cstddef>
  #include <filesystem>
  #include <string>
  #include <utility>
  #include <windows.h>

namespace platf::final_path {

  /// 開著的 handle 現在的完整路徑（連結都已解析，結尾沒有分隔符號）。flags＝VOLUME_NAME_*｜FILE_NAME_*。拿不到回空字串。
  inline std::wstring of_handle(HANDLE h, DWORD flags) {
    std::wstring buf(1024, L'\0');
    for (int tries = 0; tries < 4; tries++) {
      const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), flags);
      if (n == 0) {
        return {};
      }
      if (n < buf.size()) {
        buf.resize(n);
        while (!buf.empty() && buf.back() == L'\\') {
          buf.pop_back();
        }
        return buf;
      }
      buf.resize(static_cast<std::size_t>(n) + 1);
    }
    return {};
  }

  /// p 打開之後真正的位置：[0]＝正規化名稱、[1]＝開檔時的名稱（有些網路磁碟只拿得到後者）。用裝置路徑（\\Device\\…），
  /// 沒有磁碟機代號的磁碟區、subst 的磁碟機都拿得到。開不起來兩個都是空字串。
  inline std::array<std::wstring, 2> of(const std::filesystem::path &p) {
    const HANDLE h = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      return {};
    }
    std::array<std::wstring, 2> out {of_handle(h, VOLUME_NAME_NT | FILE_NAME_NORMALIZED), of_handle(h, VOLUME_NAME_NT | FILE_NAME_OPENED)};
    CloseHandle(h);
    return out;
  }

  /// p 本身是連結（junction、符號連結、掛載點），不是它指到的東西。不存在或查不到回 false。
  inline bool is_link(const std::filesystem::path &p) {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  }

  /// 一個資料夾真正的位置，拿來比對很多個檔案時只需要查一次。資料夾自己經過連結沒關係，比的是兩邊解析之後的位置。
  class base_t {
  public:
    explicit base_t(std::filesystem::path base):
        path_ {std::move(base)},
        real_ {of(path_)} {
    }

    /// 查得到這個資料夾的位置。部分第三方檔案系統查不到，要不要放行由呼叫端決定。
    bool known() const {
      return !real_[0].empty() || !real_[1].empty();
    }

    /// p 真正的位置在這個資料夾底下（或就是它）：*out＝資料夾加上解析過連結的相對路徑。不在底下、開不起來、查不到都回 false。
    bool contains(const std::filesystem::path &p, std::filesystem::path *out = nullptr) const {
      const auto real = of(p);
      for (std::size_t i = 0; i < real.size(); i++) {
        const auto &b = real_[i];
        const auto &t = real[i];
        if (b.empty() || t.empty()) {
          continue;  // 兩邊要用同一種名稱比
        }
        if (t.size() < b.size() || CompareStringOrdinal(t.data(), static_cast<int>(b.size()), b.data(), static_cast<int>(b.size()), TRUE) != CSTR_EQUAL) {
          return false;
        }
        if (t.size() > b.size() && t[b.size()] != L'\\') {
          return false;
        }
        if (out) {
          *out = t.size() == b.size() ? path_ : path_ / std::filesystem::path(t.substr(b.size() + 1));
        }
        return true;
      }
      return false;
    }

  private:
    std::filesystem::path path_;
    std::array<std::wstring, 2> real_;
  };

}  // namespace platf::final_path

#endif
