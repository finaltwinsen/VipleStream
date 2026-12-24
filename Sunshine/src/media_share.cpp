/**
 * @file src/media_share.cpp
 * @brief VipleStream 2.0 §VR-PLAYER（V3）：見 media_share.h。§MEDIA-FILEOPS 的複製、刪除、移動也在這裡。
 */
#include "media_share.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "config.h"
#include "logging.h"
#include "media_move_policy.h"
#include "media_range_send.h"
#include "media_share_at.h"
#include "media_share_ext.h"
#include "media_share_list_cache.h"
#include "src/utf_utils.h"

#ifdef _WIN32
  #include <windows.h>
#else
  #include <cerrno>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #ifdef __linux__
    #include <sys/syscall.h>
    #include "platform/linux/keep_awake.h"
  #endif
#endif

namespace fs = std::filesystem;
using namespace std::literals;

namespace media_share {

  namespace {

    std::string lower(std::string s) {
      for (auto &c : s) {
        c = (char) std::tolower((unsigned char) c);
      }
      return s;
    }

    bool is_video(const fs::path &p) {
      return ext::is_video_path(p);
    }

    std::string to_utf8(const fs::path &p) {
      const auto u8 = p.u8string();
      return std::string(u8.begin(), u8.end());
    }

    // 合法 UTF-8 才轉成檔案系統路徑。Windows 的 fs::path 遇到不合法的 UTF-8 會丟例外，
    // 呼叫端一律先檢查（來源可能是設定檔或內部呼叫，不只 HTTP 入口）。
    bool try_from_utf8(const std::string &s, fs::path *out) {
      if (!media_range_send::valid_utf8_path(s)) {
        return false;
      }
      *out = fs::path(std::u8string(s.begin(), s.end()));
      return true;
    }

    // p 是不是 root 本身或在它底下（兩者都已正規化）
    bool within(const fs::path &root, const fs::path &p) {
      auto r = root.begin();
      auto q = p.begin();
      for (; r != root.end(); ++r, ++q) {
        if (q == p.end() || *r != *q) {
          // Windows 的磁碟代號大小寫可能不同；其他元件照原樣比
          return false;
        }
      }
      return true;
    }

    // 相對路徑不可以是絕對路徑、不可以有 ..（正規化之後還會再檢查一次，這裡先擋明顯的）
    bool safe_relative(const std::string &rel) {
      if (rel.empty()) {
        return true;
      }
      if (rel.find('\0') != std::string::npos || rel[0] == '/' || rel[0] == '\\' || rel.find(':') != std::string::npos) {
        return false;
      }
      std::string part;
      for (std::size_t i = 0; i <= rel.size(); i++) {
        if (i == rel.size() || rel[i] == '/' || rel[i] == '\\') {
          if (part == "..") {
            return false;
          }
          part.clear();
        } else {
          part += rel[i];
        }
      }
      return true;
    }

  }  // namespace

  // 定義在下面；讓前面同步的列目錄／讀檔也能用同一套錯誤字串與根查詢。
  at::env_t job_env(std::uint64_t id, bool honor_cancel, bool count_progress);
  bool load_root(int index, root_t *out);

