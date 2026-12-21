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
 */
#include "media_share.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "logging.h"
#include "src/utf_utils.h"

#ifdef _WIN32
  #include "src/platform/windows/misc.h"

  #include <windows.h>
  #include <shlwapi.h>
  #include <shobjidl.h>
  #include <wincodec.h>
#elif defined(__linux__)
  #include <cstdlib>
  #include <sys/stat.h>
  #include <unistd.h>

  #include <boost/process/v1.hpp>
  #include <boost/process/v1/args.hpp>
  #include <boost/process/v1/child.hpp>
  #include <boost/process/v1/io.hpp>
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
#elif defined(__linux__)
    bool read_file(const fs::path &p, std::string *out) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return false;
      }
      out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
      return !out->empty();
    }

    // freedesktop 縮圖規格：~/.cache/thumbnails/<大小>/<md5("file://" + 百分比編碼的絕對路徑)>.png
    bool freedesktop_thumbnail(const fs::path &path, thumb_result_t *r) {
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
      std::error_code ec;
      const auto video_mtime = fs::last_write_time(path, ec);
      for (const char *dir : {"large", "normal", "x-large", "xx-large"}) {
        const fs::path png = base / "thumbnails" / dir / (hex + ".png");
        // 規格要比對 PNG 裡的 Thumb::MTime；這裡用檔案時間近似：影片比縮圖新＝過期，不用
        std::error_code ec2;
        const auto png_mtime = fs::last_write_time(png, ec2);
        if (ec2 || (!ec && video_mtime > png_mtime)) {
          continue;
        }
        if (read_file(png, &r->data)) {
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

    bool run_tool(const fs::path &tool, const std::vector<std::string> &args, const fs::path &out,
                  std::chrono::steady_clock::time_point deadline, thumb_result_t *r) {
      namespace bp = boost::process::v1;
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0) {
        r->error = "out of time";
        return false;
      }
      std::error_code ec;
      fs::remove(out, ec);
      try {
        bp::child c(tool.string(), bp::args(args), bp::std_out > bp::null, bp::std_err > bp::null, bp::std_in < bp::null);
        if (!c.wait_for(left)) {
          c.terminate();
          r->error = tool.filename().string() + " timed out";
          return false;
        }
      } catch (const std::exception &e) {
        r->error = e.what();
        return false;
      }
      // §REVIEW-1215 R004：輸出只信一般檔（lstat 不跟隨連結，S_ISREG 排除符號連結／目錄）
      struct stat st {};
      const bool regular = ::lstat(out.c_str(), &st) == 0 && S_ISREG(st.st_mode);
      bool ok = false;
      if (regular) {
        ok = read_file(out, &r->data);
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

    thumb_result_t linux_thumbnail(const fs::path &path) {
      namespace bp = boost::process::v1;
      thumb_result_t r;
      if (freedesktop_thumbnail(path, &r)) {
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
      if (const auto t = bp::search_path("ffmpegthumbnailer"); !t.empty()) {
        if (run_tool(t.string(), {"-i", path.string(), "-o", out.string(), "-c", "jpeg", "-s", w, "-q", "7"}, out, deadline, &r)) {
          return r;
        }
      }
      if (const auto t = bp::search_path("ffmpeg"); !t.empty()) {
        // 先跳到第 15 秒（片頭常是黑畫面），片子太短抓不到再從頭
        for (const char *ss : {"15", "0"}) {
          if (run_tool(t.string(), {"-v", "error", "-y", "-ss", ss, "-i", path.string(), "-frames:v", "1", "-vf", "scale=" + w + ":-2", "-q:v", "5", out.string()}, out, deadline, &r)) {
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

  bool thumbnail(const fs::path &path, std::string *data, std::string *content_type, std::string *error) {
#if defined(_WIN32) || defined(__linux__)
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
    std::shared_ptr<std::promise<thumb_result_t>> prom;
    std::future<thumb_result_t> fut;
    std::thread worker;
    try {
      prom = std::make_shared<std::promise<thumb_result_t>>();
      fut = prom->get_future();
      // 在自己的執行緒做（Windows 要 STA；卡住時這條請求照樣在期限內回應，那條執行緒自己收尾）
      worker = std::thread([prom, path, gen, now_ms]() {
        thumb_result_t r;
        {
          std::lock_guard<std::mutex> lk(gen->serial);
          gen->busy_since_ms.store(now_ms());
          // §REVIEW-1207：這是 detach 的執行緒，例外跑出去會 std::terminate 整個 server
          // （temp_directory_path、Windows 上 path.string() 轉碼、search_path 都會丟）。一張縮圖失敗就只回錯誤。
          try {
  #ifdef _WIN32
            r = shell_thumbnail(path);
  #else
            r = linux_thumbnail(path);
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
        gen->pending.fetch_sub(1);
        prom->set_value(std::move(r));
      });
    } catch (const std::exception &e) {
      // §REVIEW-1215 R004：make_shared／thread 建立失敗（bad_alloc、system_error）原本會逃出 detach 的請求執行緒
      // 讓 server terminate，且 pending 名額沒有歸還。這裡收回名額並回錯誤。
      gen->pending.fetch_sub(1);
      *error = std::string("thumbnail worker failed: ") + utf_utils::acp_to_utf8(e.what());
      return false;
    } catch (...) {
      gen->pending.fetch_sub(1);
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
    (void) path;
    (void) data;
    (void) content_type;
    *error = "thumbnails are not supported on this platform";
    return false;
#endif
  }

}  // namespace media_share
