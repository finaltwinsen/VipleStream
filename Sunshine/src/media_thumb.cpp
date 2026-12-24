/**
 * @file src/media_thumb.cpp
 * @brief VipleStream §VR-PLAYER-THUMB（2026-10-23）：影片模式「電腦」分頁的縮圖，由 host 產生（/viple/media/thumb）。
 *
 * server 連結的 FFmpeg 只有編碼用的 libavcodec／libswscale／libavutil，沒有 libavformat，拆不開 mp4／mkv，
 * 所以改用作業系統本來就有的縮圖：
 *   - Windows：Shell 的 IShellItemImageFactory（檔案總管用的同一套，系統自己快取），WIC 縮成寬 320 的 JPEG。
 *     server 以 SYSTEM 執行，縮圖一定在「模擬目前登入的使用者」之下做（code review 2026-10-23）：Shell 與第三方縮圖
 *     處理程式、解碼器會解析分享資料夾裡別人放進去的檔案，不能用 SYSTEM 權限跑；模擬之後也才拿得到使用者的縮圖快取
 *     與 HKCU 註冊的處理程式。沒有登入的使用者就不做。
 *   - Linux：先找 freedesktop 縮圖快取（~/.cache/thumbnails，過期的不用），沒有就呼叫 ffmpegthumbnailer 或 ffmpeg。
 * 都拿不到時回 false（端點回 404，client 顯示預設圖示）。工作執行緒自己拿序列鎖，一次只做一張；同時排隊的最多
 * k_max_pending 個（超過直接回失敗）；單張整體期限 k_thumb_timeout（Linux 的幾個工具共用），呼叫端最多等 k_wait_timeout。
 * 成功縮圖另留一份有上限的行程內快取（media_thumb_cache.h）：key 帶檔案身分、大小與修改時間，同一個檔同時被要
 * 兩次只轉一次，失敗只記短時間；只省轉檔，分享根、路徑與 handle 檢查每次都照做。
 */
#include "media_share.h"
#include "media_thumb_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "logging.h"
#include "media_xcode_logic.h"
#include "src/utf_utils.h"

#ifdef _WIN32
  #include "src/platform/windows/misc.h"

  #include <windows.h>
  #include <shlwapi.h>
  #include <shobjidl.h>
  #include <wincodec.h>
#elif defined(__linux__)
  #include <cstdlib>
  #include <fcntl.h>
  #include <signal.h>
  #include <sys/prctl.h>
  #include <sys/resource.h>
  #include <sys/stat.h>
  #include <sys/syscall.h>
  #include <sys/wait.h>
  #include <unistd.h>

  #include <boost/process/v1.hpp>
  #include <boost/process/v1/search_path.hpp>
  #include <openssl/evp.h>
#endif

namespace fs = std::filesystem;
using namespace std::literals;

namespace media_share {

  namespace {
    constexpr int k_thumb_width = 320;
    constexpr auto k_thumb_timeout = 8s;   // 單張的整體期限（Linux 的幾個工具共用）
    constexpr auto k_wait_timeout = 20s;   // 呼叫端最多等這麼久（含排隊）
    constexpr int k_max_pending = 6;       // 同時排隊／進行中的上限

    struct thumb_result_t {
      bool ok = false;
      std::string data;
      std::string content_type;
      std::string error;
    };