  fs::path default_dir() {
#ifdef _WIN32
    // 「公用影片」（預設在 Public 使用者底下的 Videos）：每台 Windows 都有、每個使用者都能放檔案進去、服務帳號讀得到
    wchar_t buf[MAX_PATH + 1] = {};
    const DWORD n = GetEnvironmentVariableW(L"PUBLIC", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
      return {};
    }
    // §REVIEW-1224 S2-4：C:\Users 整個搬到別的磁碟時，%PUBLIC% 仍是舊路徑、中間經過一個連結；換成公用資料夾真正的位置，
    // 下面的 root_in_place 才不會把它當成連結。Videos 這一層不解析。
    fs::path pub(buf);
    const at::handle_t h {CreateFileW(buf, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
    if (h.valid()) {
      const auto real = at::final_path_of(h.h, VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
      if (real.size() > 7 && real.compare(0, 4, L"\\\\?\\") == 0 && real[5] == L':') {
        pub = fs::path(real.substr(4));
      }
    }
    return pub / L"Videos";
#else
    const char *home = std::getenv("HOME");
    return home && *home ? fs::path(home) / "Videos" : fs::path {};
#endif
  }

  namespace {
    /// §REVIEW-1224 S2-4：分享根就是設定的那個資料夾本身，不是連結。不是就不提供，log 只在狀態改變時記一次
    /// （不印路徑）。真正開檔時 at::open_base 還會對持有的 handle 再查一次。
    bool root_in_place([[maybe_unused]] int index, [[maybe_unused]] const fs::path &p) {
#ifdef _WIN32
      const at::handle_t h {CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
      const bool ok = !h.valid() || at::opened_in_place(h.h, p);  // 打不開的照舊列出來，開檔時會有自己的錯誤
      struct reported_state_t {
        std::mutex mu;
        std::vector<int> reported;
      };
      // 探測在 worker（含逾時後仍在跑的 detach）執行緒跑，狀態不能是解構順序不定的區域 static
      static auto &state = *new reported_state_t;
      std::lock_guard lk(state.mu);
      const auto it = std::find(state.reported.begin(), state.reported.end(), index);
      if (!ok && it == state.reported.end()) {
        state.reported.push_back(index);
        BOOST_LOG(warning) << "[VIPLE-MEDIA] shared folder root="sv << index << " is not used: it is (or is inside) a link to another folder. Set media_dirs to the actual folder"sv;
      } else if (ok && it != state.reported.end()) {
        state.reported.erase(it);
      }
      return ok;
#else
      return true;
#endif
    }

    struct root_probe_payload_t {
      std::string name;
      fs::path path;
    };

    using root_probe_runner_t = probe::deadline_runner_t<root_probe_payload_t>;

    root_probe_runner_t &root_probes() {
      // 卡住的探測執行緒可能活到行程結束，runner 與其結果不跟著區域 static 解構
      static auto *runner = new root_probe_runner_t;
      return *runner;
    }

    root_probe_payload_t root_payload(const fs::path &p) {
      auto name = to_utf8(p.filename());
      if (name.empty()) {
        name = to_utf8(p);
      }
      return {std::move(name), p};
    }

    /// 在探測執行緒裡跑；每個檔案系統呼叫都用 error_code 版本，不讓例外跨執行緒。
    std::optional<root_probe_payload_t> probe_root_path(const fs::path &configured, int index) {
      std::error_code ec;
      const auto p = fs::canonical(configured, ec);
      if (ec || !fs::is_directory(p, ec) || !root_in_place(index, p)) {
        return std::nullopt;
      }
      return root_payload(p);
    }
  }  // namespace

  std::vector<root_listing_t> roots_with_status() {
    std::vector<root_listing_t> out;
    if (!config::nvhttp.media_share) {
      return out;
    }
    // §MEDIA-DEFAULT（2026-11-11，使用者定案）：沒設 media_dirs 時只開放一個預設資料夾，不再是整台 PC——
    // 配對過的 client 原本能讀到服務帳號讀得到的任何檔案。要開放別的資料夾或整台 PC，必須在 server 這邊設定：
    // media_dirs = <資料夾>,<資料夾>；整台 PC 是 media_dirs = *（單獨一個星號）。
    const bool whole_pc = config::nvhttp.media_dirs.size() == 1 && config::nvhttp.media_dirs[0] == "*";
    if (whole_pc) {
      // 整台 PC。編號用磁碟機代號（A＝0…Z＝25），隨身碟插拔不會讓其他磁碟機的編號錯位
#ifdef _WIN32
      const DWORD mask = GetLogicalDrives();
      for (int d = 0; d < 26; d++) {
        if (!(mask & (1u << d))) {
          continue;
        }
        wchar_t rootw[] = {wchar_t(L'A' + d), L':', L'\\', 0};
        const UINT type = GetDriveTypeW(rootw);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) {
          continue;  // 光碟、網路磁碟機（service 看不到使用者對應的網路磁碟機）、RAM disk 等略過
        }
        wchar_t label[MAX_PATH + 1] = {};
        if (!GetVolumeInformationW(rootw, label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) {
          continue;  // 沒有插卡的讀卡機等
        }
        auto name = std::string(1, char('A' + d)) + ":";
        const auto lab = to_utf8(fs::path(label));
        if (!lab.empty()) {
          name += " " + lab;
        }
        out.push_back({d, name, fs::path(rootw), true, false});
      }
#else
      out.push_back({0, "/", fs::path("/"), true, false});
#endif
      return out;
    }
    // §MEDIA-ROOTS：每個根目錄各自在探測執行緒查（可能卡在沒回應的網路磁碟），全部共用總時限；
    // 時限到還沒完成的根目錄標成暫時無法使用，其他已完成/失敗的照原本規則列出。
    std::vector<root_probe_runner_t::request_t> requests;
    struct pending_t {
      int index = 0;
      std::string raw;  // 空＝預設資料夾
    };
    std::vector<pending_t> pending;
    if (config::nvhttp.media_dirs.empty()) {
      requests.push_back({"default", []() -> std::optional<root_probe_payload_t> {
        const auto def = default_dir();
        if (def.empty()) {
          return std::nullopt;
        }
        return probe_root_path(def, 0);
      }});
      pending.push_back({0, {}});
    }
    else {
      int i = 0;
      for (const auto &dir : config::nvhttp.media_dirs) {
        const int index = i++;
        // 編號照設定裡的順序（不存在的也佔一個號，client 記住的編號才不會因為某個資料夾暫時不在而錯位）
        fs::path configured;
        if (!try_from_utf8(dir, &configured)) {
          continue;  // 不合法的 UTF-8 設定項目略過
        }
        std::string key = "c" + std::to_string(index);
        key.push_back('\x1f');
        key += dir;
        requests.push_back({std::move(key), [configured, index]() -> std::optional<root_probe_payload_t> {
          return probe_root_path(configured, index);
        }});
        pending.push_back({index, dir});
      }
    }
    const auto outcomes = root_probes().run(requests, k_roots_probe_timeout);
    out.reserve(outcomes.size());
    for (std::size_t i = 0; i < outcomes.size() && i < pending.size(); i++) {
      const auto &o = outcomes[i];
      const auto &p = pending[i];
      if (o.state == probe::state_e::ok && o.payload) {
        root_listing_t e;
        e.index = p.index;
        e.name = o.payload->name;
        e.path = o.payload->path;
        e.drive = false;
        e.unavailable = false;
        out.push_back(std::move(e));
      }
      else if (o.state == probe::state_e::timed_out) {
        root_listing_t e;
        e.index = p.index;
        if (p.raw.empty()) {
          e.name = "Videos";  // 預設資料夾逾時：Windows 公用影片／Linux ~/Videos
        }
        else {
          e.name = configured_root_name(p.raw);
          if (e.name.empty()) {
            e.name = p.raw;
          }
        }
        e.drive = false;
        e.unavailable = true;
        out.push_back(std::move(e));
      }
    }
    return out;
  }

  std::vector<root_t> roots() {
    std::vector<root_t> out;
    for (const auto &e : roots_with_status()) {
      if (!e.unavailable) {
        out.push_back({e.index, e.name, e.path, e.drive});
      }
    }
    return out;
  }

  bool enabled() {
    return !roots_with_status().empty();
  }

  namespace {
    /// keep_awake() 保留到什麼時候（steady_clock 的 tick）。跟平台的電源要求分開記：電源要求失敗不代表沒人在用
    std::atomic<std::chrono::steady_clock::rep> g_active_until {0};

    void note_active(int minutes) {
      const auto until = (std::chrono::steady_clock::now() + std::chrono::minutes(minutes)).time_since_epoch().count();
      auto cur = g_active_until.load();
      while (cur < until && !g_active_until.compare_exchange_weak(cur, until)) {
      }
    }
  }  // namespace

#ifdef _WIN32
  namespace {
    // §MEDIA-AWAKE：行程活著就一直在，不做清理（收站時行程結束，系統會自動收回電源要求）
    struct awake_t {
      std::mutex mu;
      HANDLE request = nullptr;
      PTP_TIMER timer = nullptr;
      bool held = false;
      std::chrono::steady_clock::time_point until {};
    };
    awake_t &awake() {
      static awake_t *a = new awake_t;
      return *a;
    }

    void awake_arm(awake_t &a, std::chrono::milliseconds in) {
      ULARGE_INTEGER due;
      due.QuadPart = (ULONGLONG) (-(LONGLONG) std::max<std::int64_t>(in.count(), 1000) * 10000);  // 負值＝從現在起算，單位 100 ns
      FILETIME ft {due.LowPart, due.HighPart};
      SetThreadpoolTimer(a.timer, &ft, 0, 1000);
    }

    void CALLBACK awake_expire(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
      auto &a = awake();
      std::lock_guard lk(a.mu);
      if (!a.held) {
        return;
      }
      // 期間又有請求：時間往後延了，重新計時
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(a.until - std::chrono::steady_clock::now());
      if (left.count() > 0) {
        awake_arm(a, left);
        return;
      }
      PowerClearRequest(a.request, PowerRequestSystemRequired);
      a.held = false;
      BOOST_LOG(info) << "[VIPLE-MEDIA] keep-awake released: no client has used the menus, streamed or played videos for a while"sv;
    }
  }  // namespace

  void keep_awake(int minutes) {
    note_active(minutes);
    auto &a = awake();
    std::lock_guard lk(a.mu);
    // 只往後延：看影片留的 10 分鐘不可以被選單的 5 分鐘縮短
    a.until = std::max(a.until, std::chrono::steady_clock::now() + std::chrono::minutes(minutes));
    if (a.held) {
      return;
    }
    if (!a.request) {
      static wchar_t reason[] = L"VipleStream client activity";
      REASON_CONTEXT rc {};
      rc.Version = POWER_REQUEST_CONTEXT_VERSION;
      rc.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
      rc.Reason.SimpleReasonString = reason;
      const HANDLE h = PowerCreateRequest(&rc);
      a.request = h == INVALID_HANDLE_VALUE ? nullptr : h;
    }
    if (!a.timer) {
      a.timer = CreateThreadpoolTimer(awake_expire, nullptr, nullptr);
    }
    if (!a.request || !a.timer || !PowerSetRequest(a.request, PowerRequestSystemRequired)) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        BOOST_LOG(warning) << "[VIPLE-MEDIA] keep-awake unavailable: "sv << GetLastError();
      }
      return;
    }
    a.held = true;
    awake_arm(a, std::chrono::minutes(minutes));
    BOOST_LOG(info) << "[VIPLE-MEDIA] keep-awake on: the system will not sleep from being idle while a client uses the menus, streams or plays videos"sv;
  }
#elif defined(__linux__)
  void keep_awake(int minutes) {
    note_active(minutes);
    platf::linux_keep_awake::keep_awake(minutes);
  }
#else
  void keep_awake(int minutes) {
    note_active(minutes);
  }
#endif

  bool resolve(int root, const std::string &relative, fs::path *out, std::string *error) {
    fs::path rel_path;
    if (!safe_relative(relative) || !try_from_utf8(relative, &rel_path)) {
      *error = "bad path";
      return false;
    }
    for (const auto &r : roots()) {
      if (r.index != root) {
        continue;
      }
      std::error_code ec;
      const auto p = fs::weakly_canonical(r.path / rel_path, ec);
      if (ec || !within(r.path, p)) {
        *error = "path outside the shared folder";
        return false;
      }
      if (!fs::exists(p, ec)) {
        *error = "not found";
        return false;
      }
#ifdef _WIN32
      // fs::weakly_canonical 不解開目錄連結，上面的 within() 只比得到字串；要不要給讀看打開之後真正的位置，查不到就不給
      if (!platf::final_path::base_t(r.path).contains(p, out)) {
        *error = "path outside the shared folder";
        return false;
      }
#else
      *out = p;
#endif
      return true;
    }
    *error = "unknown folder";
    return false;
  }

  namespace {
    // resolved 是 resolve() 正規化過的目標路徑（已在分享根裡）；從 base 逐層不跟隨連結開到那個目錄。
    bool open_dir_at(const fs::path &base, const fs::path &resolved, at::dir_ptr *out, std::string *error, const at::env_t &env) {
      const char *const changed = "failed: path changed";
      std::vector<at::name_t> parts;
      if (!at::split_under(base, resolved, &parts)) {
        *error = "path outside the shared folder";
        return false;
      }
      if (parts.empty()) {
        auto h = std::make_shared<at::handle_t>();
        if (auto e = at::open_base(base, h.get(), env); !e.empty()) {
          *error = e;
          return false;
        }
        *out = std::move(h);
        return true;
      }
      at::dir_ptr parent;
      if (auto e = at::open_chain(base, parts, parts.size() - 1, &parent, changed, env); !e.empty()) {
        *error = e;
        return false;
      }
      at::item_t item;
      if (auto e = at::probe(*parent, parts.back(), at::mode_e::stat, &item, changed, env); !e.empty()) {
        *error = e;
        return false;
      }
      if (item.kind == at::kind_e::missing) {
        *error = "not found";
        return false;
      }
      if (item.kind != at::kind_e::dir) {
        *error = "not a folder";
        return false;
      }
      *out = std::make_shared<at::handle_t>(std::move(item.h));
      return true;
    }
  }  // namespace

  namespace {
    struct dir_stamp_t {
      std::uint64_t id_a = 0;
      std::uint64_t id_b = 0;
      std::int64_t time_a = 0;
      std::int64_t time_b = 0;
      bool ok = false;
    };

    // 從已開好的目錄 handle 取身分與修改時間；拿不到就沿路徑檢查、不快取。
    dir_stamp_t dir_stamp(const at::handle_t &h) {
      dir_stamp_t s;
#ifdef _WIN32
      BY_HANDLE_FILE_INFORMATION info {};
      FILE_BASIC_INFO basic {};
      if (!GetFileInformationByHandle(h.h, &info) || !GetFileInformationByHandleEx(h.h, FileBasicInfo, &basic, sizeof(basic))) {
        return s;
      }
      s.id_a = info.dwVolumeSerialNumber;
      s.id_b = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
      s.time_a = basic.LastWriteTime.QuadPart;
      s.time_b = basic.ChangeTime.QuadPart;
#else
      struct stat st {};
      if (::fstat(h.fd, &st) != 0) {
        return s;
      }
      auto ns = [](const struct timespec &t) -> std::int64_t {
        return static_cast<std::int64_t>(t.tv_sec) * 1000000000LL + static_cast<std::int64_t>(t.tv_nsec);
      };
      s.id_a = static_cast<std::uint64_t>(st.st_dev);
      s.id_b = static_cast<std::uint64_t>(st.st_ino);
  #if defined(__APPLE__)
      s.time_a = ns(st.st_mtimespec);
      s.time_b = ns(st.st_ctimespec);
  #else
      s.time_a = ns(st.st_mtim);
      s.time_b = ns(st.st_ctim);
  #endif
#endif
      s.ok = true;
      return s;
    }

    constexpr std::size_t k_list_cache_dirs = 16;
    constexpr std::size_t k_list_cache_entries = 65536;
    constexpr std::size_t k_list_cache_min = 200;  // 小資料夾重列只要幾毫秒，不值得冒舊資料的險
    constexpr std::int64_t k_list_cache_ttl_s = 30;
    constexpr std::int64_t k_list_cache_quiet_s = 120;  // 有檔案剛變動過（下載、錄影中）就不存：大小要是即時的

    list_cache::cache_t<entry_t> &listings() {
      static list_cache::cache_t<entry_t> cache {k_list_cache_dirs, k_list_cache_entries, k_list_cache_ttl_s};
      return cache;
    }
  }  // namespace

  bool list(int root, const std::string &relative, std::vector<entry_t> *out, std::string *error) {
    fs::path dir;
    if (!resolve(root, relative, &dir, error)) {
      return false;
    }
    root_t r;
    if (!load_root(root, &r)) {
      *error = "unknown folder";
      return false;
    }
    // §REVIEW-1213 H6/T60：列目錄本身用持有的目錄 handle，不再拿 resolve 的路徑重開；目錄在檢查後被換成連結也穿不出去。
    const auto env = job_env(0, false, false);
    at::dir_ptr dh;
    if (!open_dir_at(r.path, dir, &dh, error, env)) {
      return false;
    }
    // 目錄很大時逐項 stat 很貴；快取只省掉列舉、stat 與排序，resolve／open_dir_at／分享根檢查每次照做。
    // key 帶目錄身分與修改時間，目錄被改動或換掉就失效；數量與項目數有上限。
    list_cache::key_t cache_key;
    const auto stamp = dir_stamp(*dh);
    const auto steady_s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (stamp.ok) {
      cache_key.path = to_utf8(dir);
      cache_key.id_a = stamp.id_a;
      cache_key.id_b = stamp.id_b;
      cache_key.time_a = stamp.time_a;
      cache_key.time_b = stamp.time_b;
      if (auto cached = listings().get(cache_key, steady_s)) {
        *out = *cached;
        return true;
      }
    }
    std::vector<at::name_t> names;
    if (auto e = at::list(*dh, &names, env); !e.empty()) {
      *error = e;
      return false;
    }
    std::vector<entry_t> dirs, files;
    for (const auto &native_name : names) {
      const auto name = to_utf8(fs::path(native_name));
      if (name.empty() || name[0] == '.' || name[0] == '$') {
        continue;  // 隱藏檔、Windows 的系統資料夾（$RECYCLE.BIN）
      }
      at::item_t item;
      // §REVIEW-1224 P12-9：不改用列目錄帶回來的大小與時間——正在寫入的檔，目錄項還是舊值（剛開始錄影或下載的會顯示 0 位元組），
      // 影片檔本來就要逐一開；只省掉不是影片的檔，200 項也只差幾毫秒。
      const auto pe = at::probe(*dh, native_name, at::mode_e::stat, &item, "failed: path changed", env);
      if (!pe.empty() || item.kind == at::kind_e::missing) {
        continue;  // 剛被刪、權限等：跟舊的 directory_entry 讀取失敗一樣略過這個項目
      }
#ifdef _WIN32
      // 隱藏或系統屬性的（System Volume Information、Documents and Settings 這類連結、pagefile 等）不列
      if (item.attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
        continue;
      }
#endif
      if (item.kind == at::kind_e::dir) {
        dirs.push_back({name, true, 0, item.mtime});
      } else if (item.kind == at::kind_e::file) {
        if (is_video(fs::path(native_name))) {
          files.push_back({name, false, item.size, item.mtime});
        }
      } else if (item.kind == at::kind_e::link) {
        // 舊行為：列目錄時項目是連結就顯示目標的型別（連結能不能讀由 resolve 決定，不因這裡改變）
        const fs::path child = dir / fs::path(native_name);
        std::error_code ec2;
        const auto st = fs::status(child, ec2);
        if (ec2) {
          continue;
        }
        std::int64_t mtime = 0;
        const auto ft = fs::last_write_time(child, ec2);
        if (!ec2) {
          const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(ft);
          mtime = std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
        }
        if (fs::is_directory(st)) {
          dirs.push_back({name, true, 0, mtime});
        } else if (fs::is_regular_file(st) && is_video(fs::path(native_name))) {
          // §REVIEW-1215 R004：file_size 失敗時回傳 uintmax_t(-1)，不能當成大小送給 client；解不出來就跳過（剛被刪、權限等）
          std::error_code size_ec;
          const auto size = fs::file_size(child, size_ec);
          if (size_ec) {
            BOOST_LOG(debug) << "[VIPLE-MEDIA] list: cannot read size of one entry, skipped"sv;
            continue;
          }
          files.push_back({name, false, (std::uint64_t) size, mtime});
        }
      }
    }
    auto by_name = [](const entry_t &a, const entry_t &b) {
      return lower(a.name) < lower(b.name);
    };
    std::sort(dirs.begin(), dirs.end(), by_name);
    std::sort(files.begin(), files.end(), by_name);
    out->clear();
    out->insert(out->end(), dirs.begin(), dirs.end());
    out->insert(out->end(), files.begin(), files.end());
    const auto wall_s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const bool quiet = std::none_of(files.begin(), files.end(), [&](const entry_t &e) {
      return e.mtime > wall_s - k_list_cache_quiet_s;
    });
    if (stamp.ok && quiet && out->size() >= k_list_cache_min) {
      listings().put(cache_key, *out, steady_s);
    }
    return true;
  }

  std::string content_type(const fs::path &path) {
    const auto ext = lower(path.extension().string());
    if (ext == ".mp4" || ext == ".m4v" || ext == ".mov") {
      return "video/mp4";
    }
    if (ext == ".mkv") {
      return "video/x-matroska";
    }
    if (ext == ".webm") {
      return "video/webm";
    }
    if (ext == ".ts" || ext == ".m2ts" || ext == ".mts") {
      return "video/mp2t";
    }
    return "application/octet-stream";
  }

  bool parse_range(const std::string &header, std::uint64_t size, std::uint64_t max_len, std::uint64_t *begin, std::uint64_t *end) {
    if (size == 0) {
      return false;
    }
    std::uint64_t b = 0, e = size - 1;
    if (!header.empty()) {
      const std::string prefix = "bytes=";
      if (header.compare(0, prefix.size(), prefix) != 0 || header.find(',') != std::string::npos) {
        return false;
      }
      const auto spec = header.substr(prefix.size());
      const auto dash = spec.find('-');
      if (dash == std::string::npos) {
        return false;
      }
      const auto a = spec.substr(0, dash), z = spec.substr(dash + 1);
      auto num = [](const std::string &s, std::uint64_t *v) {
        if (s.empty() || s.size() > 19 || !std::all_of(s.begin(), s.end(), [](char c) {
              return c >= '0' && c <= '9';
            })) {
          return false;
        }
        *v = std::stoull(s);
        return true;
      };
      if (a.empty()) {
        std::uint64_t n = 0;  // bytes=-n：最後 n 個位元組
        if (!num(z, &n) || n == 0) {
          return false;
        }
        b = n >= size ? 0 : size - n;
      } else {
        if (!num(a, &b) || b >= size) {
          return false;
        }
        if (!z.empty()) {
          std::uint64_t zz = 0;
          if (!num(z, &zz) || zz < b) {
            return false;
          }
          e = std::min(zz, size - 1);
        }
      }
    }
    if (max_len > 0 && e - b + 1 > max_len) {
      e = b + max_len - 1;
    }
    *begin = b;
    *end = e;
    return true;
  }

  // ── §MEDIA-FILEOPS ────────────────────────────────────────────────────────
  // 預設唯讀。寫入只允許「資料夾」根，而且路徑一定先經過 resolve。遞迴時不跟隨符號連結與
  // Windows 的 junction（reparse point）：刪除只刪連結本身，複製直接略過，避免順著連結跑出分享資料夾。

  op_result_t result_of(int status, std::string message, std::uint64_t job = 0) {
    op_result_t r;
    r.status = status;
    r.message = std::move(message);
    r.job = job;
    return r;
  }

  std::string one_line(std::string s) {
    for (auto &c : s) {
      if (c == '\r' || c == '\n') {
        c = ' ';
      }
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) {
      // FormatMessage 的英文訊息結尾常帶空白與句點；留著句點沒關係，只去掉換行後剩下的空白
      if (s.back() == ' ') {
        s.pop_back();
      } else {
        break;
      }
    }
    if (s.empty()) {
      s = "unknown error";
    }
    return s;
  }

  std::string failed_text(std::string message) {
    return "failed: " + one_line(std::move(message));
  }

#ifdef _WIN32
  // 系統錯誤訊息要英文：client 拿去對翻譯，跟語系無關。英文語言包沒有時才退回系統語系。
  std::string win_failed(DWORD code) {
    auto load = [&](DWORD lang) -> std::string {
      wchar_t *buf = nullptr;
      const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
      const DWORD n = FormatMessageW(flags, nullptr, code, lang, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
      std::string msg;
      if (n != 0 && buf != nullptr) {
        std::wstring wide(buf, n);
        while (!wide.empty() && (wide.back() == L'\r' || wide.back() == L'\n' || wide.back() == L' ')) {
          wide.pop_back();
        }
        msg = to_utf8(fs::path(wide));
        LocalFree(buf);
      }
      return msg;
    };
    std::string msg = load(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US));
    if (msg.empty()) {
      msg = load(0);
    }
    if (msg.empty()) {
      msg = "win32 error " + std::to_string(code);
    }
    return failed_text(std::move(msg));
  }
#endif

  std::string failed_ec(const std::error_code &ec) {
#ifdef _WIN32
    if (ec.category() == std::system_category()) {
      return win_failed(static_cast<DWORD>(ec.value()));
    }
#endif
    return failed_text(ec ? utf_utils::errmsg(ec) : "unknown error");
  }

  // 檔案不存在。MSVC 多半轉成 errc，有的版本仍留 Win32 的 system_category，兩邊都認。
  bool is_absent(const std::error_code &ec) {
    if (ec == std::errc::no_such_file_or_directory) {
      return true;
    }
#ifdef _WIN32
    if (ec.category() == std::system_category() && (ec.value() == ERROR_FILE_NOT_FOUND || ec.value() == ERROR_PATH_NOT_FOUND)) {
      return true;
    }
#endif
    return false;
  }

#ifndef _WIN32
  std::string failed_errno(int err) {
    return failed_ec(std::error_code(err, std::generic_category()));
  }

#endif

  // 目的資料夾是來源資料夾自己或它的子資料夾。兩者都要是已經正規化的路徑。
  bool into_itself(const fs::path &source_dir, const fs::path &dest_dir) {
    return within(source_dir, dest_dir);
  }

  bool name_ok(const std::string &name) {
    if (name.empty() || name == "." || name == "..") {
      return false;
    }
    if (name.size() > 255) {
      return false;
    }
    // Windows 會悄悄拿掉結尾的空白與句點，實際檔名就跟檢查過的不一樣
    if (name.back() == ' ' || name.back() == '.') {
      return false;
    }
    const auto n = name.size();
    for (std::size_t i = 0; i < n;) {
      const auto c = static_cast<unsigned char>(name[i]);
      std::uint32_t cp = 0;
      std::size_t len = 0;
      if (c <= 0x7F) {
        cp = c;
        len = 1;
      } else if ((c & 0xE0) == 0xC0) {
        cp = c & 0x1F;
        len = 2;
      } else if ((c & 0xF0) == 0xE0) {
        cp = c & 0x0F;
        len = 3;
      } else if ((c & 0xF8) == 0xF0) {
        cp = c & 0x07;
        len = 4;
      } else {
        return false;
      }
      if (i + len > n) {
        return false;
      }
      for (std::size_t j = 1; j < len; j++) {
        const auto cc = static_cast<unsigned char>(name[i + j]);
        if ((cc & 0xC0) != 0x80) {
          return false;
        }
        cp = (cp << 6) | (cc & 0x3F);
      }
      // 過長編碼與代理項都不是合法 UTF-8，不能拿去當路徑
      if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
          (cp >= 0xD800 && cp <= 0xDFFF)) {
        return false;
      }
      if (cp <= 0x1F || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) {
        return false;
      }
      if (cp == '/' || cp == '\\' || cp == ':' || cp == '*' || cp == '?' || cp == '"' || cp == '<' || cp == '>' || cp == '|') {
        return false;
      }
      i += len;
    }
    // CON、NUL 這類在 Windows 會開到裝置而不是檔案。Linux 上同樣拒絕，避免同一條協定兩邊行為不同。
    std::string base;
    for (unsigned char ch : name) {
      if (ch == '.') {
        break;
      }
      base.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (base == "con" || base == "prn" || base == "aux" || base == "nul") {
      return false;
    }
    if (base.size() == 4 && base[3] >= '1' && base[3] <= '9' && (base.compare(0, 3, "com") == 0 || base.compare(0, 3, "lpt") == 0)) {
      return false;
    }
    return true;
  }

  // GetFileAttributesW 看得到 junction 的 FILE_ATTRIBUTE_REPARSE_POINT；std::filesystem::is_symlink 看不到。
  bool is_reparse_path(const fs::path &p) {
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    return !ec && fs::is_symlink(st);
#endif
  }

  enum class kind_e {
    missing,
    reparse,
    dir,
    file,
    other,
    error,
  };

  struct kind_t {
    kind_e type = kind_e::error;
    std::uint64_t size = 0;
    std::string error;
  };

  kind_t classify(const fs::path &p) {
    kind_t k;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
      const DWORD e = GetLastError();
      if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
        k.type = kind_e::missing;
        return k;
      }
      k.error = win_failed(e);
      return k;
    }
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
      k.type = kind_e::reparse;
      return k;
    }
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
      k.type = kind_e::dir;
      return k;
    }
    WIN32_FILE_ATTRIBUTE_DATA info {};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &info)) {
      k.error = win_failed(GetLastError());
      return k;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      k.type = kind_e::reparse;
      return k;
    }
    k.type = kind_e::file;
    k.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    return k;
