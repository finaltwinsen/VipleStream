/**
 * @file src/platform/windows/vr_win_guard.cpp
 * @brief 異色瞳（Windows）場次守護：純邏輯、安全檔案操作與切換／還原流程。規則見標頭；真正的登錄與模擬身分在 vr_win_guard_ops.cpp。
 *
 * 這個檔不依賴 Boost 與 server 的全域狀態（單元測試 tests/unit/test_vr_win_guard.cpp 直接編它）。
 */
// standard includes
#include "src/platform/windows/vr_win_guard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <thread>

// lib includes
#include <nlohmann/json.hpp>

// platform includes
#include <Windows.h>

namespace fs = std::filesystem;
using json = nlohmann::json;
using ojson = nlohmann::ordered_json;

namespace platf::win_vr {

  const char *io_name(io_e e) {
    switch (e) {
      case io_e::ok:
        return "ok";
      case io_e::missing:
        return "missing";
      case io_e::exists:
        return "exists";
      case io_e::changed:
        return "changed";
      case io_e::unsafe:
        return "unsafe";
      case io_e::too_big:
        return "too-big";
      case io_e::no_user:
        return "no-user";
      default:
        return "failed";
    }
  }

  // ── 純函式 ────────────────────────────────────────────────────────────

  std::string path_u8(const fs::path &p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
  }

  fs::path path_from_u8(const std::string &s) {
    return fs::path(std::u8string(s.begin(), s.end()));
  }