    std::int64_t monotonic_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::int64_t wall_seconds() {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    thumb_cache::cache_t &thumbnail_cache() {
      // 縮圖 worker 是 detach 的，行程從別的路徑結束時可能還在跑；這份快取故意不解構，避免靜態解構和 worker 搶鎖
      static auto *instance = new thumb_cache::cache_t();
      return *instance;
    }

    // 快取 key 的檔案身分取自已經驗證過的 handle（Linux 經 make_external_source 拿到的 fd 做 fstat；
    // Windows 用 handle 查出的真實路徑另開唯讀屬性 handle 拿 volume serial＋file index），不是用路徑猜。
    bool make_cache_key(file_t &file, thumb_cache::key_t *key) {
      *key = thumb_cache::key_t {};
      const auto u8 = file.path.u8string();
      key->path = std::string(u8.begin(), u8.end());
      key->size = file.size;
      key->mtime = file.mtime;
      if (!thumb_cache::usable(*key)) {
        return false;
      }
      external_source_t src;
      std::string err;
      if (!make_external_source(file, &src, &err)) {
        return false;
      }
#ifdef _WIN32
      if (src.native.empty()) {
        return false;
      }
      const HANDLE h = CreateFileW(src.native.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        return false;
      }
      BY_HANDLE_FILE_INFORMATION info {};
      const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
      CloseHandle(h);
      if (!ok) {
        return false;
      }
      key->id_a = info.dwVolumeSerialNumber;
      key->id_b = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
#elif defined(__linux__)
      struct stat st {};
      if (::fstat(src.fd, &st) != 0) {
        return false;
      }
      key->id_a = static_cast<std::uint64_t>(st.st_dev);
      key->id_b = static_cast<std::uint64_t>(st.st_ino);
#else
      (void) src;
      return false;
#endif
      return true;
    }

#ifdef _WIN32
    // 最小的 COM 指標（不依賴 WRL；MinGW 與 MSVC 都能編）
    template<class T>
    struct com_ptr {
      T *p = nullptr;
      com_ptr() = default;
      com_ptr(const com_ptr &) = delete;
      com_ptr &operator=(const com_ptr &) = delete;
      ~com_ptr() {
        if (p) {
          p->Release();
        }
      }
      T **put() {
        return &p;
      }
      T *operator->() const {
        return p;
      }
      T *get() const {
        return p;
      }
    };

    thumb_result_t shell_thumbnail_as_current_thread(const fs::path &path) {
      thumb_result_t r;
      const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
      HBITMAP hbmp = nullptr;
      auto fail = [&](const char *what, HRESULT hr) {
        char buf[96];
        snprintf(buf, sizeof(buf), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        r.error = buf;
      };
      do {
        com_ptr<IShellItemImageFactory> factory;
        HRESULT hr = SHCreateItemFromParsingName(path.wstring().c_str(), nullptr, IID_PPV_ARGS(factory.put()));
        if (FAILED(hr)) {
          fail("SHCreateItemFromParsingName", hr);
          break;
        }
        // THUMBNAILONLY：沒有縮圖時失敗，不要拿檔案類型的圖示充數
        hr = factory->GetImage(SIZE {k_thumb_width, k_thumb_width}, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
        if (FAILED(hr) || hbmp == nullptr) {
          fail("GetImage", hr);
          break;
        }
        com_ptr<IWICImagingFactory> wic;
        hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()));
        if (FAILED(hr)) {
          fail("WIC factory", hr);
          break;
        }
        com_ptr<IWICBitmap> bmp;
        hr = wic->CreateBitmapFromHBITMAP(hbmp, nullptr, WICBitmapIgnoreAlpha, bmp.put());
        if (FAILED(hr)) {
          fail("CreateBitmapFromHBITMAP", hr);
          break;
        }
        UINT w = 0, h = 0;
        bmp->GetSize(&w, &h);
        if (w == 0 || h == 0) {
          r.error = "empty thumbnail";
          break;
        }
        IWICBitmapSource *src = bmp.get();
        com_ptr<IWICBitmapScaler> scaler;
        if (w > static_cast<UINT>(k_thumb_width)) {
          const UINT th = std::max<UINT>(1, h * k_thumb_width / w);
          if (SUCCEEDED(wic->CreateBitmapScaler(scaler.put())) &&
              SUCCEEDED(scaler->Initialize(bmp.get(), k_thumb_width, th, WICBitmapInterpolationModeFant))) {
            src = scaler.get();
          }
        }
        com_ptr<IWICFormatConverter> conv;
        hr = wic->CreateFormatConverter(conv.put());
        if (SUCCEEDED(hr)) {
          hr = conv->Initialize(src, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
        }
        if (FAILED(hr)) {
          fail("format converter", hr);
          break;
        }
        com_ptr<IStream> stream;
        stream.p = SHCreateMemStream(nullptr, 0);
        if (stream.p == nullptr) {
          r.error = "SHCreateMemStream failed";
          break;
        }
        com_ptr<IWICBitmapEncoder> enc;
        com_ptr<IWICBitmapFrameEncode> frame;
        com_ptr<IPropertyBag2> props;
        hr = wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.put());
        if (SUCCEEDED(hr)) {
          hr = enc->Initialize(stream.get(), WICBitmapEncoderNoCache);
        }
        if (SUCCEEDED(hr)) {
          hr = enc->CreateNewFrame(frame.put(), props.put());
        }
        if (SUCCEEDED(hr) && props.get() != nullptr) {
          PROPBAG2 opt = {};
          opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
          VARIANT v;
          VariantInit(&v);
          v.vt = VT_R4;
          v.fltVal = 0.8f;
          props->Write(1, &opt, &v);  // 失敗就用預設品質
        }
        UINT ow = 0, oh = 0;
        conv->GetSize(&ow, &oh);
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(hr)) {
          hr = frame->Initialize(props.get());
        }
        if (SUCCEEDED(hr)) {
          hr = frame->SetSize(ow, oh);
        }
        if (SUCCEEDED(hr)) {
          hr = frame->SetPixelFormat(&pf);
        }
        if (SUCCEEDED(hr)) {
          hr = frame->WriteSource(conv.get(), nullptr);
        }
        if (SUCCEEDED(hr)) {
          hr = frame->Commit();
        }
        if (SUCCEEDED(hr)) {
          hr = enc->Commit();
        }
        if (FAILED(hr)) {
          fail("JPEG encode", hr);
          break;
        }
        STATSTG st = {};
        if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0 || st.cbSize.QuadPart > 8 * 1024 * 1024) {
          r.error = "bad encoded size";
          break;
        }
        LARGE_INTEGER zero = {};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        r.data.resize(static_cast<size_t>(st.cbSize.QuadPart));
        ULONG got = 0;
        if (FAILED(stream->Read(r.data.data(), static_cast<ULONG>(r.data.size()), &got)) || got != r.data.size()) {
          r.error = "read encoded data failed";
          r.data.clear();
          break;
        }
        r.content_type = "image/jpeg";
        r.ok = true;
      } while (false);
      if (hbmp != nullptr) {
        DeleteObject(hbmp);
      }
      if (SUCCEEDED(init)) {
        CoUninitialize();
      }
      return r;
    }