#else
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) {
      if (errno == ENOENT) {
        k.type = kind_e::missing;
        return k;
      }
      k.error = failed_errno(errno);
      return k;
    }
    if (S_ISLNK(st.st_mode)) {
      k.type = kind_e::reparse;
      return k;
    }
    if (S_ISDIR(st.st_mode)) {
      k.type = kind_e::dir;
      return k;
    }
    if (S_ISREG(st.st_mode)) {
      if (st.st_size < 0) {
        k.error = "failed: bad file size";
        return k;
      }
      k.type = kind_e::file;
      k.size = static_cast<std::uint64_t>(st.st_size);
      return k;
    }
    k.type = kind_e::other;
    return k;
#endif
  }

  struct job_slot_t {
    std::uint64_t id = 0;
    std::string state;
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    std::string error;
    bool cancel = false;
    bool running = false;
  };

  struct runner_t {
    std::mutex mu;
    std::thread thr;
    job_slot_t job;
    std::uint64_t next_id = 1;

    runner_t() = default;
    runner_t(const runner_t &) = delete;
    runner_t &operator=(const runner_t &) = delete;

    ~runner_t() {
      std::thread old;
      {
        std::lock_guard<std::mutex> lk(mu);
        job.cancel = true;
        old = std::move(thr);
      }
      // 程序結束時把工作收掉，避免執行緒物件還 joinable 時解構直接 terminate
      if (old.joinable()) {
        old.join();
      }
    }
  };

  runner_t &runner() {
    static runner_t r;
    return r;
  }

  bool job_cancelled(std::uint64_t id) {
    auto &r = runner();
    std::lock_guard<std::mutex> lk(r.mu);
    return r.job.id == id && r.job.cancel;
  }

  bool job_running() {
    auto &r = runner();
    std::lock_guard<std::mutex> lk(r.mu);
    return r.job.running;
  }

  void job_set_total(std::uint64_t id, std::uint64_t n) {
    auto &r = runner();
    std::lock_guard<std::mutex> lk(r.mu);
    if (r.job.id == id) {
      r.job.total = n;
    }
  }

  void job_add_done(std::uint64_t id, std::uint64_t n) {
    auto &r = runner();
    std::lock_guard<std::mutex> lk(r.mu);
    if (r.job.id == id && n <= std::uint64_t(-1) - r.job.done) {
      r.job.done += n;
    }
  }

  void job_set_done(std::uint64_t id, std::uint64_t n) {
    auto &r = runner();
    std::lock_guard<std::mutex> lk(r.mu);
    if (r.job.id == id) {
      r.job.done = n;
    }
  }

  void log_op(const std::string &op, int root, bool has_dest, int droot, const std::string &result) {
    const std::string shown = result.empty() ? std::string("ok") : result;
    if (has_dest) {
      BOOST_LOG(info) << "[VIPLE-MEDIA] op="sv << op << " root="sv << root << " droot="sv << droot << " result="sv << shown;
    } else {
      BOOST_LOG(info) << "[VIPLE-MEDIA] op="sv << op << " root="sv << root << " result="sv << shown;
    }
  }

  // §REVIEW-1213 H6/T60：計數也從分享根以持有的目錄 handle 逐層相對開，不跟隨連結；走訪用自己的堆疊與深度上限，
  // 避免分享資料夾刻意做深時吃光 handle／fd。POSIX 遇到別的裝置（掛載點）照舊略過子項。
  std::string count_walk(const fs::path &base, const fs::path &root, std::uint64_t id, bool bytes, std::uint64_t *total, std::uint64_t *links) {
    *total = 0;
    if (links) {
      *links = 0;
    }
    const char *const changed = bytes ? "failed: path changed during copy" : "failed: path changed during delete";
    const auto env = job_env(id, true, false);
    const bool is_base = root.lexically_relative(base) == fs::path(".");
    std::vector<at::name_t> parts;
    if (!is_base && (!at::split_under(base, root, &parts) || parts.empty())) {
      return "failed: bad path";
    }
    at::item_t top;
    if (is_base) {
      if (auto e = at::open_base(base, &top.h, env); !e.empty()) {
        return e;
      }
      top.kind = at::kind_e::dir;
#ifndef _WIN32
      struct stat st {};
      if (::fstat(top.h.fd, &st) != 0) {
        return failed_errno(errno);
      }
      top.dev = st.st_dev;
#endif
    } else {
      at::dir_ptr parent;
      if (auto e = at::open_chain(base, parts, parts.size() - 1, &parent, changed, env); !e.empty()) {
        return e;
      }
      if (auto e = at::probe(*parent, parts.back(), at::mode_e::stat, &top, changed, env); !e.empty()) {
        return e;
      }
      if (top.kind == at::kind_e::missing) {
        return "not found";
      }
    }
    auto count_non_dir = [&](const at::item_t &it) -> std::string {
      if (bytes) {
        if (it.kind == at::kind_e::link) {
          if (links) {
            ++*links;
          }
          return {};  // 複製略過連結，大小也不算進去
        }
        if (it.kind == at::kind_e::other) {
          return "failed: unsupported file type";
        }
        if (it.kind == at::kind_e::file) {
          if (*total > std::uint64_t(-1) - it.size) {
            return "failed: size overflow";
          }
          *total += it.size;
        }
        return {};
      }
      if (*total == std::uint64_t(-1)) {
        return "failed: size overflow";
      }
      *total += 1;
      return {};
    };
    if (auto e = count_non_dir(top); !e.empty()) {
      return e;
    }
    if (top.kind != at::kind_e::dir) {
      return {};
    }
    std::vector<at::name_t> names;
    if (auto e = at::list(top.h, &names, env); !e.empty()) {
      return e;
    }
#ifndef _WIN32
    const dev_t walk_dev = top.dev;
#endif
    struct frame_t {
      at::dir_ptr dir;
      std::vector<at::name_t> kids;
      std::size_t next = 0;
      std::size_t depth = 0;
    };
    std::vector<frame_t> stack;
    stack.push_back({std::make_shared<at::handle_t>(std::move(top.h)), std::move(names), 0, 0});
    while (!stack.empty()) {
      if (job_cancelled(id)) {
        return "cancelled";
      }
      auto &f = stack.back();
      if (f.next >= f.kids.size()) {
        stack.pop_back();
        continue;
      }
      const at::name_t name = std::move(f.kids[f.next++]);
      at::item_t it;
      if (auto e = at::probe(*f.dir, name, at::mode_e::stat, &it, changed, env); !e.empty()) {
        return e;
      }
      if (it.kind == at::kind_e::missing) {
        return "not found";
      }
      if (auto e = count_non_dir(it); !e.empty()) {
        return e;
      }
      if (it.kind != at::kind_e::dir) {
        continue;
      }
#ifndef _WIN32
      if (it.dev != walk_dev) {
        continue;  // 掛載點：不展開子項（舊行為）
      }
#endif
      const std::size_t child_depth = f.depth + 1;
      if (child_depth >= at::k_max_depth) {
        return "failed: folder too deep";
      }
      std::vector<at::name_t> kids;
      if (auto e = at::list(it.h, &kids, env); !e.empty()) {
        return e;
      }
      auto d = std::make_shared<at::handle_t>(std::move(it.h));
      stack.push_back({std::move(d), std::move(kids), 0, child_depth});
    }
    return {};
  }

  // *links（可省）＝樹裡被略過的連結數：複製不會帶著它們，跨磁碟區的移動靠它判斷能不能搬。
  std::string count_bytes(const fs::path &base, const fs::path &root, std::uint64_t id, std::uint64_t *total, std::uint64_t *links = nullptr) {
    return count_walk(base, root, id, true, total, links);
  }

  std::string count_items(const fs::path &base, const fs::path &root, std::uint64_t id, std::uint64_t *total) {
    return count_walk(base, root, id, false, total, nullptr);
  }

  // §REVIEW-1213 H6：遞迴刪除／複製改成以持有的目錄 handle 相對開檔（實作與理由在 media_share_at.h）。
  // 批次 A 的 dir_hold_t 只是釘住目錄、子項仍用路徑開，擋不住「空目錄原地變成 junction」；這裡整個換掉。
  // base＝分享根（設定裡的資料夾），從它逐層不跟隨連結開到要操作的項目，中間元件被換成連結也穿不出去。
  at::env_t job_env(std::uint64_t id, bool honor_cancel, bool count_progress) {
    at::env_t env;
#ifdef _WIN32
    env.sys_error = [](unsigned long code) {
      return win_failed(static_cast<DWORD>(code));
    };
#else
    env.sys_error = [](unsigned long code) {
      return failed_errno(static_cast<int>(code));
    };
#endif
    if (honor_cancel) {
      env.cancelled = [id] {
        return job_cancelled(id);
      };
    }
    if (count_progress) {
      env.add_done = [id](std::uint64_t n) {
        job_add_done(id, n);
      };
    }
    return env;
  }

  struct file_t::impl_t {
    at::handle_t h;
#ifdef _WIN32
    // external 開檔時沿路（含分享根）留下的目錄 handle，全部不含 FILE_SHARE_DELETE；file_t 活著期間上層不能改名／刪除
    std::vector<at::dir_ptr> pinned;
#endif
  };

  file_t::file_t() = default;
  file_t::~file_t() = default;
  file_t::file_t(file_t &&) noexcept = default;
  file_t &file_t::operator=(file_t &&) noexcept = default;

  external_source_t::external_source_t() = default;
  external_source_t::~external_source_t() {
    close_fd();
  }
  external_source_t::external_source_t(external_source_t &&o) noexcept:
      input(std::move(o.input)),
      native(std::move(o.native)),
      fd(o.fd) {
    o.fd = -1;
  }
  external_source_t &external_source_t::operator=(external_source_t &&o) noexcept {
    if (this != &o) {
      close_fd();
      input = std::move(o.input);
      native = std::move(o.native);
      fd = o.fd;
      o.fd = -1;
    }
    return *this;
  }
  void external_source_t::close_fd() {
#ifndef _WIN32
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
#else
    fd = -1;
#endif
  }

  namespace {
    // §REVIEW-1213 H6/T60：resolve() 只當第一道檢查（會把連結正規化到真正的目的路徑，仍拒絕跑出分享根）；
    // 真正開檔從分享根逐層不跟隨連結開到那個正規化路徑，檢查之後被換成連結就開不到，讀取也只用這個 handle。
    // pin_for_external＝true 時 Windows 整條路徑都不允許別人刪除／改名（share mode 不含 DELETE），
    // 好讓外部程式在我們持有 handle 的期間可以用查出的真實路徑讀同一個檔。
    bool open_file_impl(int root, const std::string &relative, file_t *out, std::string *error, bool pin_for_external) {
      *out = file_t {};
      // §REVIEW-1224 S2-3：清單只列影片，讀檔也只給影片。和清單一樣看「請求的檔名」：分享裡指到別的檔的連結是用連結自己的
      // 名字列出來的，看解析後的檔名會變成列得出來卻打不開。
      fs::path relative_path;
      if (!try_from_utf8(relative, &relative_path)) {
        *error = "bad path";
        return false;
      }
      if (!is_video(relative_path.filename())) {
        *error = "not a file";
        return false;
      }
      fs::path resolved;
      if (!resolve(root, relative, &resolved, error)) {
        return false;
      }
      root_t r;
      if (!load_root(root, &r)) {
        *error = "unknown folder";
        return false;
      }
      std::vector<at::name_t> parts;
      if (!at::split_under(r.path, resolved, &parts) || parts.empty()) {
        *error = "not a file";
        return false;
      }
      const auto env = job_env(0, false, false);
      const char *const changed = "failed: path changed";
      at::dir_ptr parent;
#ifdef _WIN32
      std::vector<at::dir_ptr> pinned;
      const bool pin = pin_for_external;
      std::vector<at::dir_ptr> *keep = pin ? &pinned : nullptr;
#else
      const bool pin = false;
      std::vector<at::dir_ptr> *keep = nullptr;
#endif
      if (auto e = at::open_chain(r.path, parts, parts.size() - 1, &parent, changed, env, pin, keep); !e.empty()) {
        *error = e;
        return false;
      }
      at::item_t item;
      if (auto e = at::probe(*parent, parts.back(), at::mode_e::read, &item, changed, env, pin); !e.empty()) {
        *error = e;
        return false;
      }
      if (item.kind == at::kind_e::missing) {
        *error = "not found";
        return false;
      }
#ifdef _WIN32
      at::reopen_data_reparse(&item, pin);  // 重複資料刪除的檔案帶 reparse 屬性但不是連結，照舊可以讀
#endif
      if (item.kind != at::kind_e::file) {
        *error = "not a file";
        return false;
      }
      auto impl = std::make_unique<file_t::impl_t>();
      impl->h = std::move(item.h);
#ifdef _WIN32
      if (pin) {
        impl->pinned = std::move(pinned);
      }
#endif
      out->impl = std::move(impl);
      out->path = std::move(resolved);
      out->size = item.size;
      out->mtime = item.mtime;
      return true;
    }
  }  // namespace

  bool open_file(int root, const std::string &relative, file_t *out, std::string *error) {
    return open_file_impl(root, relative, out, error, false);
  }

  bool open_external_file(int root, const std::string &relative, file_t *out, std::string *error) {
    return open_file_impl(root, relative, out, error, true);
  }

  bool make_external_source(file_t &file, external_source_t *out, std::string *error) {
    *out = external_source_t {};
    if (!file.impl || !file.impl->h.valid()) {
      *error = "not a file";
      return false;
    }
#ifdef _WIN32
    // handle 的真實路徑（已正規化、長檔名）；\\?\ 前綴拿掉，讓外部程式照平常的 Win32 路徑開。
    // open_external_file 已把這個檔和整條上層目錄的 handle 用不含 FILE_SHARE_DELETE 的方式釘住，直到 file_t 釋放。
    std::wstring wide;
    bool got = false;
    const HANDLE h = file.impl->h.h;
    for (const DWORD flag : {static_cast<DWORD>(FILE_NAME_NORMALIZED), static_cast<DWORD>(FILE_NAME_OPENED)}) {
      std::wstring buf(1024, L'\0');
      DWORD n = 0;
      for (int tries = 0; tries < 4; tries++) {
        n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), VOLUME_NAME_DOS | flag);
        if (n == 0) {
          break;
        }
        if (n < buf.size()) {
          buf.resize(n);
          wide = std::move(buf);
          got = true;
          break;
        }
        buf.resize(static_cast<std::size_t>(n) + 1);
      }
      if (got) {
        break;
      }
    }
    fs::path native;
    if (got) {
      if (wide.size() > 8 && wide.compare(0, 8, L"\\\\?\\UNC\\") == 0) {
        native = fs::path(L"\\\\" + wide.substr(8));
      } else if (wide.size() > 4 && wide.compare(0, 4, L"\\\\?\\") == 0) {
        const auto rest = wide.substr(4);
        if (rest.size() >= 7 && rest.compare(0, 7, L"Volume{") == 0) {
          // 像是 \\?\Volume{…}：外部程式不一定開得了，退回原本通過檢查的路徑（同樣被上面的 handle 釘住）
          native = file.path;
        } else {
          native = fs::path(rest);
        }
      } else {
        native = fs::path(wide);
      }
    } else {
      // 少數網路磁碟拿不到正規化路徑：上層都已釘住、檔名也不能改，原本通過檢查的路徑仍指向同一個 handle。
      native = file.path;
    }
    out->native = native;
    out->input = to_utf8(native);
    return true;