  std::string sha256_hex(std::string_view data) {
    static constexpr uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const auto rotr = [](uint32_t x, int n) {
      return (x >> n) | (x << (32 - n));
    };
    const auto block = [&](const unsigned char *p) {
      uint32_t w[64];
      for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t) p[i * 4] << 24 | (uint32_t) p[i * 4 + 1] << 16 | (uint32_t) p[i * 4 + 2] << 8 | (uint32_t) p[i * 4 + 3];
      }
      for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
      }
      uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
      for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + S1 + ch + k[i] + w[i];
        const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
      }
      h[0] += a;
      h[1] += b;
      h[2] += c;
      h[3] += d;
      h[4] += e;
      h[5] += f;
      h[6] += g;
      h[7] += hh;
    };
    const auto *bytes = reinterpret_cast<const unsigned char *>(data.data());
    const size_t full = data.size() / 64 * 64;
    for (size_t off = 0; off < full; off += 64) {
      block(bytes + off);
    }
    // 尾端：剩下的位元組＋0x80＋補零＋64 位元長度（一或兩個區塊）
    unsigned char tail[128] = {};
    const size_t rest = data.size() - full;
    if (rest) {
      std::memcpy(tail, bytes + full, rest);
    }
    tail[rest] = 0x80;
    const size_t tail_len = rest < 56 ? 64 : 128;
    const uint64_t bits = (uint64_t) data.size() * 8;
    for (int i = 0; i < 8; ++i) {
      tail[tail_len - 1 - i] = (unsigned char) (bits >> (i * 8));
    }
    block(tail);
    if (tail_len == 128) {
      block(tail + 64);
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint32_t v : h) {
      for (int s = 28; s >= 0; s -= 4) {
        out.push_back(hex[(v >> s) & 0xf]);
      }
    }
    return out;
  }

  std::string oddeye_layer_manifest_json(const fs::path &layer_dll, uint32_t steam_appid) {
    // 與 Linux 的 guard_layer_manifest_json（vr_linux_guard.cpp）同一份內容，只有 library_path 換成 Windows 的 dll
    json layer = {
      {"name", kLayerName},
      {"type", "GLOBAL"},
      {"library_path", path_u8(layer_dll)},
      {"api_version", "1.3.0"},
      {"implementation_version", "2"},
      {"description", "VipleStream dual-GPU layer: one eye per graphics card (only during a VipleStream VR session)"},
      // implicit layer 一定要有 disable_environment：使用者或開發時的緊急關閉
      {"disable_environment", {{"VIPLE_VR_LAYER_DISABLE", "1"}}},
    };
    if (steam_appid != 0) {
      // Steam 對它開的遊戲整棵行程都設 SteamAppId：只有這一場的遊戲會載入（layer 另外還會跟 server 核對一次）
      layer["enable_environment"] = {{"SteamAppId", std::to_string(steam_appid)}};
    }
    const json j = {{"file_format_version", "1.2.0"}, {"layer", layer}};
    return j.dump(2) + "\n";
  }

  std::string oddeye_dxvk_conf(bool hide_nvidia_gpu) {
    // DXVK 預設把 NVIDIA 偽裝成 AMD（避免遊戲以為有 NVAPI）；桌球看到 AMD 會走別的路徑、球桌變白（12-08 host 實測）
    return std::string("# Placed by VipleStream for a VR session; removed when the session ends.\n") +
           "dxgi.hideNvidiaGpu = " + (hide_nvidia_gpu ? "True" : "False") + "\n" +
           // 桌面上的鏡像視窗不等螢幕更新：頭盔的節拍由 runtime 給，遊戲若把 Present 設成垂直同步，會被主機螢幕拖慢
           "dxgi.syncInterval = 0\n";
  }

  namespace {
    std::string_view strip_bom(std::string_view s) {
      if (s.size() >= 3 && (unsigned char) s[0] == 0xEF && (unsigned char) s[1] == 0xBB && (unsigned char) s[2] == 0xBF) {
        s.remove_prefix(3);
      }
      return s;
    }
  }  // namespace

  bool oddeye_vrpath_switch(const std::string &original, const fs::path &oc_dir, std::string *out, bool *runtime_existed, std::string *orig_runtime, std::string *err) {
    try {
      const std::string_view s = strip_bom(original);
      ojson j;
      *runtime_existed = false;
      orig_runtime->clear();
      if (s.find_first_not_of(" \t\r\n") == std::string_view::npos) {
        // 不存在（或空檔）：照 vrpathreg 的格式建一份（同 Linux 版）
        j = {{"config", ojson::array()}, {"external_drivers", nullptr}, {"jsonid", "vrpathreg"}, {"log", ojson::array()}, {"version", 1}};
      } else {
        j = ojson::parse(s, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
          if (err) {
            *err = "openvrpaths.vrpath is not a JSON object; not touching it";
          }
          return false;
        }
        if (j.contains("runtime")) {
          *runtime_existed = true;
          *orig_runtime = j["runtime"].dump();
        }
      }
      j["runtime"] = ojson::array({path_u8(oc_dir)});
      // 無 BOM：dump 出來的就是純 UTF-8，前面不加任何東西
      *out = j.dump(1, '\t') + "\n";
      return true;
    } catch (const std::exception &e) {
      if (err) {
        *err = std::string("openvrpaths.vrpath: ") + e.what();
      }
      return false;
    }
  }

  vrpath_restore_e oddeye_vrpath_restore(const std::string &current, const std::string &written_runtime, bool runtime_existed, const std::string &orig_runtime, const std::string &created_sha256, std::string *out) {
    if (!created_sha256.empty() && sha256_hex(current) == created_sha256) {
      return vrpath_restore_e::remove_file;
    }
    try {
      ojson j = ojson::parse(strip_bom(current), nullptr, false);
      const ojson ours = ojson::parse(written_runtime, nullptr, false);
      if (j.is_discarded() || !j.is_object() || ours.is_discarded() || !j.contains("runtime") || j["runtime"] != ours) {
        return vrpath_restore_e::skip_changed;
      }
      if (runtime_existed) {
        const ojson o = ojson::parse(orig_runtime, nullptr, false);
        if (o.is_discarded()) {
          return vrpath_restore_e::skip_changed;
        }
        j["runtime"] = o;
      } else {
        j.erase("runtime");
      }
      *out = j.dump(1, '\t') + "\n";
      return vrpath_restore_e::put_back;
    } catch (const std::exception &) {
      return vrpath_restore_e::skip_changed;
    }
  }

  // ── 安全檔案操作 ──────────────────────────────────────────────────────

  namespace safefs {
    namespace {
      struct h_t {
        HANDLE h = INVALID_HANDLE_VALUE;

        h_t() = default;

        explicit h_t(HANDLE v):
            h(v) {
        }

        h_t(const h_t &) = delete;
        h_t &operator=(const h_t &) = delete;

        ~h_t() {
          if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
          }
        }

        explicit operator bool() const {
          return h && h != INVALID_HANDLE_VALUE;
        }

        void reset(HANDLE v) {
          if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
          }
          h = v;
        }
      };

      void set_why(std::string *why, const std::string &s) {
        if (why) {
          *why = s;
        }
      }

      std::string err_str(const char *what) {
        return std::string(what) + " err=" + std::to_string(GetLastError());
      }

      /// 比對用：斜線、大小寫、`\\?\` 前綴、尾端反斜線
      std::wstring norm(std::wstring s) {
        if (s.starts_with(L"\\\\?\\")) {
          s.erase(0, 4);
        }
        for (wchar_t &c : s) {
          c = c == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(c));
        }
        while (s.size() > 3 && s.back() == L'\\') {
          s.pop_back();
        }
        if (s.size() == 3 && s[1] == L':' && s[2] == L'\\') {
          s.pop_back();
        }
        return s;
      }

      /// 已開 handle 的最終路徑；UNC 回空
      std::wstring final_path(HANDLE h) {
        std::wstring buf(1024, L'\0');
        DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n >= buf.size()) {
          buf.resize(n + 1);
          n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        }
        if (n == 0 || n >= buf.size()) {
          return {};
        }
        buf.resize(n);
        if (buf.starts_with(L"\\\\?\\UNC\\")) {
          return {};
        }
        return buf;
      }

      bool same_final(HANDLE h, const fs::path &p) {
        const std::wstring f = final_path(h);
        return !f.empty() && norm(f) == norm(fs::path(p).make_preferred().lexically_normal().wstring());
      }

      /// 只收「磁碟代號:\」開頭、非網路磁碟、沒有 `..` 的絕對路徑
      bool local_abs(const fs::path &p) {
        const std::wstring s = p.wstring();
        if (s.size() < 4 || !std::iswalpha(s[0]) || s[1] != L':' || (s[2] != L'\\' && s[2] != L'/')) {
          return false;
        }
        for (const auto &part : p) {
          if (part == L"..") {
            return false;
          }
        }
        const wchar_t root[] = {s[0], L':', L'\\', L'\0'};
        return GetDriveTypeW(root) != DRIVE_REMOTE;
      }

      bool tag_info(HANDLE h, DWORD &attrs) {
        FILE_ATTRIBUTE_TAG_INFO tag {};
        if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
          return false;
        }
        attrs = tag.FileAttributes;
        return true;
      }

      io_e open_err() {
        const DWORD e = GetLastError();
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? io_e::missing : io_e::failed;
      }

      /// 父目錄：不跟隨 reparse point、要是目錄、最終路徑相符。握著 handle、不給 FILE_SHARE_DELETE：操作期間目錄不能被改名／刪除
      io_e open_dir(const fs::path &dir, h_t &out, std::string *why) {
        // 一定要有 FILE_LIST_DIRECTORY：只要 FILE_READ_ATTRIBUTES 的 handle 不參與共享檢查，別人照樣能把這個目錄改名
        // （12-08 開發機實測：只有屬性存取時改名成功；加上 FILE_LIST_DIRECTORY 後改名回 ERROR_SHARING_VIOLATION，
        // 祖先目錄則兩種都改不了名＝ERROR_ACCESS_DENIED）
        out.reset(CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!out) {
          const io_e r = open_err();
          set_why(why, err_str("open dir"));
          return r;
        }
        DWORD attrs = 0;
        if (!tag_info(out.h, attrs) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
          set_why(why, "directory is a reparse point or not a directory");
          return io_e::unsafe;
        }
        if (!same_final(out.h, dir)) {
          set_why(why, "directory path resolves elsewhere");
          return io_e::unsafe;
        }
        return io_e::ok;
      }

      /// 已開的目標檔：不是 reparse point、不是目錄、只有一個硬連結、最終路徑相符
      io_e check_file(HANDLE h, const fs::path &p, std::string *why) {
        DWORD attrs = 0;
        if (!tag_info(h, attrs) || (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
          set_why(why, "file is a reparse point or a directory");
          return io_e::unsafe;
        }
        BY_HANDLE_FILE_INFORMATION bi {};
        if (!GetFileInformationByHandle(h, &bi)) {
          set_why(why, err_str("file info"));
          return io_e::failed;
        }
        if (bi.nNumberOfLinks != 1) {
          set_why(why, "file has " + std::to_string(bi.nNumberOfLinks) + " hard links");
          return io_e::unsafe;
        }
        if (!same_final(h, p)) {
          set_why(why, "file path resolves elsewhere");
          return io_e::unsafe;
        }
        return io_e::ok;
      }

      bool delete_by_handle(HANDLE h) {
        FILE_DISPOSITION_INFO di {TRUE};
        return SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof(di)) != FALSE;
      }

      bool write_all(HANDLE h, const std::string &data) {
        size_t done = 0;
        while (done < data.size()) {
          DWORD n = 0;
          const DWORD want = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 20));
          if (!WriteFile(h, data.data() + done, want, &n, nullptr) || n == 0) {
            return false;
          }
          done += n;
        }
        return FlushFileBuffers(h) != FALSE;
      }

      io_e read_handle(HANDLE h, size_t cap, std::string &out, std::string *why) {
        LARGE_INTEGER size {};
        if (!GetFileSizeEx(h, &size) || size.QuadPart < 0) {
          set_why(why, err_str("size"));
          return io_e::failed;
        }
        if (static_cast<uint64_t>(size.QuadPart) > cap) {
          set_why(why, "file larger than " + std::to_string(cap) + " bytes");
          return io_e::too_big;
        }
        out.resize(static_cast<size_t>(size.QuadPart));
        size_t got = 0;
        while (got < out.size()) {
          DWORD n = 0;
          if (!ReadFile(h, out.data() + got, static_cast<DWORD>(std::min<size_t>(out.size() - got, 1u << 20)), &n, nullptr)) {
            set_why(why, err_str("read"));
            return io_e::failed;
          }
          if (n == 0) {
            break;
          }
          got += n;
        }
        out.resize(got);
        return io_e::ok;
      }

      std::atomic<unsigned long> g_tmp_seq {0};
    }  // namespace

    io_e read(const fs::path &p, size_t cap, std::string &out, std::string *why) {
      out.clear();
      if (!local_abs(p)) {
        set_why(why, "not a local absolute path");
        return io_e::unsafe;
      }
      h_t h {CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
      if (!h) {
        const io_e r = open_err();
        set_why(why, err_str("open"));
        return r;
      }
      if (const io_e c = check_file(h.h, p, why); c != io_e::ok) {
        return c;
      }
      return read_handle(h.h, cap, out, why);
    }

    io_e write_replace(const fs::path &p, const std::string &data, std::string *why) {
      if (!local_abs(p) || !p.has_filename()) {
        set_why(why, "not a local absolute path");
        return io_e::unsafe;
      }
      h_t dir;
      if (const io_e r = open_dir(p.parent_path(), dir, why); r != io_e::ok) {
        return r;
      }
      {
        // 目標已存在：不可是 reparse point、目錄或多重硬連結
        h_t cur {CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
        if (cur) {
          if (const io_e c = check_file(cur.h, p, why); c != io_e::ok) {
            return c;
          }
        } else if (open_err() != io_e::missing) {
          set_why(why, err_str("open target"));
          return io_e::failed;
        }
      }
      const std::wstring name = p.filename().wstring();
      const fs::path tmp = p.parent_path() / (L"." + name + L".viple-tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++g_tmp_seq));
      h_t t {CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
      if (!t) {
        set_why(why, err_str("create tmp"));
        return io_e::failed;
      }
      if (!same_final(t.h, tmp)) {
        delete_by_handle(t.h);
        set_why(why, "tmp path resolves elsewhere");
        return io_e::unsafe;
      }
      if (!write_all(t.h, data)) {
        set_why(why, err_str("write"));
        delete_by_handle(t.h);
        return io_e::failed;
      }
      // 以暫存檔的 handle 改名蓋過目標：目標若是連結，換掉的是連結本身。kernel32 會把只有檔名的 FileName 當成相對於
      // 目前目錄（不是檔案所在目錄），所以給完整路徑；父目錄在這段期間被我們握著（不給 FILE_SHARE_DELETE），不能被換掉
      const std::wstring full = fs::path(p).make_preferred().wstring();
      std::vector<unsigned char> buf(sizeof(FILE_RENAME_INFO) + (full.size() + 1) * sizeof(wchar_t), 0);
      auto *ri = reinterpret_cast<FILE_RENAME_INFO *>(buf.data());
      ri->ReplaceIfExists = TRUE;
      ri->RootDirectory = nullptr;
      ri->FileNameLength = static_cast<DWORD>(full.size() * sizeof(wchar_t));
      std::memcpy(ri->FileName, full.data(), full.size() * sizeof(wchar_t));
      if (!SetFileInformationByHandle(t.h, FileRenameInfo, ri, static_cast<DWORD>(buf.size()))) {
        set_why(why, err_str("rename"));
        delete_by_handle(t.h);
        return io_e::failed;
      }
      return io_e::ok;
    }

    io_e create_new(const fs::path &p, const std::string &data, std::string *why) {
      if (!local_abs(p) || !p.has_filename()) {
        set_why(why, "not a local absolute path");
        return io_e::unsafe;
      }
      h_t dir;
      if (const io_e r = open_dir(p.parent_path(), dir, why); r != io_e::ok) {
        return r;
      }
      // CREATE_NEW：已存在（含懸空的符號連結）一律失敗，沒有「檢查→建立」的空窗
      h_t f {CreateFileW(p.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
      if (!f) {
        const DWORD e = GetLastError();
        set_why(why, "create err=" + std::to_string(e));
        return (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) ? io_e::exists : io_e::failed;
      }
      if (!same_final(f.h, p)) {
        delete_by_handle(f.h);
        set_why(why, "file path resolves elsewhere");
        return io_e::unsafe;
      }
      if (!write_all(f.h, data)) {
        set_why(why, err_str("write"));
        delete_by_handle(f.h);
        return io_e::failed;
      }
      return io_e::ok;
    }

    io_e remove_if(const fs::path &p, size_t cap, const std::function<bool(const std::string &)> &match, std::string *why) {
      if (!local_abs(p)) {
        set_why(why, "not a local absolute path");
        return io_e::unsafe;
      }
      // 不給寫入與刪除共享：核對內容到刪除之間沒有人能改它
      h_t h {CreateFileW(p.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
      if (!h) {
        const io_e r = open_err();
        set_why(why, err_str("open"));
        return r;
      }
      if (const io_e c = check_file(h.h, p, why); c != io_e::ok) {
        return c;
      }
      std::string data;
      const io_e r = read_handle(h.h, cap, data, why);
      if (r == io_e::too_big) {
        return io_e::changed;
      }
      if (r != io_e::ok) {
        return r;
      }
      if (!match(data)) {
        set_why(why, "content differs");
        return io_e::changed;
      }
      if (!delete_by_handle(h.h)) {
        set_why(why, err_str("delete"));
        return io_e::failed;
      }
      return io_e::ok;
    }

    io_e stat(const fs::path &p) {
      if (!local_abs(p)) {
        return io_e::unsafe;
      }
      h_t h {CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
      if (!h) {
        return open_err();
      }
      DWORD attrs = 0;
      if (!tag_info(h.h, attrs) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return io_e::unsafe;
      }
      return io_e::ok;
    }

    io_e create_dir(const fs::path &p, std::string *why) {
      if (!local_abs(p) || !p.has_filename()) {
        set_why(why, "not a local absolute path");
        return io_e::unsafe;
      }
      h_t parent;
      if (const io_e r = open_dir(p.parent_path(), parent, why); r != io_e::ok) {
        return r;
      }
      const bool created = CreateDirectoryW(p.c_str(), nullptr) != FALSE;
      if (!created && GetLastError() != ERROR_ALREADY_EXISTS) {
        set_why(why, err_str("mkdir"));
        return io_e::failed;
      }
      h_t self;
      if (const io_e r = open_dir(p, self, why); r != io_e::ok) {
        return r == io_e::missing ? io_e::failed : r;
      }
      return created ? io_e::ok : io_e::exists;
    }

    io_e remove_dir_if_empty(const fs::path &p) {
      if (!local_abs(p)) {
        return io_e::unsafe;
      }
      h_t h {CreateFileW(p.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
      if (!h) {
        return open_err();
      }
      DWORD attrs = 0;
      if (!tag_info(h.h, attrs) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || !same_final(h.h, p)) {
        return io_e::unsafe;
      }
      if (!delete_by_handle(h.h)) {
        return GetLastError() == ERROR_DIR_NOT_EMPTY ? io_e::exists : io_e::failed;
      }
      return io_e::ok;
    }
  }  // namespace safefs

  // ── 守護 ──────────────────────────────────────────────────────────────

  namespace {
    constexpr int kMarkerVersion = 1;
    constexpr const char *kMarkerKind = "viple-oddeye-guard";
    const std::string kTag = "[VIPLE-VR-ODDEYE-GUARD] ";
    constexpr size_t kCapSmall = 1u << 20;  // 標記檔、vrpath、manifest、dxvk.conf
    constexpr size_t kCapDll = 64u << 20;  // DXVK dll

    /// log 只印尾端（完整路徑含使用者名稱）
    std::string tail(const fs::path &p) {
      const std::string f = path_u8(p.filename());
      return f.empty() ? path_u8(p) : "..\\" + f;
    }

    const char *kind_name(reg_value_t::kind_e k) {
      switch (k) {
        case reg_value_t::kind_e::absent:
          return "absent";
        case reg_value_t::kind_e::sz:
          return "sz";
        case reg_value_t::kind_e::expand_sz:
          return "expand_sz";
        case reg_value_t::kind_e::dword:
          return "dword";
        default:
          return "other";
      }
    }

    reg_value_t::kind_e kind_from(const std::string &s) {
      if (s == "sz") {
        return reg_value_t::kind_e::sz;
      }
      if (s == "expand_sz") {
        return reg_value_t::kind_e::expand_sz;
      }
      if (s == "dword") {
        return reg_value_t::kind_e::dword;
      }
      if (s == "absent") {
        return reg_value_t::kind_e::absent;
      }
      return reg_value_t::kind_e::other;
    }

    /// key 的各層（`SOFTWARE` 之下）裡現在不存在的，由淺到深
    json missing_keys(guard_ops_t &ops, const std::string &key) {
      json out = json::array();
      size_t pos = key.find('\\');
      while (pos != std::string::npos) {
        pos = key.find('\\', pos + 1);
        const std::string pre = pos == std::string::npos ? key : key.substr(0, pos);
        if (!ops.reg_key_exists(pre)) {
          out.push_back(pre);
        }
      }
      return out;
    }

    /// 我們建的機碼：由深到淺、空的才刪
    void drop_created_keys(guard_ops_t &ops, const json &e) {
      if (!e.contains("created_keys") || !e["created_keys"].is_array()) {
        return;
      }
      const json &ks = e["created_keys"];
      for (auto it = ks.rbegin(); it != ks.rend(); ++it) {
        if (it->is_string() && !ops.reg_delete_key_if_empty(it->get<std::string>())) {
          break;
        }
      }
    }

    oddeye_guard_item_t restore_reg(guard_ops_t &ops, const json &e) {
      oddeye_guard_item_t r;
      const std::string key = e.at("key").get<std::string>();
      const std::string value = e.at("value").get<std::string>();
      const bool is_dword = e.at("type").get<std::string>() == "reg_dword";
      r.what = is_dword ? "HKLM\\" + key + " [" + tail(path_from_u8(value)) + "]" : "HKLM\\" + key + "\\" + value;
      const reg_value_t cur = ops.reg_get(key, value);
      if (cur.kind == reg_value_t::kind_e::absent) {
        r.action = "skipped-missing";
        r.detail = "value is gone; leaving it";
      } else {
        const bool ours = is_dword ? (cur.kind == reg_value_t::kind_e::dword && cur.dword == e.at("written").get<uint32_t>()) :
                                     ((cur.kind == reg_value_t::kind_e::sz || cur.kind == reg_value_t::kind_e::expand_sz) && cur.sz == e.at("written").get<std::string>());
        if (!ours) {
          r.action = "skipped-changed";
          r.detail = "changed since the session started; leaving it";
        } else {
          reg_value_t orig;
          orig.kind = kind_from(e.at("orig").get<std::string>());
          std::string why;
          bool ok;
          if (orig.kind == reg_value_t::kind_e::absent) {
            ok = ops.reg_delete_value(key, value, &why);
            r.action = ok ? "removed" : "failed";
          } else {
            if (orig.kind == reg_value_t::kind_e::dword) {
              orig.dword = e.at("orig_data").get<uint32_t>();
            } else {
              orig.sz = e.at("orig_data").get<std::string>();
            }
            ok = ops.reg_set(key, value, orig, &why);
            r.action = ok ? "restored" : "failed";
          }
          r.detail = why;
        }
      }
      if (r.action != "failed") {
        drop_created_keys(ops, e);
      }
      return r;
    }

    bool user_matches(guard_ops_t &ops, const std::string &marker_sid, oddeye_guard_item_t &r) {
      const std::string sid = ops.user_sid();
      if (sid.empty() || sid != marker_sid) {
        r.action = "failed";
        r.detail = sid.empty() ? "no console user; will retry" : "console user is not the session's user; will retry";
        return false;
      }
      return true;
    }

    void drop_created_dir(guard_ops_t &ops, const json &e) {
      const std::string d = e.value("created_dir", std::string());
      if (!d.empty()) {
        ops.remove_dir_if_empty(zone_e::user, path_from_u8(d));
      }
    }

    oddeye_guard_item_t restore_vrpath(guard_ops_t &ops, const json &e, const std::string &marker_sid) {
      oddeye_guard_item_t r;
      const fs::path p = path_from_u8(e.at("path").get<std::string>());
      r.what = tail(p);
      if (!user_matches(ops, marker_sid, r)) {
        return r;
      }
      std::string cur, why;
      const io_e rd = ops.read_file(zone_e::user, p, kCapSmall, cur, &why);
      if (rd == io_e::missing) {
        r.action = "skipped-missing";
        r.detail = "our file is gone; leaving it";
        drop_created_dir(ops, e);
        return r;
      }
      if (rd != io_e::ok) {
        r.action = rd == io_e::unsafe || rd == io_e::too_big ? "skipped-changed" : "failed";
        r.detail = std::string("read ") + io_name(rd) + (why.empty() ? "" : " (" + why + ")");
        return r;
      }
      const std::string created_sha = e.value("created_sha256", std::string());
      std::string out;
      if (e.contains("orig_blank_content") && e["orig_blank_content"].is_string()) {
        // §REVIEW-1215 R019：原本存在但只有空白的檔案，還原時要寫回原位元組，不能變成非空 JSON 骨架
        const ojson j = ojson::parse(strip_bom(cur), nullptr, false);
        const ojson ours = ojson::parse(e.at("written_runtime").get<std::string>(), nullptr, false);
        if (j.is_discarded() || !j.is_object() || ours.is_discarded() || !j.contains("runtime") || j["runtime"] != ours) {
          r.action = "skipped-changed";
          r.detail = "runtime changed since the session started; leaving it";
          return r;
        }
        out = e.at("orig_blank_content").get<std::string>();
        const io_e w = ops.write_file(zone_e::user, p, out, &why);
        r.action = w == io_e::ok ? "restored" : "failed";
        r.detail = w == io_e::ok ? "original blank file" : std::string(io_name(w)) + " " + why;
        return r;
      }
      switch (oddeye_vrpath_restore(cur, e.at("written_runtime").get<std::string>(), e.at("runtime_existed").get<bool>(), e.value("orig_runtime", std::string()), created_sha, &out)) {
        case vrpath_restore_e::skip_changed:
          r.action = "skipped-changed";
          r.detail = "runtime changed since the session started; leaving it";
          return r;
        case vrpath_restore_e::remove_file:
          {
            const io_e rm = ops.remove_file_if(zone_e::user, p, kCapSmall, [&](const std::string &s) {
              return sha256_hex(s) == created_sha;
            },
                                               &why);
            r.action = rm == io_e::ok ? "removed" : rm == io_e::missing ? "skipped-missing" :
                                                     (rm == io_e::changed || rm == io_e::unsafe) ? "skipped-changed" :
                                                                                                   "failed";
            r.detail = rm == io_e::ok ? "" : why;
            if (rm == io_e::ok || rm == io_e::missing) {
              drop_created_dir(ops, e);
            }
            return r;
          }
        case vrpath_restore_e::put_back:
          {
            const io_e w = ops.write_file(zone_e::user, p, out, &why);
            r.action = w == io_e::ok ? "restored" : "failed";
            r.detail = w == io_e::ok ? "runtime field only" : std::string(io_name(w)) + " " + why;
            return r;
          }
      }
      r.action = "failed";
      return r;
    }

    oddeye_guard_item_t restore_file(guard_ops_t &ops, const json &e, const std::string &marker_sid, bool *retryable = nullptr) {
      if (retryable) {
        *retryable = false;
      }
      oddeye_guard_item_t r;
      const fs::path p = path_from_u8(e.at("path").get<std::string>());
      const zone_e z = e.at("zone").get<std::string>() == "user" ? zone_e::user : zone_e::server;
      const std::string sha = e.at("sha256").get<std::string>();
      r.what = tail(p);
      if (z == zone_e::user && !user_matches(ops, marker_sid, r)) {
        return r;
      }
      std::string why;
      const io_e rm = ops.remove_file_if(z, p, kCapDll, [&](const std::string &s) {
        return sha256_hex(s) == sha;
      },
                                         &why);
      switch (rm) {
        case io_e::ok:
          r.action = "removed";
          break;
        case io_e::missing:
          r.action = "skipped-missing";
          r.detail = "our file is gone; leaving it";
          break;
        case io_e::changed:
        case io_e::unsafe:
          r.action = "skipped-changed";
          r.detail = "not the file we placed; leaving it" + (why.empty() ? std::string() : " (" + why + ")");
          break;
        default:
          r.action = "failed";
          r.detail = std::string(io_name(rm)) + " " + why;
          if (retryable && rm == io_e::failed) {
            *retryable = true;
          }
          break;
      }
      return r;
    }

    /// DXVK 寫在遊戲 exe 旁的 log：切換時就有的不動；這一場產生的刪掉。內容不是我們的，不核對雜湊。
    /// 刪不掉（被鎖住、讀不完）只回報、不記 failed：一個 log 不該讓標記檔一直留著、擋住下一場
    oddeye_guard_item_t restore_dxvk_log(guard_ops_t &ops, const json &e, const std::string &marker_sid) {
      oddeye_guard_item_t r;
      const fs::path p = path_from_u8(e.at("path").get<std::string>());
      r.what = tail(p);
      if (e.at("existed").get<bool>()) {
        r.action = "skipped-existed";
        r.detail = "was there before the session; leaving it";
        return r;
      }
      if (!user_matches(ops, marker_sid, r)) {
        return r;
      }
      std::string why;
      const io_e rm = ops.remove_file_if(zone_e::user, p, kCapDll, [](const std::string &) {
        return true;
      },
                                         &why);
      switch (rm) {
        case io_e::ok:
          r.action = "removed";
          break;
        case io_e::missing:
          r.action = "skipped-missing";
          r.detail = "DXVK did not write it";
          break;
        case io_e::unsafe:
          r.action = "skipped-changed";
          r.detail = "not a plain file; leaving it" + (why.empty() ? std::string() : " (" + why + ")");
          break;
        default:
          r.action = "skipped-busy";
          r.detail = std::string("cannot remove: ") + io_name(rm) + (why.empty() ? std::string() : " " + why);
          break;
      }
      return r;
    }

    oddeye_guard_item_t restore_one(guard_ops_t &ops, const json &e, const std::string &marker_sid, bool *retryable = nullptr) {
      if (retryable) {
        *retryable = false;
      }
      try {
        const std::string type = e.at("type").get<std::string>();
        if (type == "reg_sz" || type == "reg_dword") {
          return restore_reg(ops, e);
        }
        if (type == "vrpath") {
          return restore_vrpath(ops, e, marker_sid);
        }
        if (type == "file") {
          return restore_file(ops, e, marker_sid, retryable);
        }
        if (type == "dxvk_log") {
          return restore_dxvk_log(ops, e, marker_sid);
        }
        return {"?", "failed", "unknown entry type " + type};
      } catch (const std::exception &ex) {
        return {"?", "failed", std::string("damaged entry: ") + ex.what()};
      }
    }

    bool remove_marker(guard_ops_t &ops, const oddeye_guard_paths_t &paths, std::string *why) {
      const io_e r = ops.remove_file_if(zone_e::server, paths.marker, kCapSmall, [](const std::string &) {
        return true;
      },
                                        why);
      return r == io_e::ok || r == io_e::missing;
    }
  }  // namespace

  bool oddeye_guard_pending(guard_ops_t &ops, const oddeye_guard_paths_t &paths) {
    return ops.stat(zone_e::server, paths.marker) != io_e::missing;
  }

  oddeye_guard_result_t oddeye_guard_restore(guard_ops_t &ops, const oddeye_guard_paths_t &paths, const restore_retry_t &retry) {
    oddeye_guard_result_t res;
    if (!oddeye_guard_pending(ops, paths)) {
      res.ok = true;
      return res;
    }
    std::string text, why;
    if (const io_e rd = ops.read_file(zone_e::server, paths.marker, kCapSmall, text, &why); rd != io_e::ok) {
      res.error = std::string("cannot read the marker: ") + io_name(rd) + " " + why;
      ops.log(true, kTag + res.error);
      return res;
    }
    json m = json::parse(text, nullptr, false);
    if (m.is_discarded() || !m.is_object() || !m.contains("entries") || !m["entries"].is_array() || m.value("kind", std::string()) != kMarkerKind) {
      // 同 Linux 版：標記檔壞了就不動任何東西，改名留給人看
      res.error = "marker is damaged; leaving everything as it is";
      ops.log(true, kTag + res.error);
      fs::path damaged = paths.marker;
      damaged += ".damaged";
      for (int i = 1; i < 100; ++i) {
        if (ops.stat(zone_e::server, damaged) == io_e::missing) {
          break;
        }
        damaged = paths.marker;
        damaged += ".damaged." + std::to_string(i);
      }
      std::string why;
      const io_e w = ops.write_file(zone_e::server, damaged, text, &why);
      if (w == io_e::ok) {
        remove_marker(ops, paths, nullptr);
      } else {
        // §REVIEW-1215 R019：備份失敗（磁碟滿、權限等）不可以刪原標記檔，否則損壞內容遺失；保留 marker 下次再試
        res.error += std::string("; cannot back up damaged marker: ") + io_name(w) + (why.empty() ? "" : " " + why);
        ops.log(true, kTag + res.error);
      }
      return res;
    }
    const std::string sid = m.value("user_sid", std::string());
    auto log_item = [&](const oddeye_guard_item_t &r) {
      ops.log(r.action == "failed", kTag + "restore " + r.what + " result=" + r.action + (r.detail.empty() ? "" : " (" + r.detail + ")"));
    };
    struct tracked_t {
      json entry;
      size_t item_idx = 0;
      bool retryable = false;
    };
    std::vector<tracked_t> tracked;
    std::vector<size_t> pending_retry;
    // 反向還原（後改的先還）
    const json &entries = m["entries"];
    tracked.reserve(entries.size());
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
      bool retryable = false;
      oddeye_guard_item_t r = restore_one(ops, *it, sid, &retryable);
      const size_t idx = res.items.size();
      tracked.push_back({*it, idx, retryable});
      if (r.action == "failed" && retryable && retry.max_wait_ms > 0 && retry.interval_ms > 0) {
        pending_retry.push_back(idx);
      } else {
        log_item(r);
      }
      res.items.push_back(std::move(r));
    }
    // 遊戲剛被結束時可能還握著 DXVK 等檔案（err=5）：短暫重試幾秒，仍不行才記 log 並留進標記檔給下次啟動／下一場清
    if (!pending_retry.empty()) {
      int waited_ms = 0;
      while (!pending_retry.empty() && waited_ms < retry.max_wait_ms) {
        const int step_ms = std::min(retry.interval_ms, retry.max_wait_ms - waited_ms);
        if (retry.sleep_fn) {
          retry.sleep_fn(step_ms);
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
        }
        waited_ms += step_ms;
        std::vector<size_t> still_pending;
        for (const size_t idx : pending_retry) {
          bool retryable = false;
          oddeye_guard_item_t r = restore_one(ops, tracked[idx].entry, sid, &retryable);
          res.items[idx] = std::move(r);
          if (res.items[idx].action == "failed" && retryable) {
            still_pending.push_back(idx);
          } else {
            log_item(res.items[idx]);
          }
        }
        pending_retry = std::move(still_pending);
      }
      for (const size_t idx : pending_retry) {
        log_item(res.items[idx]);
      }
    }
    std::vector<json> remaining;
    for (const tracked_t &tr : tracked) {
      if (res.items[tr.item_idx].action == "failed") {
        remaining.push_back(tr.entry);
      }
    }
    if (remaining.empty()) {
      if (!remove_marker(ops, paths, &why)) {
        res.error = "restored, but cannot remove the marker: " + why;
        ops.log(true, kTag + res.error);
        return res;
      }
      res.ok = true;
      return res;
    }
    // 還原好的從標記檔拿掉、失敗的留著（原本的順序）：下次再呼叫只處理剩下的
    std::reverse(remaining.begin(), remaining.end());
    m["entries"] = remaining;
    if (const io_e w = ops.write_file(zone_e::server, paths.marker, m.dump(1) + "\n", &why); w != io_e::ok) {
      ops.log(true, kTag + "cannot rewrite the marker: " + io_name(w) + " " + why);
    }
    res.error = std::to_string(remaining.size()) + " item(s) could not be restored; the marker is kept for the next try";
    ops.log(true, kTag + res.error);
    return res;
  }

  oddeye_guard_result_t oddeye_guard_switch(guard_ops_t &ops, const oddeye_guard_paths_t &paths, const oddeye_guard_targets_t &t) {
    oddeye_guard_result_t res;
    const auto fail = [&](const std::string &e) {
      res.error = e;
      ops.log(true, kTag + "switch refused: " + e);
      return res;
    };
    if (oddeye_guard_pending(ops, paths)) {
      const oddeye_guard_result_t prev = oddeye_guard_restore(ops, paths);
      if (!prev.ok) {
        return fail("previous session's changes are not restored: " + prev.error);
      }
    }
    if (t.runtime_json.empty() || !t.runtime_json.is_absolute()) {
      return fail("runtime json path missing or not absolute");
    }
    if (!t.opencomposite_dir.empty() && !t.opencomposite_dir.is_absolute()) {
      return fail("OpenComposite path is not absolute");
    }
    const std::string sid = ops.user_sid();
    const auto appdata = ops.user_local_appdata();
    if (sid.empty() || (!t.opencomposite_dir.empty() && (!appdata || appdata->empty()))) {
      return fail("no console user (cannot find the user's openvrpaths.vrpath)");
    }

    // ── 規劃（還沒動任何東西）───────────────────────────────────────
    struct step_t {
      std::string what;
      std::string action;
      std::function<bool(std::string *)> apply;
    };

    std::vector<step_t> steps;
    json entries = json::array();

    // 1. OpenXR ActiveRuntime
    {
      const reg_value_t cur = ops.reg_get(kOpenXrKey, kOpenXrValue);
      if (cur.kind == reg_value_t::kind_e::dword || cur.kind == reg_value_t::kind_e::other) {
        return fail("ActiveRuntime has an unexpected registry type; not touching it");
      }
      const std::string written = path_u8(t.runtime_json);
      entries.push_back({{"type", "reg_sz"}, {"key", kOpenXrKey}, {"value", kOpenXrValue}, {"orig", kind_name(cur.kind)}, {"orig_data", cur.sz}, {"written", written}, {"created_keys", missing_keys(ops, kOpenXrKey)}});
      steps.push_back({std::string("HKLM\\") + kOpenXrKey + "\\" + kOpenXrValue, "written", [&ops, written](std::string *why) {
                         reg_value_t v;
                         v.kind = reg_value_t::kind_e::sz;
                         v.sz = written;
                         return ops.reg_set(kOpenXrKey, kOpenXrValue, v, why);
                       }});
    }

    // 2. openvrpaths.vrpath（使用者的 %LOCALAPPDATA%；opencomposite_dir 為空＝OpenXR 原生遊戲，跳過）
    if (!t.opencomposite_dir.empty()) {
      const fs::path dir = *appdata / L"openvr";
      const fs::path vp = dir / L"openvrpaths.vrpath";
      std::string base, why;
      const io_e rd = ops.read_file(zone_e::user, vp, kCapSmall, base, &why);
      if (rd != io_e::ok && rd != io_e::missing) {
        return fail(std::string("cannot read openvrpaths.vrpath: ") + io_name(rd) + " " + why);
      }
      const bool file_existed = rd == io_e::ok;
      const io_e ds = ops.stat(zone_e::user, dir);
      if (ds != io_e::ok && ds != io_e::missing) {
        return fail(std::string("openvr directory is not usable: ") + io_name(ds));
      }
      const bool dir_existed = ds == io_e::ok;
      std::string data, orig_runtime, err;
      bool runtime_existed = false;
      if (!oddeye_vrpath_switch(file_existed ? base : std::string(), t.opencomposite_dir, &data, &runtime_existed, &orig_runtime, &err)) {
        return fail(err);
      }
      json vp_entry = {{"type", "vrpath"}, {"path", path_u8(vp)}, {"file_existed", file_existed}, {"created_dir", dir_existed ? std::string() : path_u8(dir)}, {"runtime_existed", runtime_existed}, {"orig_runtime", orig_runtime}, {"written_runtime", json::array({path_u8(t.opencomposite_dir)}).dump()}, {"created_sha256", file_existed ? std::string() : sha256_hex(data)}};
      // §REVIEW-1215 R019：存在但只有空白的 openvrpaths 也要保存原內容，還原時才有依據寫回原位元組
      if (file_existed && strip_bom(base).find_first_not_of(" \t\r\n") == std::string_view::npos) {
        vp_entry["orig_blank_content"] = base;
      }
      entries.push_back(std::move(vp_entry));
      steps.push_back({tail(vp), file_existed ? "written" : "created", [&ops, dir, vp, data, dir_existed](std::string *why) {
                         if (!dir_existed) {
                           const io_e c = ops.create_dir(zone_e::user, dir, why);
                           if (c != io_e::ok && c != io_e::exists) {
                             return false;
                           }
                         }
                         return ops.write_file(zone_e::user, vp, data, why) == io_e::ok;
                       }});
    }

    // 3. DXVK（只有 profile 要的遊戲）
    if (t.dxvk) {
      if (t.game_exe_dir.empty() || !t.game_exe_dir.is_absolute() || t.dxvk_d3d11.empty() || t.dxvk_dxgi.empty()) {
        return fail("dxvk requested but the game folder or the DXVK files are not given");
      }
      struct dx_t {
        const wchar_t *name;
        std::string data;
      };

      dx_t files[3] = {{L"d3d11.dll", {}}, {L"dxgi.dll", {}}, {L"dxvk.conf", oddeye_dxvk_conf(t.hide_nvidia_gpu)}};
      for (const dx_t &f : files) {
        const io_e st = ops.stat(zone_e::user, t.game_exe_dir / f.name);
        if (st == io_e::ok || st == io_e::unsafe) {
          return fail("dxvk: " + path_u8(fs::path(f.name)) + " already exists next to the game exe; not placing DXVK");
        }
        if (st != io_e::missing) {
          return fail(std::string("dxvk: cannot check the game folder: ") + io_name(st));
        }
      }
      const fs::path srcs[2] = {t.dxvk_d3d11, t.dxvk_dxgi};
      for (int i = 0; i < 2; ++i) {
        std::string why;
        if (const io_e rd = ops.read_file(zone_e::server, srcs[i], kCapDll, files[i].data, &why); rd != io_e::ok) {
          return fail("dxvk: cannot read " + tail(srcs[i]) + ": " + io_name(rd) + " " + why);
        }
      }
      for (const dx_t &f : files) {
        const fs::path p = t.game_exe_dir / f.name;
        entries.push_back({{"type", "file"}, {"zone", "user"}, {"path", path_u8(p)}, {"sha256", sha256_hex(f.data)}});
        steps.push_back({tail(p), "created", [&ops, p, data = f.data](std::string *why) {
                           return ops.create_new_file(zone_e::user, p, data, why) == io_e::ok;
                         }});
      }
      // DXVK 會寫的 log：只記原本在不在（沒有切換步驟；遊戲跑起來才會產生）。名稱只收單純的檔名
      for (const std::wstring &name : t.dxvk_log_names) {
        const fs::path n(name);
        if (name.empty() || name == L"." || name == L".." || n.has_parent_path() || n.has_root_name() || n != n.filename()) {
          continue;
        }
        const fs::path p = t.game_exe_dir / n;
        const io_e st = ops.stat(zone_e::user, p);
        // 查不出來的（unsafe 等）當成原本就有：還原時不碰
        entries.push_back({{"type", "dxvk_log"}, {"zone", "user"}, {"path", path_u8(p)}, {"existed", st != io_e::missing}});
      }
    }

    // 4. Vulkan implicit layer（只有異色瞳場次）
    if (!t.layer_dll.empty()) {
      if (paths.layer_manifest_dir.empty() || !t.layer_dll.is_absolute()) {
        return fail("layer requested but the manifest directory or layer path is missing");
      }
      const fs::path mp = paths.layer_manifest_dir / kLayerManifestName;
      // §REVIEW-1215 R019：不修——這個目錄只有 server 自己會寫，已經在的 manifest 只會是上一場沒清掉的那份；
      // 改成已存在就拒絕，會讓之後每一場的切換都失敗，直到有人手動刪檔。
      const std::string manifest = oddeye_layer_manifest_json(t.layer_dll, t.steam_appid);
      const std::string vname = path_u8(mp);
      const reg_value_t cur = ops.reg_get(kVkImplicitKey, vname);
      if (cur.kind != reg_value_t::kind_e::absent && cur.kind != reg_value_t::kind_e::dword) {
        return fail("layer registry value has an unexpected type; not touching it");
      }
      entries.push_back({{"type", "file"}, {"zone", "server"}, {"path", vname}, {"sha256", sha256_hex(manifest)}});
      steps.push_back({tail(mp), "written", [&ops, mp, manifest](std::string *why) {
                         return ops.write_file(zone_e::server, mp, manifest, why) == io_e::ok;
                       }});
      entries.push_back({{"type", "reg_dword"}, {"key", kVkImplicitKey}, {"value", vname}, {"orig", kind_name(cur.kind)}, {"orig_data", cur.dword}, {"written", 0}, {"created_keys", missing_keys(ops, kVkImplicitKey)}});
      steps.push_back({std::string("HKLM\\") + kVkImplicitKey + " [" + tail(mp) + "]", "written", [&ops, vname](std::string *why) {
                         reg_value_t v;
                         v.kind = reg_value_t::kind_e::dword;
                         v.dword = 0;  // 0＝啟用（Vulkan loader 的慣例）
                         return ops.reg_set(kVkImplicitKey, vname, v, why);
                       }});
    }

    // ── 先寫標記檔，之後才動手（中途當掉，下次啟動也知道要還原什麼）─────
    const json m = {{"version", kMarkerVersion}, {"kind", kMarkerKind}, {"user_sid", sid}, {"entries", entries}};
    {
      std::string why;
      if (const io_e w = ops.write_file(zone_e::server, paths.marker, m.dump(1) + "\n", &why); w != io_e::ok) {
        return fail(std::string("cannot write the marker: ") + io_name(w) + " " + why);
      }
    }
    for (const step_t &s : steps) {
      std::string why;
      if (!s.apply(&why)) {
        res.error = "cannot switch " + s.what + ": " + why;
        ops.log(true, kTag + res.error + "; rolling back");
        // 還沒做到的那幾項：值／內容還不是我們的，還原會跳過它們，只還原已經改的
        oddeye_guard_restore(ops, paths);
        return res;
      }
      res.items.push_back({s.what, s.action, ""});
      ops.log(false, kTag + "switch " + s.what + " " + s.action);
    }
    res.ok = true;
    return res;
  }

}  // namespace platf::win_vr