    thumb_result_t shell_thumbnail(const fs::path &path) {
      if (!platf::is_running_as_system()) {
        // 已經是使用者身分（例如直接執行 exe 而不是服務）
        return shell_thumbnail_as_current_thread(path);
      }
      thumb_result_t r;
      HANDLE token = platf::retrieve_users_token(false);
      if (token == nullptr) {
        r.error = "no signed-in user to generate thumbnails as";
        return r;
      }
      const auto ec = platf::impersonate_current_user(token, [&]() {
        r = shell_thumbnail_as_current_thread(path);
      });
      CloseHandle(token);
      if (ec) {
        r = {};
        r.error = "could not impersonate the signed-in user";
      }
      return r;
    }

    // Windows 的 Shell 縮圖 API 只能吃路徑。路徑由已驗證的 handle 查出，呼叫期間 file 的 handle（含整條上層目錄）
    // 都以不含 FILE_SHARE_DELETE 的方式開著，讓這個檔與上層資料夾不能被改名、刪除或換成連結。
    thumb_result_t shell_thumbnail_file(file_t &file) {
      external_source_t src;
      std::string err;
      if (!make_external_source(file, &src, &err)) {
        thumb_result_t r;
        r.error = err;
        return r;
      }
      return shell_thumbnail(src.native);
    }
#elif defined(__linux__)
    // 只讀一般檔、不跟隨符號連結（O_NOFOLLOW）；快取與縮圖工具輸出都用這個，不在檢查後再拿路徑重開。
    bool read_regular_nofollow(const fs::path &p, std::string *out) {
      const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
      if (fd < 0) {
        return false;
      }
      struct stat st {};
      if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
      }
      std::string data;
      char buf[65536];
      for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          ::close(fd);
          return false;
        }
        if (n == 0) {
          break;
        }
        data.append(buf, static_cast<std::size_t>(n));
      }
      ::close(fd);
      if (data.empty()) {
        return false;
      }
      *out = std::move(data);
      return true;
    }

    // freedesktop 縮圖規格：~/.cache/thumbnails/<大小>/<md5("file://" + 百分比編碼的絕對路徑)>.png
    // 影片的時間用開檔時 handle 拿到的 mtime（file.mtime），不再用路徑去 stat 原檔。
    bool freedesktop_thumbnail(const fs::path &path, std::int64_t mtime, thumb_result_t *r) {
      // 編碼方式同 GLib 的 g_filename_to_uri（縮圖程式用它算 MD5）：unreserved、'/'、子分隔符號與 ':' '@' 不編碼
      std::string uri = "file://";
      static const std::string keep = "-_.~/!$&'()*+,;=:@";
      for (const unsigned char c : path.string()) {
        if (std::isalnum(c) || keep.find(static_cast<char>(c)) != std::string::npos) {
          uri += static_cast<char>(c);
        }
        else {
          char buf[4];
          snprintf(buf, sizeof(buf), "%%%02X", c);
          uri += buf;
        }
      }
      unsigned char md[EVP_MAX_MD_SIZE];
      unsigned int mdlen = 0;
      if (EVP_Digest(uri.data(), uri.size(), md, &mdlen, EVP_md5(), nullptr) != 1) {
        return false;
      }
      std::string hex;
      for (unsigned int i = 0; i < mdlen; i++) {
        char buf[3];
        snprintf(buf, sizeof(buf), "%02x", md[i]);
        hex += buf;
      }
      fs::path base;
      if (const char *x = std::getenv("XDG_CACHE_HOME"); x != nullptr && *x != '\0') {
        base = x;
      }
      else if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        base = fs::path(home) / ".cache";
      }
      else {
        return false;
      }
      for (const char *dir : {"large", "normal", "x-large", "xx-large"}) {
        const fs::path png = base / "thumbnails" / dir / (hex + ".png");
        // 規格要比對 PNG 裡的 Thumb::MTime；這裡用檔案時間近似：影片比縮圖新＝過期，不用
        std::error_code ec2;
        const auto png_mtime = fs::last_write_time(png, ec2);
        if (ec2) {
          continue;
        }
        if (mtime > 0) {
          const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(png_mtime);
          const auto png_sec = std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
          if (mtime > png_sec) {
            continue;
          }
        }
        if (read_regular_nofollow(png, &r->data)) {
          r->content_type = "image/png";
          r->ok = true;
          return true;
        }
      }
      return false;
    }

    struct temp_dir_t {
      fs::path path;
      ~temp_dir_t() {
        if (!path.empty()) {
          std::error_code ec;
          fs::remove_all(path, ec);
        }
      }
    };

    // ffmpegthumbnailer 沒有協定／格式白名單選項，只能先從 handle 看檔頭：只放行已知的單一檔案容器，
    // 播放清單（HLS／concat 等）與看不懂的內容一律不給它，交給下面帶白名單的 ffmpeg。
    bool thumbnailer_input_safe(file_t &file) {
      std::array<unsigned char, 1024> hdr {};
      std::size_t got = 0;
      if (!media_share::read_file(file, 0, reinterpret_cast<char *>(hdr.data()), hdr.size(), &got)) {
        return false;
      }
      auto starts = [&](const void *sig, std::size_t n, std::size_t off) {
        return off + n <= got && std::memcmp(hdr.data() + off, sig, n) == 0;
      };
      static const unsigned char ebml[] = {0x1A, 0x45, 0xDF, 0xA3};
      static const unsigned char ps[] = {0x00, 0x00, 0x01, 0xBA};
      static const unsigned char asf[] = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
      if (starts(ebml, sizeof(ebml), 0) && got >= 12) {
        return true;  // Matroska／WebM
      }
      if (starts("ftyp", 4, 4) && got >= 12) {
        return true;  // MP4／MOV（libav 的 mov 外部參照 enable_drefs 預設關閉）
      }
      if (starts("RIFF", 4, 0) && starts("AVI ", 4, 8) && got >= 12) {
        return true;
      }
      if (starts("FLV", 3, 0) && got >= 3) {
        return true;
      }
      if (starts(ps, sizeof(ps), 0)) {
        return true;
      }
      if (starts(asf, sizeof(asf), 0)) {
        return true;
      }
      if (starts("OggS", 4, 0)) {
        return true;
      }
      if (got >= 1 && hdr[0] == 0x47) {
        const bool sync188 = got < 188 || hdr[188] == 0x47;
        const bool sync376 = got < 376 || hdr[376] == 0x47;
        if (sync188 && sync376) {
          return true;  // MPEG-TS
        }
      }
      return false;
    }

    // 跑縮圖工具：不需要 stdout／stderr（全丟 /dev/null），只留下這次要繼承的輸入 fd（映到 3），其他 fd 全關。
    bool run_tool(const fs::path &tool, const std::vector<std::string> &args, const fs::path &out,
                  std::chrono::steady_clock::time_point deadline, thumb_result_t *r, int inherit_fd) {
      if (std::chrono::steady_clock::now() >= deadline) {
        r->error = "out of time";
        return false;
      }
      std::error_code ec;
      fs::remove(out, ec);
      std::vector<std::string> argv_s;
      argv_s.push_back(tool.string());
      argv_s.insert(argv_s.end(), args.begin(), args.end());
      std::vector<char *> argv;
      argv.reserve(argv_s.size() + 1);
      for (auto &a : argv_s) {
        argv.push_back(a.data());
      }
      argv.push_back(nullptr);
      const pid_t pid = ::fork();
      if (pid < 0) {
        r->error = "cannot start thumbnail tool";
        return false;
      }
      if (pid == 0) {
        // 子行程：fork 之後只用 async-signal-safe 的呼叫
        ::setpgid(0, 0);
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        const int nul = ::open("/dev/null", O_RDWR);
        if (nul >= 0) {
          ::dup2(nul, 0);
          ::dup2(nul, 1);
          ::dup2(nul, 2);
          if (nul > 2) {
            ::close(nul);
          }
        }
        if (inherit_fd >= 0) {
          if (inherit_fd != 3) {
            if (::dup2(inherit_fd, 3) < 0) {
              ::_exit(127);
            }
          } else {
            const int flags = ::fcntl(3, F_GETFD);
            if (flags < 0 || ::fcntl(3, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
              ::_exit(127);
            }
          }
          if (::syscall(SYS_close_range, 4u, ~0u, 0u) != 0) {
            for (int fd = 4; fd < 65536; ++fd) {
              ::close(fd);
            }
          }
        } else if (::syscall(SYS_close_range, 3u, ~0u, 0u) != 0) {
          for (int fd = 3; fd < 65536; ++fd) {
            ::close(fd);
          }
        }
        ::setpriority(PRIO_PROCESS, 0, 10);
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        for (int s : {SIGPIPE, SIGCHLD, SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
          ::sigaction(s, &dfl, nullptr);
        }
        sigset_t none;
        ::sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        ::execv(tool.c_str(), argv.data());
        ::_exit(127);
      }
      bool exited = false;
      int status = 0;
      for (;;) {
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
          exited = true;
          break;
        }
        if (w < 0 && errno != EINTR) {
          exited = true;  // ECHILD：已經被別的 waitpid 收走，下面照輸出檔判斷
          break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          break;
        }
        std::this_thread::sleep_for(20ms);
      }
      if (!exited) {
        ::kill(-pid, SIGKILL);
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        r->error = tool.filename().string() + " timed out";
        return false;
      }
      // §REVIEW-1215 R004：輸出只信一般檔（O_NOFOLLOW＋S_ISREG，排除符號連結／目錄）
      bool ok = false;
      if (read_regular_nofollow(out, &r->data)) {
        ok = true;
      } else if (r->error.empty()) {
        r->error = "thumbnail tool produced no regular file";
      }
      fs::remove(out, ec);
      if (ok) {
        r->content_type = "image/jpeg";
        r->ok = true;
      }
      return ok;
    }

    thumb_result_t linux_thumbnail(file_t &file) {
      namespace bp = boost::process::v1;
      thumb_result_t r;
      if (freedesktop_thumbnail(file.path, file.mtime, &r)) {
        return r;
      }
      const auto deadline = std::chrono::steady_clock::now() + k_thumb_timeout;
      // §REVIEW-1215 R004：原本把可預測檔名直接放在共用 /tmp 再刪掉重開，別人可先放同名符號連結讓 server 權限覆寫目標。
      // 改用 mkdtemp 建 0700 私有目錄，輸出放裡面；temp_dir_t 在成功、失敗、逾時都會清掉整個目錄。
      std::error_code tmp_ec;
      const auto tmp_base = fs::temp_directory_path(tmp_ec);
      if (tmp_ec) {
        r.error = "no temporary directory: " + tmp_ec.message();
        return r;
      }
      std::string tmpl = (tmp_base / "viple-thumb-XXXXXX").string();
      std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
      tmpl_buf.push_back('\0');
      const char *made = ::mkdtemp(tmpl_buf.data());
      if (made == nullptr) {
        r.error = "cannot create private temporary directory";
        return r;
      }
      temp_dir_t tmp_dir {fs::path(made)};
      const fs::path out = tmp_dir.path / "thumb.jpg";
      const std::string w = std::to_string(k_thumb_width);
      if (const auto t = bp::search_path("ffmpegthumbnailer"); !t.empty() && thumbnailer_input_safe(file)) {
        external_source_t src;
        std::string serr;
        if (!make_external_source(file, &src, &serr)) {
          r.error = serr;
          return r;
        }
        if (run_tool(t.string(), {"-i", src.input, "-o", out.string(), "-c", "jpeg", "-s", w, "-q", "7"}, out, deadline, &r, src.fd)) {
          return r;
        }
      }
      if (const auto t = bp::search_path("ffmpeg"); !t.empty()) {
        // 先跳到第 15 秒（片頭常是黑畫面），片子太短抓不到再從頭
        for (const char *ss : {"15", "0"}) {
          external_source_t src;
          std::string serr;
          if (!make_external_source(file, &src, &serr)) {
            if (r.error.empty()) {
              r.error = serr;
            }
            break;
          }
          // 只允許 file 協定與不引用其他檔的格式；輸入是已驗證的 fd（Linux /proc/self/fd/3），不是原檔路徑
          const std::vector<std::string> args {"-v", "error", "-y", "-protocol_whitelist", "file", "-format_whitelist",
              ::media_xcode::logic::k_format_whitelist, "-ss", ss, "-i", src.input, "-frames:v", "1",
              "-vf", "scale=" + w + ":-2", "-q:v", "5", out.string()};
          if (run_tool(t.string(), args, out, deadline, &r, src.fd)) {
            return r;
          }
        }
      }
      if (r.error.empty()) {
        r.error = "no thumbnail cache entry and neither ffmpegthumbnailer nor ffmpeg is installed";
      }
      return r;
    }
#endif
  }  // namespace

  bool thumbnail(file_t file, std::string *data, std::string *content_type, std::string *error) {
#if defined(_WIN32) || defined(__linux__)
    // 快取只省轉檔：這之前 nvhttp 已經做過分享根、路徑與 handle 檢查。key 用檔案身分、大小、修改時間。
    thumb_cache::key_t cache_key;
    bool cache_key_ok = false;
    try {
      cache_key_ok = make_cache_key(file, &cache_key);
    } catch (...) {
      cache_key_ok = false;
    }
    if (cache_key_ok) {
      try {
        const auto quick = thumbnail_cache().lookup(cache_key, monotonic_ms());
        if (quick.kind == thumb_cache::kind_e::hit && quick.value) {
          *data = quick.value->data;
          *content_type = quick.value->content_type;
          return true;
        }
        if (quick.kind == thumb_cache::kind_e::failed) {
          *error = quick.error;
          return false;
        }
      } catch (...) {
        // 快取出錯就當沒有快取，照原本流程做
      }
    }
    // 一次只做一張：頭盔一頁可能一口氣要幾十張，不要同時開幾十個解碼。鎖由工作執行緒自己拿，呼叫端逾時離開之後，
    // 那條執行緒還在做的期間下一張照樣排隊（不會疊起好幾個 ffmpeg）；排隊的數量有上限（處理程式卡死時不會一直累積執行緒）
    // §REVIEW-1103：Windows 的 Shell 縮圖 API 可能永遠不返回，卡住的執行緒會一直拿著鎖、
    // pending 累積到上限後所有縮圖都失敗到重啟服務。改成「一代」一把鎖＋一個計數：某一張做超過
    // k_stuck_after 就放棄這一代（卡住的與排在它後面的執行緒自生自滅），換新一代繼續服務；
    // 放棄的代數有上限，避免一直卡的檔案讓執行緒無限累積。
    struct gen_t {
      std::mutex serial;
      std::atomic<int> pending {0};
      std::atomic<std::int64_t> busy_since_ms {0};  // 0＝沒有正在做的
    };
    constexpr auto k_stuck_after = 3 * k_wait_timeout;
    constexpr int k_max_abandoned = 3;
    static std::mutex gen_mtx;
    static std::shared_ptr<gen_t> current = std::make_shared<gen_t>();
    static int abandoned = 0;
    const auto now_ms = []() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::shared_ptr<gen_t> gen;
    {
      std::lock_guard<std::mutex> lk(gen_mtx);
      const auto since = current->busy_since_ms.load();
      if (since != 0 && now_ms() - since > std::chrono::duration_cast<std::chrono::milliseconds>(k_stuck_after).count() && abandoned < k_max_abandoned) {
        ++abandoned;
        BOOST_LOG(warning) << "[VIPLE-THUMB] thumbnail worker stuck, abandoning it (" << abandoned << '/' << k_max_abandoned << ')';
        current = std::make_shared<gen_t>();
      }
      gen = current;
    }
    if (gen->pending.fetch_add(1) >= k_max_pending) {
      gen->pending.fetch_sub(1);
      *error = "too many thumbnail requests in progress";
      return false;
    }
    std::shared_ptr<thumb_cache::flight_t> flight;
    if (cache_key_ok) {
      try {
        const auto cached = thumbnail_cache().acquire(cache_key, monotonic_ms());
        if (cached.kind == thumb_cache::kind_e::hit && cached.value) {
          gen->pending.fetch_sub(1);
          *data = cached.value->data;
          *content_type = cached.value->content_type;
          return true;
        }
        if (cached.kind == thumb_cache::kind_e::failed) {
          gen->pending.fetch_sub(1);
          *error = cached.error;
          return false;
        }
        if (cached.kind == thumb_cache::kind_e::join && cached.flight) {
          // 同一個檔已經有人在轉：等同一張 flight，不另外排隊轉一次
          const auto waited = thumbnail_cache().wait(cached.flight, std::chrono::duration_cast<std::chrono::milliseconds>(k_wait_timeout).count());
          gen->pending.fetch_sub(1);
          if (!waited.completed) {
            *error = "timed out";
            return false;
          }
          if (!waited.result.ok || !waited.result.value) {
            *error = waited.result.error.empty() ? "thumbnail failed" : waited.result.error;
            return false;
          }
          *data = waited.result.value->data;
          *content_type = waited.result.value->content_type;
          return true;
        }
        if (cached.kind == thumb_cache::kind_e::leader) {
          flight = std::move(cached.flight);
        }
      } catch (...) {
        flight.reset();
      }
    }
    std::shared_ptr<std::promise<thumb_result_t>> prom;
    std::future<thumb_result_t> fut;
    std::thread worker;
    try {
      prom = std::make_shared<std::promise<thumb_result_t>>();
      fut = prom->get_future();
      // 在自己的執行緒做（Windows 要 STA；卡住時這條請求照樣在期限內回應，那條執行緒自己收尾）
      worker = std::thread([prom, file = std::move(file), gen, now_ms, cache_key, flight]() mutable {
        thumb_result_t r;
        {
          std::lock_guard<std::mutex> lk(gen->serial);
          gen->busy_since_ms.store(now_ms());
          if (flight) {
            flight->started_ms.store(now_ms());
          }
          // §REVIEW-1207：這是 detach 的執行緒，例外跑出去會 std::terminate 整個 server
          // （temp_directory_path、Windows 上 path.string() 轉碼、search_path 都會丟）。一張縮圖失敗就只回錯誤。
          try {
  #ifdef _WIN32
            r = shell_thumbnail_file(file);
  #else
            r = linux_thumbnail(file);
  #endif
          } catch (const std::exception &e) {
            r = thumb_result_t {};
            r.error = std::string("thumbnail failed: ") + utf_utils::acp_to_utf8(e.what());
          } catch (...) {
            r = thumb_result_t {};
            r.error = "thumbnail failed";
          }
          gen->busy_since_ms.store(0);
        }
        if (flight) {
          // 快取寫入失敗（例如記憶體不足）不能讓 detach 的 worker 例外逃出去；結果照樣交給呼叫端
          try {
            thumb_cache::result_t cr;
            cr.ok = r.ok;
            if (r.ok) {
              auto value = std::make_shared<thumb_cache::value_t>();
              value->data = r.data;
              value->content_type = r.content_type;
              cr.value = std::move(value);
            } else {
              cr.error = r.error;
            }
            thumbnail_cache().finish(cache_key, flight, std::move(cr), wall_seconds(), monotonic_ms());
          } catch (...) {
          }
        }
        gen->pending.fetch_sub(1);
        prom->set_value(std::move(r));
      });
    } catch (const std::exception &e) {
      // §REVIEW-1215 R004：make_shared／thread 建立失敗（bad_alloc、system_error）原本會逃出 detach 的請求執行緒
      // 讓 server terminate，且 pending 名額沒有歸還。這裡收回名額並回錯誤。
      gen->pending.fetch_sub(1);
      const std::string msg = std::string("thumbnail worker failed: ") + utf_utils::acp_to_utf8(e.what());
      if (flight) {
        try {
          thumb_cache::result_t cr;
          cr.error = msg;
          thumbnail_cache().finish(cache_key, flight, std::move(cr), wall_seconds(), monotonic_ms(), false);
        } catch (...) {
        }
      }
      *error = msg;
      return false;
    } catch (...) {
      gen->pending.fetch_sub(1);
      if (flight) {
        try {
          thumb_cache::result_t cr;
          cr.error = "thumbnail worker failed";
          thumbnail_cache().finish(cache_key, flight, std::move(cr), wall_seconds(), monotonic_ms(), false);
        } catch (...) {
        }
      }
      *error = "thumbnail worker failed";
      return false;
    }
    worker.detach();
    if (fut.wait_for(k_wait_timeout) != std::future_status::ready) {
      *error = "timed out";
      return false;
    }
    thumb_result_t r = fut.get();
    if (!r.ok) {
      *error = r.error;
      return false;
    }
    *data = std::move(r.data);
    *content_type = std::move(r.content_type);
    return true;
#else
    (void) file;
    (void) data;
    (void) content_type;
    *error = "thumbnails are not supported on this platform";
    return false;
#endif
  }

}  // namespace media_share