#elif defined(__linux__)
    // 用 /proc/self/fd 開一份新的 open file description：跟原 handle 看同一個 inode（改名、刪除、換連結都還是原本的檔），
    // 但位移各自獨立，不會因為子行程 seek 改到 server 這一邊的 handle。
    const std::string proc = "/proc/self/fd/" + std::to_string(file.impl->h.fd);
    int fd = ::open(proc.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      *error = "cannot reopen file handle";
      return false;
    }
    struct stat a {}, b {};
    if (::fstat(file.impl->h.fd, &a) != 0 || ::fstat(fd, &b) != 0 || a.st_dev != b.st_dev || a.st_ino != b.st_ino) {
      ::close(fd);
      *error = "file handle changed";
      return false;
    }
    if (fd < 3) {
      const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
      ::close(fd);
      fd = moved;
      if (fd < 0) {
        *error = "cannot duplicate file handle";
        return false;
      }
    }
    out->fd = fd;
    out->input = "/proc/self/fd/3";  // 子行程把 fd 映到 3
    return true;
#else
    int fd = ::fcntl(file.impl->h.fd, F_DUPFD_CLOEXEC, 3);
    if (fd < 0) {
      *error = "cannot duplicate file handle";
      return false;
    }
    out->fd = fd;
    out->input = "/dev/fd/3";
    return true;
#endif
  }

  bool read_file(file_t &file, std::uint64_t offset, char *data, std::size_t size, std::size_t *got) {
    *got = 0;
    if (!file.impl || !file.impl->h.valid()) {
      return false;
    }
    std::size_t done = 0;
#ifdef _WIN32
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return false;
    }
    LARGE_INTEGER pos {};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file.impl->h.h, pos, nullptr, FILE_BEGIN)) {
      return false;
    }
    while (done < size) {
      const DWORD want = static_cast<DWORD>(std::min<std::size_t>(size - done, 1u << 30));
      DWORD n = 0;
      if (!ReadFile(file.impl->h.h, data + done, want, &n, nullptr)) {
        return false;
      }
      if (n == 0) {
        break;
      }
      done += n;
    }
#else
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return false;
    }
    while (done < size) {
      const ssize_t n = ::pread(file.impl->h.fd, data + done, size - done, static_cast<off_t>(offset + done));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (n == 0) {
        break;
      }
      done += static_cast<std::size_t>(n);
    }
#endif
    *got = done;
    return true;
  }

  // honor_cancel＝false 用在收尾：取消之後還是要把已經建立的目的項目刪乾淨。
  std::string erase_tree(const fs::path &base, const fs::path &root, std::uint64_t id, bool honor_cancel, bool count_progress, at::erase_stats_t *stats = nullptr) {
    return at::erase_tree(base, root, honor_cancel, job_env(id, honor_cancel, count_progress), stats);
  }

  // 複製一律可取消、進度算位元組。*created＝目的的頂層已經建出來（失敗時呼叫端要清掉）。
  // reject_skipped＝移動模式：複製途中遇到被略過的項目就讓整個複製失敗（呼叫端清掉目的、來源不動）。
  std::string copy_tree(const fs::path &src_base, const fs::path &src_root, const fs::path &dst_base, const fs::path &dst_root, std::uint64_t id, bool *created, bool reject_skipped = false) {
    return at::copy_tree(src_base, src_root, dst_base, dst_root, created, job_env(id, true, true), reject_skipped);
  }

  bool cross_device(const std::error_code &ec) {
    if (ec == std::errc::cross_device_link) {
      return true;
    }
#ifdef _WIN32
    // generic_category 的 17 在 Windows 是 EEXIST，不是 ERROR_NOT_SAME_DEVICE。只認 system_category。
    if (ec.category() == std::system_category() && ec.value() == ERROR_NOT_SAME_DEVICE) {
      return true;
    }
#endif
    return false;
  }

  // §MEDIA-FILEOPS：移動的第一步，只在同一個磁碟區內改名。
  // Windows 不用 fs::rename：libstdc++ 的實作帶 MOVEFILE_COPY_ALLOWED｜MOVEFILE_REPLACE_EXISTING，結果是
  // (1) 跨磁碟區的檔案由系統自己整個複製完才返回：沒有進度、不能取消、也不經過下面的空間檢查；
  // (2) 跨磁碟區的資料夾回 ERROR_ACCESS_DENIED，看不出是跨磁碟區，整個移動直接失敗；
  // (3) 目的地在受理之後才出現的檔案會被蓋掉。
  // 不帶旗標時跨磁碟區的檔案與資料夾都回 ERROR_NOT_SAME_DEVICE（交給下面的複製再刪）、目的地已存在回
  // ERROR_ALREADY_EXISTS（不覆蓋）。
  // §REVIEW-1215 R004：原本用完整路徑改名（受理後把中間目錄換成連結就能跑出分享根），POSIX 的 fs::rename 又會
  // 覆蓋執行緒真正改名之前才出現的目的檔。改成從分享根逐層不跟隨連結開到兩邊的父目錄，再用相對名稱改名：
  // Windows 用持有的 handle 設 FileRenameInformationEx（不帶替換旗標），Linux 用 renameat2(RENAME_NOREPLACE)，
  // 其他平台在 renameat 前確認目的地不存在。回傳空字串＝成功、"exists"＝目的地已存在、"cross"＝跨磁碟區。
  std::string rename_in_place(const fs::path &src_base, const fs::path &src, const fs::path &dst_base, const fs::path &dst) {
    const char *const changed = "failed: path changed during move";
    const auto env = job_env(0, false, false);
    std::vector<at::name_t> sparts;
    std::vector<at::name_t> dparts;
    if (!at::split_under(src_base, src, &sparts) || sparts.empty() || !at::split_under(dst_base, dst, &dparts) || dparts.empty()) {
      return "failed: bad path";
    }
    at::dir_ptr sparent;
    at::dir_ptr dparent;
    if (auto err = at::open_chain(src_base, sparts, sparts.size() - 1, &sparent, changed, env); !err.empty()) {
      return err;
    }
    if (auto err = at::open_chain(dst_base, dparts, dparts.size() - 1, &dparent, changed, env); !err.empty()) {
      return err;
    }
    const auto &sname = sparts.back();
    const auto &dname = dparts.back();
#ifdef _WIN32
    at::item_t item;
    if (auto err = at::probe(*sparent, sname, at::mode_e::erase, &item, changed, env); !err.empty()) {
      return err;
    }
    if (item.kind == at::kind_e::missing) {
      return "not found";
    }
    struct rename_info_t {
      ULONG Flags;  // 0＝不覆蓋（舊版 FileRenameInformation 的第一個位元組也是 0）
      HANDLE RootDirectory;
      ULONG FileNameLength;
      WCHAR FileName[1];
    };
    using nt_set_info_t = LONG(NTAPI *)(HANDLE, at::nt::io_status_block_t *, PVOID, ULONG, ULONG);
    const auto set_info = reinterpret_cast<nt_set_info_t>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile")));
    if (!set_info) {
      return "failed: NtSetInformationFile not available";
    }
    const ULONG name_bytes = static_cast<ULONG>(dname.size() * sizeof(wchar_t));
    if (dname.empty() || name_bytes > 0xFFF0) {
      return "failed: bad name";
    }
    // 核心要求長度至少 sizeof(FILE_RENAME_INFORMATION)；名稱只有 1 個字元時 offsetof＋名稱長度會不夠
    std::vector<unsigned char> buf(std::max<std::size_t>(sizeof(rename_info_t), offsetof(rename_info_t, FileName) + name_bytes));
    auto *ri = reinterpret_cast<rename_info_t *>(buf.data());
    ri->Flags = 0;  // 不設 FILE_RENAME_FLAG_REPLACE_IF_EXISTS
    ri->RootDirectory = dparent->h;
    ri->FileNameLength = name_bytes;
    std::memcpy(ri->FileName, dname.data(), name_bytes);
    at::nt::io_status_block_t io {};
    // FileRenameInformationEx＝65（不支援時退回 10：FileRenameInformation）
    LONG st = set_info(item.h.h, &io, buf.data(), static_cast<ULONG>(buf.size()), 65);
    if (st == static_cast<LONG>(0xC0000003) /* INVALID_INFO_CLASS */ || st == static_cast<LONG>(0xC00000BB) /* NOT_SUPPORTED */) {
      io = {};
      st = set_info(item.h.h, &io, buf.data(), static_cast<ULONG>(buf.size()), 10);
    }
    if (st >= 0) {
      return {};
    }
    const DWORD dos = at::nt::to_dos(st);
    if (st == at::nt::k_status_object_name_collision || dos == ERROR_ALREADY_EXISTS || dos == ERROR_FILE_EXISTS) {
      return "exists";
    }
    if (dos == ERROR_NOT_SAME_DEVICE) {
      return "cross";
    }
    return win_failed(dos);
#else
    auto fallback_check_then_rename = [&]() -> std::string {
      struct stat st {};
      if (::fstatat(dparent->fd, dname.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        return "exists";
      }
      if (errno != ENOENT) {
        return failed_errno(errno);
      }
      if (::renameat(sparent->fd, sname.c_str(), dparent->fd, dname.c_str()) != 0) {
        if (errno == EEXIST) {
          return "exists";
        }
        if (errno == EXDEV) {
          return "cross";
        }
        if (errno == ENOENT) {
          return "not found";
        }
        return failed_errno(errno);
      }
      return {};
    };
#ifdef __linux__
    #ifndef RENAME_NOREPLACE
      #define RENAME_NOREPLACE (1u << 0)
    #endif
    long r;
    do {
      r = ::syscall(SYS_renameat2, sparent->fd, sname.c_str(), dparent->fd, dname.c_str(), RENAME_NOREPLACE);
    } while (r != 0 && errno == EINTR);
    if (r == 0) {
      return {};
    }
    if (errno == EEXIST) {
      return "exists";
    }
    if (errno == EXDEV) {
      return "cross";
    }
    if (errno == ENOENT) {
      return "not found";
    }
    if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) {
      // 檔案系統不支援 RENAME_NOREPLACE：退回先確認不存在再 renameat（此路徑仍有極小的競爭窗口）
      return fallback_check_then_rename();
    }
    return failed_errno(errno);
#else
    return fallback_check_then_rename();
#endif
#endif
  }

  std::string no_space(const fs::path &dest_dir, std::uint64_t bytes) {
    std::error_code ec;
    const auto sp = fs::space(dest_dir, ec);
    if (ec) {
      return failed_ec(ec);
    }
    if (static_cast<std::uintmax_t>(bytes) > sp.available) {
      return "no space";
    }
    return {};
  }

  std::string run_op(std::uint64_t id, const std::string &op, const fs::path &src_base, const fs::path &src, const fs::path &dst_base, const fs::path &dst, bool src_is_link, bool force_copy_for_test, bool *need_cleanup, fs::path *cleanup) {
    *need_cleanup = false;
    if (op == "delete") {
      std::uint64_t n = 0;
      auto err = count_items(src_base, src, id, &n);
      if (!err.empty()) {
        return err;
      }
      job_set_total(id, n);
      return erase_tree(src_base, src, id, true, true);
    }
    // §REVIEW-1215 R004：複製頂層連結時 copy_tree 只略過它、created 保持 false，原本會以成功結束；
    // 明確回錯誤，不要讓 client 以為複製完成。
    if (op == "copy" && (src_is_link || classify(src).type == kind_e::reparse)) {
      return "failed: cannot copy a link";
    }
    std::uint64_t n = 0;
    std::uint64_t links = 0;
    auto err = count_bytes(src_base, src, id, &n, &links);
    if (!err.empty()) {
      return err;
    }
    job_set_total(id, n);
    if (job_cancelled(id)) {
      return "cancelled";
    }
    if (op == "move") {
      // force_copy_for_test 僅供單元測試在同一磁碟區模擬跨磁碟區（強制走複製再刪）
      const auto renamed = force_copy_for_test ? std::string("cross") : rename_in_place(src_base, src, dst_base, dst);
      if (renamed.empty()) {
        job_set_done(id, n);
        return {};
      }
      // 目的地在我們檢查之後被建出來：跟同步的 409 用同一個字，不覆蓋
      if (renamed == "exists") {
        return "exists";
      }
      if (!media_move_policy::copy_after_rename(renamed)) {
        return renamed;
      }
      // 跨磁碟區才複製再刪。連結沒辦法這樣搬：複製會略過它，接著刪來源就會把連結弄丟。
      // 資料夾裡面藏著連結也一樣（links 是上面走訪時數到的），整個不搬，來源原封不動。
      if (src_is_link || is_reparse_path(src) || links != 0) {
        return "failed: cannot move a link across volumes";
      }
    }
    // 空間檢查放在工作執行緒、真正複製之前：HTTPS 只有一條執行緒，受理時不能把整棵樹走完。
    // 失敗字串仍是 "no space"，由 opstatus 的 Error 送出（State=failed）。
    err = no_space(dst.parent_path(), n);
    if (!err.empty()) {
      return err;
    }
    // §MEDIA-XVOL：複製前記下來源是不是資料夾（刪來源失敗時要決定目的的複本留不留）
    const bool src_is_dir = classify(src).type == kind_e::dir;
    bool created = false;
    try {
      err = copy_tree(src_base, src, dst_base, dst, id, &created, op == "move");
    } catch (...) {
      // 例外發生時目的資料夾可能已經建出來；旗標寫進呼叫端，外層才清得掉
      if (created) {
        *need_cleanup = true;
        *cleanup = dst;
      }
      throw;
    }
    if (err.empty() && op == "copy" && !created && (src_is_link || classify(src).type == kind_e::reparse)) {
      // 受理之後頂層才被換成連結：copy_tree 會略過它，一樣不能算成功
      err = "failed: cannot copy a link";
    }
    if (created && !err.empty()) {
      *need_cleanup = true;
      *cleanup = dst;
    }
    if (!err.empty()) {
      return err;
    }
    if (op == "move") {
      // 複製已經完成，這裡不再看取消：停在半路會同時留下目的與刪到一半的來源
      at::erase_stats_t stats;
      const auto erased = erase_tree(src_base, src, id, false, false, &stats);
      if (erased.empty()) {
        return {};
      }
      // §MEDIA-XVOL（T47）：依實際刪除明細判斷目的複本去留；log 只印數量與錯誤碼，不含使用者檔名或路徑
      std::error_code still_ec;
      const bool src_still_there = fs::exists(fs::symlink_status(src, still_ec)) && !still_ec;
      media_move_policy::delete_progress_t progress;
      progress.src_is_dir = src_is_dir;
      progress.src_still_there = src_still_there;
      progress.files_removed = stats.files_removed;
      progress.dirs_removed = stats.dirs_removed;
      progress.other_removed = stats.other_removed;
      progress.uncertain = stats.uncertain;
      const auto action = media_move_policy::decide_after_failed_delete(progress);
      if (action == media_move_policy::failed_delete_action_e::drop_copy && created) {
        BOOST_LOG(info) << "[VIPLE-MEDIA] op=move source delete failed (intact, removing copy): files_removed="sv
                        << stats.files_removed << " dirs_removed="sv << stats.dirs_removed << " other_removed="sv
                        << stats.other_removed << " uncertain="sv << stats.uncertain << " err="sv << stats.first_error_code;
        *need_cleanup = true;
        *cleanup = dst;
      } else {
        BOOST_LOG(warning) << "[VIPLE-MEDIA] op=move source delete failed (partial, keeping copy): files_removed="sv
                           << stats.files_removed << " dirs_removed="sv << stats.dirs_removed << " other_removed="sv
                           << stats.other_removed << " uncertain="sv << stats.uncertain << " err="sv << stats.first_error_code;
      }
      return media_move_policy::failed_delete_message(action, erased);
    }
    return {};
  }

  void finish_job(std::uint64_t id, const std::string &op, int root, int droot, bool has_dest, const std::string &result) {
    {
      auto &r = runner();
      std::lock_guard<std::mutex> lk(r.mu);
      if (r.job.id != id) {
        return;
      }
      if (result.empty()) {
        r.job.state = "done";
        r.job.error.clear();
      } else if (result == "cancelled") {
        r.job.state = "cancelled";
        r.job.error.clear();
      } else {
        r.job.state = "failed";
        r.job.error = result;
      }
      r.job.running = false;
      r.job.cancel = false;
    }
    log_op(op, root, has_dest, droot, result.empty() ? "ok" : result);
  }

  void perform_job(std::uint64_t id, std::string op, int root_index, int droot, bool has_dest, fs::path src_base, fs::path src, fs::path dst_base, fs::path dst, bool src_is_link, bool force_copy_for_test) {
    bool need_cleanup = false;
    fs::path cleanup;
    std::string result;
    try {
      result = run_op(id, op, src_base, src, dst_base, dst, src_is_link, force_copy_for_test, &need_cleanup, &cleanup);
    } catch (const std::exception &ex) {
      result = failed_text(utf_utils::acp_to_utf8(ex.what()));
    } catch (...) {
      result = "failed: unknown error";
    }
    if (need_cleanup && !result.empty()) {
      try {
        const auto left = erase_tree(dst_base, cleanup, id, false, false);
        if (!left.empty()) {
          BOOST_LOG(warning) << "[VIPLE-MEDIA] op="sv << op << " root="sv << root_index << " cleanup failed"sv;
        }
      } catch (...) {
        BOOST_LOG(warning) << "[VIPLE-MEDIA] op="sv << op << " root="sv << root_index << " cleanup failed"sv;
      }
    }
    finish_job(id, op, root_index, droot, has_dest, result);
  }

  std::vector<std::string> split_rel(const std::string &rel) {
    std::vector<std::string> parts;
    std::string part;
    for (std::size_t i = 0; i <= rel.size(); i++) {
      if (i == rel.size() || rel[i] == '/' || rel[i] == '\\') {
        if (!part.empty() && part != ".") {
          parts.push_back(part);
        }
        part.clear();
      } else {
        part.push_back(rel[i]);
      }
    }
    return parts;
  }

  struct located_t {
    fs::path node;
    bool is_link = false;
    bool ok = false;
    op_result_t err;
  };

  // resolve 通過之後才用。最後一個元件若是連結，回傳連結自己（不回目標）；中間的連結不穿越。
  located_t locate_source(const root_t &root, const std::string &relative) {
    located_t out;
    fs::path resolved;
    std::string e;
    if (!resolve(root.index, relative, &resolved, &e)) {
      out.err = result_of(404, "not found");
      return out;
    }
    fs::path direct = root.path;
    if (!relative.empty()) {
      const auto parts = split_rel(relative);
      for (std::size_t i = 0; i < parts.size(); i++) {
        if (parts[i] == "..") {
          out.err = result_of(404, "not found");
          return out;
        }
        fs::path part_path;
        if (!try_from_utf8(parts[i], &part_path)) {
          out.err = result_of(404, "not found");
          return out;
        }
        direct /= part_path;
        if (!within(root.path, direct)) {
          out.err = result_of(404, "not found");
          return out;
        }
        if (is_reparse_path(direct)) {
          if (i + 1 != parts.size()) {
            out.err = result_of(404, "not found");
            return out;
          }
          out.node = direct;
          out.is_link = true;
          out.ok = true;
          return out;
        }
      }
    }
    out.node = resolved;
    out.ok = true;
    return out;
  }

  bool load_root(int index, root_t *out) {
    for (const auto &r : roots()) {
      if (r.index == index) {
        *out = r;
        return true;
      }
    }
    return false;
  }

  // media_write 關著時不區分根編號對不對，避免用錯誤碼探詢。
  op_result_t reject_unwritable(int index, root_t *out) {
    if (!config::nvhttp.media_write) {
      return result_of(403, "read-only");
    }
    if (!load_root(index, out)) {
      return result_of(404, "not found");
    }
    if (!root_writable(*out)) {
      return result_of(403, "read-only");
    }
    return result_of(200, {});
  }

  bool claim_job(std::uint64_t *id, op_result_t *err) {
    auto &r = runner();
    std::thread stale;
    {
      std::lock_guard<std::mutex> lk(r.mu);
      if (r.job.running) {
        *err = result_of(409, "busy");
        return false;
      }
      stale = std::move(r.thr);
    }
    // 上一條已經跑完，detach 免得在 HTTPS 那條執行緒上 join
    if (stale.joinable()) {
      stale.detach();
    }
    std::lock_guard<std::mutex> lk(r.mu);
    if (r.job.running) {
      *err = result_of(409, "busy");
      return false;
    }
    const auto new_id = r.next_id++;
    if (r.next_id == 0) {
      r.next_id = 1;
    }
    r.job = job_slot_t {};
    r.job.id = new_id;
    r.job.state = "running";
    r.job.running = true;
    *id = new_id;
    return true;
  }

  op_result_t logged(const std::string &op, int root, bool has_dest, int droot, op_result_t r) {
    log_op(op, root, has_dest, droot, r.status == 200 ? "ok" : r.message);
    return r;
  }

  std::string child_name_of(const fs::path &node) {
    return to_utf8(node.filename());
  }

  // 父資料夾或目的資料夾：用 resolve 的結果（已經在分享根裡），再確認它是真的資料夾而不是連結。
  bool locate_dir(int index, const std::string &rel, fs::path *out, op_result_t *err) {
    std::string e;
    if (!resolve(index, rel, out, &e)) {
      *err = result_of(404, "not found");
      return false;
    }
    const auto k = classify(*out);
    if (k.type == kind_e::error) {
      *err = result_of(500, k.error.empty() ? std::string("failed: unknown error") : k.error);
      return false;
    }
    if (k.type != kind_e::dir) {
      *err = result_of(404, "not found");
      return false;
    }
    return true;
  }

  // 空字串＝不存在；"exists"＝已有同名；其他是 failed:
  std::string occupant(const fs::path &p) {
    std::error_code ec;
    const auto st = fs::symlink_status(p, ec);
    if (ec) {
      if (is_absent(ec)) {
        return {};
      }
      return failed_ec(ec);
    }
    if (fs::exists(st)) {
      return "exists";
    }
    return {};
  }

  bool root_writable(const root_t &root) {
  // 磁碟機根（整台 PC）不開放寫入：範圍太大，而且拔插會讓編號對到別的槽
  return config::nvhttp.media_write && !root.drive;
}

bool valid_name(const std::string &name) {
  return name_ok(name);
}

op_result_t make_directory(int root, const std::string &parent, const std::string &name) {
  if (!name_ok(name)) {
    return logged("mkdir", root, false, 0, result_of(400, "bad name"));
  }
  root_t folder;
  const auto gate = reject_unwritable(root, &folder);
  if (gate.status != 200) {
    return logged("mkdir", root, false, 0, gate);
  }
  if (job_running()) {
    return logged("mkdir", root, false, 0, result_of(409, "busy"));
  }
  fs::path dir;
  op_result_t err;
  if (!locate_dir(root, parent, &dir, &err)) {
    return logged("mkdir", root, false, 0, err);
  }
  fs::path name_path;
  if (!try_from_utf8(name, &name_path)) {
    return logged("mkdir", root, false, 0, result_of(400, "bad name"));
  }
  const fs::path dest = dir / name_path;
  if (!within(folder.path, dest)) {
    return logged("mkdir", root, false, 0, result_of(404, "not found"));
  }
  // §REVIEW-1215 R004：原本用完整路徑 create_directory，受理後把父目錄換成連結就會在分享根外建目錄。
  // 改成從分享根逐層不跟隨連結開到父目錄，再用持有的 handle 相對 mkdirat／NtCreateFile。
  const auto env = job_env(0, false, false);
  std::vector<at::name_t> pparts;
  if (!at::split_under(folder.path, dir, &pparts)) {
    return logged("mkdir", root, false, 0, result_of(500, "failed: bad path"));
  }
  at::dir_ptr parent_handle;
  if (auto e = at::open_chain(folder.path, pparts, pparts.size(), &parent_handle, "failed: path changed during mkdir", env); !e.empty()) {
    const int code = e == "not found" ? 404 : 500;
    return logged("mkdir", root, false, 0, result_of(code, e));
  }
  at::name_t native_name = name_path.native();
  at::handle_t made;
  const auto me = at::make_dir(*parent_handle, native_name, &made, "failed: path changed during mkdir", env);
  if (!me.empty()) {
    const int code = me == "exists" ? 409 : 500;
    return logged("mkdir", root, false, 0, result_of(code, me));
  }
  return logged("mkdir", root, false, 0, result_of(200, {}));
}

op_result_t start_background(const std::string &op, int root, const std::string &path, int droot, const std::string &dpath, bool has_dest, bool force_copy_for_test) {
  const bool is_delete = op == "delete" && !has_dest;
  const bool is_copy = op == "copy" && has_dest;
  const bool is_move = op == "move" && has_dest;
  if (!is_delete && !is_copy && !is_move) {
    return logged(op == "delete" || op == "copy" || op == "move" ? op : "unknown", root, has_dest, droot, result_of(400, "bad request"));
  }
  // 刪除或移動分享根自己會把整個根拿掉，沒有上層可以留在分享範圍裡
  if ((is_delete || is_move) && path.empty()) {
    return logged(op, root, has_dest, droot, result_of(400, "bad request"));
  }
  root_t src_root;
  const auto gate = reject_unwritable(root, &src_root);
  if (gate.status != 200) {
    return logged(op, root, has_dest, droot, gate);
  }
  root_t dst_root;
  if (has_dest) {
    const auto gate_dst = reject_unwritable(droot, &dst_root);
    if (gate_dst.status != 200) {
      return logged(op, root, true, droot, gate_dst);
    }
  }
  const auto located = locate_source(src_root, path);
  if (!located.ok) {
    return logged(op, root, has_dest, droot, located.err);
  }
  if ((is_delete || is_move) && located.node == src_root.path) {
    return logged(op, root, has_dest, droot, result_of(400, "bad request"));
  }
  if (is_copy && located.is_link) {
    // §REVIEW-1215 R004：copy_tree 會略過頂層連結且不建立任何目的項目，不能以成功受理
    return logged(op, root, has_dest, droot, result_of(400, "failed: cannot copy a link"));
  }
  fs::path dest_final;
  if (has_dest) {
    fs::path dest_dir;
    op_result_t err;
    if (!locate_dir(droot, dpath, &dest_dir, &err)) {
      return logged(op, root, true, droot, err);
    }
    const auto leaf = child_name_of(located.node);
    if (leaf.empty() || leaf == "." || leaf == "..") {
      return logged(op, root, true, droot, result_of(400, "bad name"));
    }
    dest_final = dest_dir / located.node.filename();
    if (!within(dst_root.path, dest_final)) {
      return logged(op, root, true, droot, result_of(404, "not found"));
    }
    if (!located.is_link) {
      const auto k = classify(located.node);
      if (k.type == kind_e::error) {
        return logged(op, root, true, droot, result_of(500, k.error.empty() ? std::string("failed: unknown error") : k.error));
      }
      if (k.type == kind_e::dir && into_itself(located.node, dest_dir)) {
        return logged(op, root, true, droot, result_of(409, "into itself"));
      }
    }
    const auto occ = occupant(dest_final);
    if (!occ.empty()) {
      const int code = occ == "exists" ? 409 : 500;
      return logged(op, root, true, droot, result_of(code, occ));
    }
  }
  if (job_running()) {
    return logged(op, root, has_dest, droot, result_of(409, "busy"));
  }
  std::uint64_t id = 0;
  op_result_t claim_err;
  if (!claim_job(&id, &claim_err)) {
    return logged(op, root, has_dest, droot, claim_err);
  }
  try {
    std::thread th([id, op, root, droot, has_dest, src_base = src_root.path, src = located.node, dst_base = has_dest ? dst_root.path : fs::path {}, dest_final, link = located.is_link, force_copy_for_test]() {
      perform_job(id, op, root, droot, has_dest, src_base, src, dst_base, dest_final, link, force_copy_for_test);
    });
    auto &run = runner();
    std::lock_guard<std::mutex> lk(run.mu);
    run.thr = std::move(th);
  } catch (const std::exception &ex) {
    const auto msg = failed_text(utf_utils::acp_to_utf8(ex.what()));
    finish_job(id, op, root, droot, has_dest, msg);
    return result_of(500, msg);
  } catch (...) {
    finish_job(id, op, root, droot, has_dest, "failed: unknown error");
    return result_of(500, "failed: unknown error");
  }
  return result_of(200, {}, id);
}

bool client_active() {
  return std::chrono::steady_clock::now().time_since_epoch().count() < g_active_until.load() || job_running();
}

op_result_t background_status(std::uint64_t id, job_status_t *out) {
  auto &run = runner();
  std::lock_guard<std::mutex> lk(run.mu);
  if (run.job.id != id || run.job.state.empty()) {
    return result_of(404, "not found");
  }
  if (out != nullptr) {
    out->state = run.job.state;
    out->done = run.job.done;
    out->total = run.job.total;
    out->error = run.job.error;
  }
  return result_of(200, {});
}

op_result_t background_cancel(std::uint64_t id) {
  bool known = false;
  bool running = false;
  {
    auto &run = runner();
    std::lock_guard<std::mutex> lk(run.mu);
    if (run.job.id == id && !run.job.state.empty()) {
      known = true;
      running = run.job.running;
      if (running) {
        run.job.cancel = true;
      }
    }
  }
  if (!known) {
    BOOST_LOG(info) << "[VIPLE-MEDIA] op=cancel id="sv << id << " result=not found"sv;
    return result_of(404, "not found");
  }
  // 還在跑的那一行由工作自己收尾時寫（result=cancelled）。這裡只記「已經結束、沒有東西可取消」。
  if (!running) {
    BOOST_LOG(info) << "[VIPLE-MEDIA] op=cancel id="sv << id << " result=ok"sv;
  }
  return result_of(200, {});
}

int self_test() {
    int failures = 0;
    auto check = [&](const char *name, bool ok) {
      if (!ok) {
        failures++;
        BOOST_LOG(error) << "[VIPLE-MEDIA] selftest FAIL "sv << name;
      }
    };
    std::uint64_t b = 0, e = 0;
    check("range-open", parse_range("bytes=100-", 1000, 0, &b, &e) && b == 100 && e == 999);
    check("range-capped", parse_range("bytes=100-", 1000, 64, &b, &e) && b == 100 && e == 163);
    check("range-closed", parse_range("bytes=10-19", 1000, 0, &b, &e) && b == 10 && e == 19);
    check("range-suffix", parse_range("bytes=-100", 1000, 0, &b, &e) && b == 900 && e == 999);
    check("range-none", parse_range("", 1000, 0, &b, &e) && b == 0 && e == 999);
    check("range-past-end", !parse_range("bytes=1000-", 1000, 0, &b, &e));
    check("range-multi", !parse_range("bytes=0-1,5-6", 1000, 0, &b, &e));
    check("range-garbage", !parse_range("bytes=x-", 1000, 0, &b, &e));
    check("path-dotdot", !safe_relative("a/../../b") && !safe_relative("..") && !safe_relative("/etc/passwd") &&
                           !safe_relative("C:/x") && !safe_relative("a\\..\\b"));
    check("path-ok", safe_relative("") && safe_relative("Movies/a.mkv") && safe_relative("a..b/c"));
    check("within", within(fs::path("/a/b"), fs::path("/a/b/c")) && within(fs::path("/a/b"), fs::path("/a/b")) &&
                      !within(fs::path("/a/b"), fs::path("/a/bc")) && !within(fs::path("/a/b"), fs::path("/a")));
    check("name-ok", valid_name("Movies") && valid_name("a..b") && valid_name("a b") && valid_name(std::string(255, 'a')) && valid_name("中文") &&
                        valid_name("com10") && valid_name("console"));
    check("name-empty", !valid_name("") && !valid_name(".") && !valid_name(".."));
    check("name-chars", !valid_name("a/b") && !valid_name("a\\b") && !valid_name("a:b") && !valid_name("a*b") && !valid_name("a?b") &&
                          !valid_name("a\"b") && !valid_name("a<b") && !valid_name("a>b") && !valid_name("a|b"));
    check("name-ctrl", !valid_name("a\n") && !valid_name(std::string("a\0b", 3)) && !valid_name(std::string("\xC2\x85", 2)));
    check("name-long", !valid_name(std::string(256, 'a')));
    check("name-utf8", !valid_name(std::string("\xC0\xAF", 2)) && !valid_name("a.") && !valid_name("a ") && !valid_name("con") &&
                         !valid_name("CON.txt") && !valid_name("nul") && !valid_name("com1") && !valid_name("lpt9"));
    check("into-self", into_itself(fs::path("/share/Movies"), fs::path("/share/Movies")) &&
                         into_itself(fs::path("/share/Movies"), fs::path("/share/Movies/Sub")) &&
                         !into_itself(fs::path("/share/Movies"), fs::path("/share")) &&
                         !into_itself(fs::path("/share/Movies"), fs::path("/share/Movies2")));
    {
      const bool saved = config::nvhttp.media_write;
      const root_t folder {0, "v", fs::path("v"), false};
      const root_t drive {1, "C", fs::path("C"), true};
      config::nvhttp.media_write = false;
      check("write-off", !root_writable(folder) && !root_writable(drive));
      config::nvhttp.media_write = true;
      check("write-on", root_writable(folder) && !root_writable(drive));
      config::nvhttp.media_write = saved;
    }
    {
      // 移動的第一步：同一個磁碟區內改名；目的地已經有東西時不可蓋掉，錯誤要認得出是「已存在」而不是跨磁碟區
      std::error_code ec;
      const auto dir = fs::temp_directory_path(ec) / ("viple_media_selftest_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
      fs::create_directories(dir / "d1" / "sub", ec);
      // 暫存資料夾的路徑可能有非 ASCII 字元（使用者名稱）：Windows 用寬字元開檔
      auto open_for_test = [](const fs::path &p, bool write) -> FILE * {
#ifdef _WIN32
        return _wfopen(p.c_str(), write ? L"wb" : L"rb");
#else
        return std::fopen(p.c_str(), write ? "wb" : "rb");
#endif
      };
      auto put = [open_for_test](const fs::path &p, const char *text) {
        if (FILE *f = open_for_test(p, true)) {
          std::fputs(text, f);
          std::fclose(f);
        }
      };
      auto get = [open_for_test](const fs::path &p) {
        std::string out;
        if (FILE *f = open_for_test(p, false)) {
          char buf[16] = {};
          out.assign(buf, std::fread(buf, 1, sizeof(buf), f));
          std::fclose(f);
        }
        return out;
      };
      put(dir / "a", "A");
      put(dir / "b", "B");
      put(dir / "d1" / "sub" / "f", "F");
      check("rename-file", rename_in_place(dir, dir / "a", dir, dir / "a2").empty() && get(dir / "a2") == "A" && !fs::exists(dir / "a"));
      check("rename-dir", rename_in_place(dir, dir / "d1", dir, dir / "d2").empty() && get(dir / "d2" / "sub" / "f") == "F" && !fs::exists(dir / "d1"));
      check("rename-missing", rename_in_place(dir, dir / "missing", dir, dir / "x") == "not found" && !fs::exists(dir / "x"));
      // §REVIEW-1215 R004：POSIX 也要不覆蓋（原本只有 Windows 測）
      check("rename-no-overwrite", rename_in_place(dir, dir / "a2", dir, dir / "b") == "exists" && get(dir / "b") == "B" && get(dir / "a2") == "A");
#ifdef _WIN32
      check("cross-device-code", cross_device(std::error_code(ERROR_NOT_SAME_DEVICE, std::system_category())) &&
                                   !cross_device(std::error_code(ERROR_ACCESS_DENIED, std::system_category())) &&
                                   !cross_device(std::error_code(17, std::generic_category())));
#endif
      check("cross-device-errc", cross_device(std::make_error_code(std::errc::cross_device_link)));
      // §REVIEW-1213 H6：背景工作走的包裝（分享根＋目標路徑）。競爭情境在 tests/unit/test_media_share_at.cpp。
      {
        bool created = false;
        check("tree-copy", copy_tree(dir, dir / "d2", dir, dir / "d3", 0, &created).empty() && created && get(dir / "d3" / "sub" / "f") == "F");
        check("tree-erase", erase_tree(dir, dir / "d3", 0, false, false).empty() && !fs::exists(dir / "d3") && get(dir / "d2" / "sub" / "f") == "F");
        check("tree-erase-root", !erase_tree(dir, dir, 0, false, false).empty() && fs::exists(dir / "d2"));
      }
      fs::remove_all(dir, ec);
    }
    return failures;
  }

}  // namespace media_share
