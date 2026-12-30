/**
 * @file src/platform/windows/vr_win_runtime.cpp
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME）的系統操作：隨附檔、SteamVR、遊戲行程、CUDA 暖機猜測（說明在 vr_win_runtime.h）。
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <fstream>
#include <map>
#include <mutex>
#include <system_error>

// platform includes
#include <winsock2.h>  // 要在 windows.h 之前（後面的 Boost 標頭可能帶 Asio）
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <tlhelp32.h>

// local includes
#include "src/logging.h"
#include "src/utf_utils.h"
#include "src/platform/common.h"  // appdata()
#include "src/platform/linux/nvenc_cuda.h"
#include "src/platform/linux/vr_gpu_probe.h"  // §VR-WIN-DUAL：probe_dual_gpu（Windows 實作在 vr_win_gpu_probe.cpp）
#include "src/platform/windows/misc.h"  // getFileVersionInfo
#include "src/platform/windows/steam_scanner.h"
#include "src/platform/windows/vr_win_runtime.h"
#include "src/platform/windows/vr_win_user.h"
#include "src/self_update.h"  // sha256_file
#include "src/self_update_policy.h"  // is_vr_old_backup_name
#include "src/stream_read.h"
#include "src/vr/steam_appinfo.h"
#include "src/vr/vr_orchestrator.h"
#include "src/vr/vr_platform.h"

namespace fs = std::filesystem;
namespace wr = ::vr::win_runtime;

namespace platf::win_vr {

  namespace {
    bool is_file(const fs::path &p) {
      std::error_code ec;
      return fs::is_regular_file(p, ec);
    }

    struct handle_t {
      HANDLE h = nullptr;

      explicit handle_t(HANDLE v):
          h(v == INVALID_HANDLE_VALUE ? nullptr : v) {
      }

      ~handle_t() {
        if (h) {
          CloseHandle(h);
        }
      }

      handle_t(const handle_t &) = delete;
      handle_t &operator=(const handle_t &) = delete;
    };

    std::wstring image_of(HANDLE process) {
      std::wstring buf(1024, L'\0');
      DWORD n = static_cast<DWORD>(buf.size());
      if (!QueryFullProcessImageNameW(process, 0, buf.data(), &n)) {
        return {};
      }
      buf.resize(n);
      return buf;
    }
  }  // namespace

  fs::path server_exe_dir() {
    return ::vr::platform::win_user::server_install_dir();
  }

  fs::path find_vr_ptx() {
    return wr::find_ptx(server_exe_dir(), is_file);
  }

  wr::assets_result_t find_runtime_assets(bool need_dxvk, bool want_layer, bool need_opencomposite) {
    return wr::find_assets(server_exe_dir(), need_dxvk, want_layer, need_opencomposite, is_file);
  }

  namespace {
    struct pkg_file_stamp_t {
      std::string rel;
      std::uintmax_t size = 0;
      fs::file_time_type mtime {};

      bool operator==(const pkg_file_stamp_t &o) const = default;
    };

    struct pkg_cache_t {
      bool initialized = false;
      fs::path exe_dir;
      std::vector<pkg_file_stamp_t> stamps;
      wr::pkg_check_result_t result;
    };

    std::mutex g_pkg_cache_mtx;
    pkg_cache_t g_pkg_cache;

    std::vector<pkg_file_stamp_t> snapshot_vr_dir(const fs::path &vr_dir) {
      std::vector<pkg_file_stamp_t> out;
      std::error_code ec;
      if (!fs::is_directory(vr_dir, ec)) {
        return out;
      }
      for (fs::recursive_directory_iterator it(vr_dir, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
        if (ec) {
          continue;
        }
        if (!it->is_regular_file(ec)) {
          continue;
        }
        // 忽略自我更新就地替換 vr\ 時留下的 *.old-* 備份檔，避免殘留或清除時無謂觸發快取重驗
        if (self_update_policy::is_vr_old_backup_name(path_u8(it->path().filename()))) {
          continue;
        }
        std::error_code ec_rel, ec_sz, ec_tm;
        const fs::path rel = fs::relative(it->path(), vr_dir, ec_rel);
        const auto sz = it->file_size(ec_sz);
        const auto tm = it->last_write_time(ec_tm);
        out.push_back({
          ec_rel ? path_u8(it->path()) : path_u8(rel),
          ec_sz ? 0 : sz,
          ec_tm ? fs::file_time_type {} : tm,
        });
      }
      std::sort(out.begin(), out.end(), [](const pkg_file_stamp_t &a, const pkg_file_stamp_t &b) {
        return a.rel < b.rel;
      });
      return out;
    }

    std::optional<std::string> read_text_file(const fs::path &p) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::string buf = stream_read::rest(in);
      if (in.bad()) {
        return std::nullopt;
      }
      return buf;
    }
  }  // namespace

  wr::pkg_check_result_t verify_vr_package_cached() {
    const fs::path exe_dir = server_exe_dir();
    const fs::path vr_dir = exe_dir / wr::kAssetDir;
    std::vector<pkg_file_stamp_t> stamps = snapshot_vr_dir(vr_dir);
    {
      std::lock_guard lk(g_pkg_cache_mtx);
      if (g_pkg_cache.initialized && g_pkg_cache.exe_dir == exe_dir && g_pkg_cache.stamps == stamps) {
        return g_pkg_cache.result;
      }
    }

    const wr::pkg_check_result_t res = wr::verify_vr_package(exe_dir, PROJECT_VERSION, read_text_file, self_update::sha256_file);

    std::string fv_rt, fv_layer;
    if (!exe_dir.empty()) {
      platf::getFileVersionInfo(vr_dir / wr::kRuntimeDll, fv_rt);
      platf::getFileVersionInfo(vr_dir / wr::kLayerDll, fv_layer);
    }

    if (!res.ok) {
      BOOST_LOG(warning) << "[VIPLE-VR-PKG] version=" << (res.version_text.empty() ? std::string("missing") : res.version_text)
                         << " files=0 refused=" << res.why
                         << " viple_openxr=" << (fv_rt.empty() ? std::string("none") : fv_rt)
                         << " VkLayer_viple_dualgpu=" << (fv_layer.empty() ? std::string("none") : fv_layer);
    } else {
      for (const std::string &d : res.differs) {
        BOOST_LOG(warning) << "[VIPLE-VR-PKG] file differs from package: " << d;
      }
      std::string status;
      if (res.incomplete) {
        status = "incomplete";
      }
      if (!res.differs.empty()) {
        if (!status.empty()) {
          status += ",";
        }
        status += "differs:";
        for (size_t i = 0; i < res.differs.size(); ++i) {
          if (i > 0) {
            status += ",";
          }
          status += res.differs[i];
        }
      }
      if (status.empty()) {
        status = "ok";
      }
      BOOST_LOG(info) << "[VIPLE-VR-PKG] version=" << res.version_text
                      << " files=" << res.file_count
                      << " " << status
                      << " viple_openxr=" << (fv_rt.empty() ? std::string("none") : fv_rt)
                      << " VkLayer_viple_dualgpu=" << (fv_layer.empty() ? std::string("none") : fv_layer);
    }

    {
      std::lock_guard lk(g_pkg_cache_mtx);
      g_pkg_cache.initialized = true;
      g_pkg_cache.exe_dir = exe_dir;
      g_pkg_cache.stamps = std::move(stamps);
      g_pkg_cache.result = res;
    }
    return res;
  }

  bool steamvr_running() {
    return ::vr::platform::vrserver_pid() != 0;
  }

  namespace {
    /// 兩個檔案內容完全一樣（呼叫端決定身分）；任一個讀不到回 false
    bool same_content(const fs::path &a, const fs::path &b) {
      std::error_code ec1, ec2;
      const auto sa = fs::file_size(a, ec1);
      const auto sb = fs::file_size(b, ec2);
      if (ec1 || ec2 || sa != sb) {
        return false;
      }
      std::ifstream fa(a, std::ios::binary);
      std::ifstream fb(b, std::ios::binary);
      if (!fa || !fb) {
        return false;
      }
      std::vector<char> ba(64 * 1024), bb(64 * 1024);
      while (fa && fb) {
        fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
        fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
        if (fa.gcount() != fb.gcount() || std::memcmp(ba.data(), bb.data(), static_cast<size_t>(fa.gcount())) != 0) {
          return false;
        }
      }
      return fa.eof() && fb.eof();
    }
  }  // namespace

  fs::path stage_opencomposite_for_user(const fs::path &src_dir, std::string *why) {
    auto set_why = [&](const std::string &s) {
      if (why) {
        *why = s;
      }
    };
    const auto lad = ::vr::platform::win_user::local_appdata();
    if (!lad || lad->empty()) {
      set_why("console user's LOCALAPPDATA not available");
      return {};
    }
    const fs::path dst_dir = *lad / L"VipleStream" / wr::kAssetDir / wr::kOpenCompositeDir;
    const fs::path src = src_dir / L"bin" / L"vrclient_x64.dll";
    const fs::path dst = dst_dir / L"bin" / L"vrclient_x64.dll";
    bool ok = false;
    std::string err;
    // 以使用者身分建目錄與複製：寫進去的只會是使用者自己本來就能寫的地方
    const bool ran = ::vr::platform::win_user::run_as_console_user([&]() {
      std::error_code ec;
      fs::create_directories(dst.parent_path(), ec);
      if (ec) {
        err = "create " + path_u8(dst.parent_path()) + ": " + utf_utils::errmsg(ec);
        return;
      }
      if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
        ok = true;
        return;
      }
      const DWORD e = GetLastError();
      // 另一個 OpenComposite 遊戲還載著上次的副本（檔案被鎖住）：內容一樣就沿用
      if (same_content(src, dst)) {
        ok = true;
        return;
      }
      err = "copy to " + path_u8(dst) + " failed: error " + std::to_string(e);
    });
    if (!ran) {
      set_why("cannot act as the console user");
      return {};
    }
    if (!ok) {
      set_why(err);
      return {};
    }
    return dst_dir;
  }

  namespace {
    struct probe_cache_entry_t {
      std::chrono::steady_clock::time_point at {};
      fs::path install_dir;
      wr::resolved_game_t resolved;
    };

    std::mutex g_probe_cache_mtx;
    std::map<uint32_t, probe_cache_entry_t> g_probe_cache;
    constexpr auto kProbeCacheTtl = std::chrono::seconds(30);

    fs::path cached_steam_install_dir(uint32_t steam_appid) {
      if (steam_appid == 0) {
        return {};
      }
      const auto scan = ::viple::steam::scan_cached();
      if (!scan) {
        return {};
      }
      const std::string id = std::to_string(steam_appid);
      for (const auto &app : scan->apps) {
        if (app.app_id == id && !app.install_dir.empty()) {
          return path_from_u8(app.install_dir);
        }
      }
      return {};
    }

    ::vr::win_game_probe::probe_opts_t appinfo_probe_opts(uint32_t steam_appid) {
      ::vr::win_game_probe::probe_opts_t opts;
      if (steam_appid == 0) {
        return opts;
      }
      const auto scan = ::viple::steam::scan_cached();
      if (!scan || scan->steam_root.empty()) {
        return opts;
      }
      const fs::path appcache = path_from_u8(scan->steam_root) / L"appcache";
      if (!::vr::platform::win_user::local_drive_path(appcache.wstring())) {
        return opts;
      }
      auto parse_file = [&](const fs::path &p) {
        std::string bytes;
        if (::vr::platform::win_user::read_console_user_file(p, ::vr::steam_appinfo::kMaxAppinfoBytes, bytes) !=
            ::vr::platform::win_user::read_e::ok) {
          return ::vr::steam_appinfo::parse_result_t {};
        }
        return ::vr::steam_appinfo::parse_app_launches(bytes, steam_appid);
      };
      // 舊版用戶端：單一 appinfo.vdf；§APPINFO-V30（2026-12 起）：appinfo/appinfo_00.vdf～appinfo_ff.vdf，逐片找到為止
      auto parsed = parse_file(appcache / L"appinfo.vdf");
      int shards_read = 0;
      if (!parsed.found) {
        for (unsigned i = 0; i < ::vr::steam_appinfo::kV30ShardCount && !parsed.found; ++i) {
          wchar_t name[32];
          swprintf(name, std::size(name), L"appinfo_%02x.vdf", i);
          auto r = parse_file(appcache / L"appinfo" / name);
          shards_read++;
          if (r.found) {
            parsed = std::move(r);
          }
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] appinfo appid=" << steam_appid << " found=" << (parsed.found ? 1 : 0)
                      << " launches=" << parsed.launches.size() << " v30_shards_read=" << shards_read;
      if (!parsed.ok || parsed.launches.empty()) {
        return opts;
      }
      const auto sel = ::vr::steam_appinfo::select_vr_launch(parsed.launches);
      if (!sel.executable.empty()) {
        opts.preferred_exe = sel.executable;
        opts.openxr_hint = sel.openxr;
      }
      return opts;
    }
  }  // namespace

  wr::resolved_game_t resolve_game(uint32_t steam_appid, const fs::path &install_dir, bool allow_auto) {
    if (wr::find_game(steam_appid) != nullptr) {
      return wr::resolve_game(steam_appid, {}, false, nullptr);
    }
    if (!allow_auto || steam_appid == 0) {
      return {};
    }
    const fs::path dir = install_dir.empty() ? cached_steam_install_dir(steam_appid) : install_dir;
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard lk(g_probe_cache_mtx);
      if (const auto it = g_probe_cache.find(steam_appid);
          it != g_probe_cache.end() && it->second.install_dir == dir && (now - it->second.at) < kProbeCacheTtl) {
        return it->second.resolved;
      }
    }

    wr::resolved_game_t out;
    if (dir.empty()) {
      out.probed = true;
      out.reject_reason = "Steam install folder not found";
      out.reject_code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
    } else if (!::vr::platform::win_user::local_drive_path(dir.wstring())) {
      out.probed = true;
      out.reject_reason = "install folder is not on a local drive";
      out.reject_code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
    } else {
      auto safe_read = [&](std::string_view rel, size_t max_bytes, std::string &bytes) -> bool {
        const fs::path p = dir / path_from_u8(std::string(rel));
        return ::vr::platform::win_user::read_console_user_file(p, max_bytes, bytes) == ::vr::platform::win_user::read_e::ok;
      };
      const ::vr::win_game_probe::probe_opts_t probe_opts = appinfo_probe_opts(steam_appid);
      out = wr::resolve_game(steam_appid, dir, true, [&](const fs::path &d) {
        return ::vr::win_game_probe::probe_directory(d, safe_read, probe_opts);
      });
    }

    if (const wr::game_t *g = out.game()) {
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] auto profile appid=" << steam_appid
                      << " exe=" << (g->exe_stem ? g->exe_stem : "")
                      << " sub=" << (out.exe_subdir.empty() ? "." : out.exe_subdir)
                      << " api=" << out.api
                      << " dxvk=" << (g->dxvk ? 1 : 0)
                      << " openvr=" << (out.openvr ? 1 : 0)
                      << " openxr=" << (out.openxr ? 1 : 0);
    } else {
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] no auto profile appid=" << steam_appid
                      << ": " << (out.reject_reason.empty() ? std::string("unknown") : out.reject_reason);
    }

    {
      std::lock_guard lk(g_probe_cache_mtx);
      g_probe_cache[steam_appid] = {now, dir, out};
    }
    return out;
  }

  wr::decision_t runtime_decide(wr::decision_inputs_t in, bool ignore_steamvr) {
    if (in.mode_enabled) {
      if (in.game) {
        // DXVK 照遊戲表；§VR-WIN-DUAL：一卡一眼的場次另外要 layer（編排器 precheck 用同樣的 want_layer 再查一次）
        const wr::assets_result_t a = find_runtime_assets(in.game->dxvk, in.dual_eye, !in.game->openxr_native);
        in.assets_ok = a.ok;
        in.assets_why = a.why;
        if (in.assets_ok) {
          const wr::pkg_check_result_t pkg = verify_vr_package_cached();
          if (!pkg.ok) {
            in.assets_ok = false;
            in.assets_why = pkg.why;
          }
        }
      }
      in.ptx_ok = !find_vr_ptx().empty();
      if (!ignore_steamvr) {
        const ::vr::orchestrator::steamvr_status_t svr = ::vr::orchestrator::steamvr_status();
        in.steamvr_running = svr.pid != 0;
        in.steamvr_started_by_us = svr.started_by_us;
        in.steamvr_active_session = svr.active_session;
      }
      if (in.av1) {
        // §VR-WIN-AV1：其他條件都成立才查編碼卡（要開一個暫時的 CUDA context＋NVENC session，結果依裝置快取）
        wr::decision_inputs_t assume = in;
        assume.av1_gpu = 1;
        if (wr::decide(assume).use) {
          in.av1_gpu = av1_on_runtime_gpu(&in.av1_gpu_why);
        }
      }
    }
    return wr::decide(in);
  }

  ::vr::dualgpu::win::dev_override_t read_dual_override() {
    namespace dw = ::vr::dualgpu::win;
    // server 自己的 protected 設定目錄（<install>\config\vr）；一般使用者寫不進去
    std::ifstream in(platf::appdata() / L"vr" / dw::kDevOverrideFile, std::ios::binary);
    if (!in) {
      return {};
    }
    std::string text(64 * 1024, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(in.gcount()));
    return dw::parse_dev_override(text);
  }

  ::vr::dualgpu::pair_state_t query_gpu_pair() {
    namespace dw = ::vr::dualgpu::win;
    const platf::linux_vr::dual_gpu_probe_t probe = platf::linux_vr::probe_dual_gpu();
    ::vr::dualgpu::pair_state_t pair = probe.pair;
    const dw::pair_result_t pr = dw::apply_pair_override(read_dual_override(), probe.gpus.size(), pair.suitable, pair.why);
    if (pr.overridden) {
      pair = {true, true, pr.why};
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] " << pr.why;
    }
    return pair;
  }

  int av1_on_runtime_gpu(std::string *why) {
    std::string err;
    const int device = cuda_device_for_first_adapter(&err);
    if (device < 0) {
      if (why) {
        *why = "the runtime's GPU has no CUDA device: " + err;
      }
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] AV1 check: " << (why ? *why : err);
      return -1;
    }
    const int av1 = platf::linux_vr::NvencCuda::av1_support(device, &err);
    if (av1 < 0 && why) {
      *why = "CUDA device " + std::to_string(device) + ": " + err;
    }
    BOOST_LOG(info) << "[VIPLE-VR-WINRT] AV1 check: CUDA device " << device << " (the runtime's GPU) "
                    << (av1 > 0 ? "has AV1 NVENC" : av1 == 0 ? "has no AV1 NVENC" : "unknown: " + err);
    return av1;
  }

  bool dual_cuda_devices(int *dev0_out, int *dev1_out, std::string *why) {
    int dev0 = -1;
    int dev1 = -1;
    auto write_out = [&]() {
      if (dev0_out) {
        *dev0_out = dev0;
      }
      if (dev1_out) {
        *dev1_out = dev1;
      }
    };
    auto set_why = [&](const std::string &s) {
      if (why) {
        *why = s;
      }
    };

    std::string err;
    dev0 = cuda_device_for_first_adapter(&err);
    if (dev0 < 0) {
      set_why("first encoding GPU has no CUDA device: " + err);
      write_out();
      return false;
    }

    // 只有兩張 NVIDIA 卡時，CUDA ordinal 只有 0/1，所以 1 - dev0 與 viple_layer.cpp（取第一張不同 UUID 的卡）、
    // query_gpu_pair()（NVML 前兩張）及 open_dual_device_once() 必然一致。
    // 三張以上 NVIDIA 卡時順序可能與 Vulkan 不同；實際仍以 layer 回報的 c.cuda_device 為準，猜錯由 dual_event 退回單卡。
    const int count = platf::linux_vr::NvencCuda::device_count();
    if (count == 2 && (dev0 == 0 || dev0 == 1)) {
      dev1 = 1 - dev0;
    } else if (count > 2) {
      IDXGIFactory1 *factory = nullptr;
      if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) && factory) {
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT i = 0; dev1 < 0 && factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
          DXGI_ADAPTER_DESC1 d {};
          if (SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            std::string lerr;
            const int cand = platf::linux_vr::NvencCuda::find_device_by_luid(static_cast<uint32_t>(d.AdapterLuid.LowPart), static_cast<int32_t>(d.AdapterLuid.HighPart), &lerr);
            if (cand >= 0 && cand != dev0) {
              dev1 = cand;
            }
          }
          adapter->Release();
        }
        factory->Release();
      }
      if (dev1 < 0) {
        for (int d = 0; d < count; ++d) {
          if (d != dev0) {
            dev1 = d;
            break;
          }
        }
      }
    } else if (count == 1 && read_dual_override().force_pair) {
      // 開發覆寫 force_gpu_pair 在單卡機測試兩眼同卡分眼
      dev1 = dev0;
    }

    if (dev1 < 0) {
      set_why("second encoding GPU has no CUDA device");
      write_out();
      return false;
    }
    write_out();
    return true;
  }

  bool av1_on_dual_gpus(int *dev0_out, int *dev1_out, int *av1_0_out, int *av1_1_out, std::string *why) {
    int dev0 = -1;
    int dev1 = -1;
    int av1_0 = -1;
    int av1_1 = -1;
    auto write_out = [&]() {
      if (dev0_out) {
        *dev0_out = dev0;
      }
      if (dev1_out) {
        *dev1_out = dev1;
      }
      if (av1_0_out) {
        *av1_0_out = av1_0;
      }
      if (av1_1_out) {
        *av1_1_out = av1_1;
      }
    };
    auto set_why = [&](const std::string &s) {
      if (why) {
        *why = s;
      }
    };

    std::string err;
    const bool pair_ok = dual_cuda_devices(&dev0, &dev1, &err);
    if (dev0 < 0) {
      set_why(err);
      write_out();
      return false;
    }

    std::string err0;
    av1_0 = platf::linux_vr::NvencCuda::av1_support(dev0, &err0);
    if (!pair_ok || dev1 < 0) {
      set_why(err.empty() ? std::string("second encoding GPU has no CUDA device") : err);
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] AV1 support check: devices=" << dev0 << "/-1 av1=" << av1_0 << "/-1";
      write_out();
      return false;
    }

    std::string err1;
    av1_1 = (dev1 == dev0) ? av1_0 : platf::linux_vr::NvencCuda::av1_support(dev1, &err1);
    if (av1_0 < 0 || av1_1 < 0) {
      std::string msg;
      if (av1_0 < 0) {
        msg += "CUDA device " + std::to_string(dev0) + ": " + err0;
      }
      if (av1_1 < 0 && dev1 != dev0) {
        if (!msg.empty()) {
          msg += "; ";
        }
        msg += "CUDA device " + std::to_string(dev1) + ": " + err1;
      }
      set_why(msg);
    }
    BOOST_LOG(info) << "[VIPLE-VR-DUAL] AV1 support check: devices=" << dev0 << "/" << dev1 << " av1=" << av1_0 << "/" << av1_1;
    write_out();
    return true;
  }

  bool av1_on_dual_gpus_cached(bool *gpus_usable_out, int *dev0_out, int *dev1_out, int *av1_0_out, int *av1_1_out) {
    struct cache_t {
      std::mutex mu;
      bool resolved_av1 = false;
      int dev0 = -1;
      int dev1 = -1;
      int av1_0 = -1;
      int av1_1 = -1;
      std::chrono::steady_clock::time_point usable_at {};
      bool usable = false;
    };
    static cache_t c;

    auto write_out = [&](bool usable, int d0, int d1, int a0, int a1) {
      if (gpus_usable_out) {
        *gpus_usable_out = usable;
      }
      if (dev0_out) {
        *dev0_out = d0;
      }
      if (dev1_out) {
        *dev1_out = d1;
      }
      if (av1_0_out) {
        *av1_0_out = a0;
      }
      if (av1_1_out) {
        *av1_1_out = a1;
      }
    };

    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard lk(c.mu);
      if (c.resolved_av1) {
        write_out(true, c.dev0, c.dev1, c.av1_0, c.av1_1);
        return true;
      }
      if (c.usable_at.time_since_epoch().count() != 0 && !c.usable && now - c.usable_at <= std::chrono::seconds(30)) {
        write_out(false, -1, -1, -1, -1);
        return false;
      }
    }

    // 不可持鎖呼叫 query_gpu_pair() 或 av1_on_dual_gpus()，避免 /serverinfo 與其他執行緒互相卡住
    const bool now_usable = query_gpu_pair().usable;
    if (!now_usable) {
      std::lock_guard lk(c.mu);
      c.usable = false;
      c.usable_at = now;
      write_out(false, -1, -1, -1, -1);
      return false;
    }

    int d0 = -1, d1 = -1, a0 = -1, a1 = -1;
    std::string err;
    const bool ok = av1_on_dual_gpus(&d0, &d1, &a0, &a1, &err);
    {
      std::lock_guard lk(c.mu);
      c.usable = true;
      c.usable_at = now;
      if (ok && d0 >= 0 && d1 >= 0 && a0 >= 0 && a1 >= 0) {
        c.resolved_av1 = true;
        c.dev0 = d0;
        c.dev1 = d1;
        c.av1_0 = a0;
        c.av1_1 = a1;
      }
    }
    write_out(true, d0, d1, a0, a1);
    return ok;
  }

  fs::path steam_install_dir(uint32_t steam_appid) {
    if (steam_appid == 0) {
      return {};
    }
    const auto scan = ::viple::steam::scan();
    if (!scan) {
      return {};
    }
    const std::string id = std::to_string(steam_appid);
    for (const auto &app : scan->apps) {
      if (app.app_id == id && !app.install_dir.empty()) {
        fs::path dir = path_from_u8(app.install_dir);
        if (dir.filename().empty()) {
          dir = dir.parent_path();  // 結尾的分隔符
        }
        // appmanifest 的 installdir 是空的時，路徑停在 …\steamapps\common：拿它去找／結束行程的話，那個收藏庫底下
        // 每一款遊戲都會被當成這一款（§VR-LAUNCH-LEFTOVER 起走 SteamVR 的場次也用這個資料夾關行程）
        if (dir.empty() || (_wcsicmp(dir.filename().c_str(), L"common") == 0 && _wcsicmp(dir.parent_path().filename().c_str(), L"steamapps") == 0)) {
          return {};
        }
        return dir;
      }
    }
    return {};
  }

  std::vector<game_proc_t> find_game_processes(const fs::path &install_dir) {
    std::vector<game_proc_t> out;
    if (install_dir.empty()) {
      return out;
    }
    const DWORD console = WTSGetActiveConsoleSessionId();
    if (console == 0xFFFFFFFFu) {
      return out;
    }
    const std::wstring dir = install_dir.wstring();
    handle_t snap {CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
    if (!snap.h) {
      return out;
    }
    PROCESSENTRY32W pe {};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap.h, &pe); ok; ok = Process32NextW(snap.h, &pe)) {
      DWORD sess = 0;
      if (!ProcessIdToSessionId(pe.th32ProcessID, &sess) || sess != console) {
        continue;
      }
      handle_t h {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)};
      if (!h.h) {
        continue;
      }
      const std::wstring image = image_of(h.h);
      if (wr::image_under(image, dir)) {
        out.push_back({pe.th32ProcessID, image});
      }
    }
    return out;
  }

  std::string describe_procs(const std::vector<game_proc_t> &procs) {
    std::string s;
    for (const auto &p : procs) {
      if (!s.empty()) {
        s += ", ";
      }
      s += "pid=" + std::to_string(p.pid) + " " + path_u8(fs::path(p.image).filename());
    }
    return s.empty() ? std::string("none") : s;
  }

  int terminate_game_processes(const fs::path &install_dir, std::vector<game_proc_t> *remaining) {
    int killed = 0;
    const std::wstring dir = install_dir.wstring();
    std::vector<std::pair<game_proc_t, HANDLE>> held;
    for (const auto &p : find_game_processes(install_dir)) {
      const HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
      if (!h) {
        continue;
      }
      // 快照之後 pid 可能已經換成別的程式：開到的 handle 再核對一次映像
      if (!wr::image_under(image_of(h), dir)) {
        CloseHandle(h);
        continue;
      }
      if (TerminateProcess(h, 0)) {
        ++killed;
      }
      held.emplace_back(p, h);
    }
    for (auto &[p, h] : held) {
      WaitForSingleObject(h, 3000);
      CloseHandle(h);
    }
    if (remaining) {
      *remaining = find_game_processes(install_dir);
    }
    return killed;
  }

  int cuda_device_for_first_adapter(std::string *why) {
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || !factory) {
      if (why) {
        *why = "CreateDXGIFactory1 failed";
      }
      return -1;
    }
    LUID luid {};
    bool found = false;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT i = 0; !found && factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
      DXGI_ADAPTER_DESC1 d {};
      if (SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
        luid = d.AdapterLuid;
        found = true;
      }
      adapter->Release();
    }
    factory->Release();
    if (!found) {
      if (why) {
        *why = "no hardware DXGI adapter";
      }
      return -1;
    }
    std::string error;
    const int device = platf::linux_vr::NvencCuda::find_device_by_luid(static_cast<uint32_t>(luid.LowPart), static_cast<int32_t>(luid.HighPart), &error);
    if (device < 0 && why) {
      *why = error;
    }
    return device;
  }

  gpu_clock_hold_t::gpu_clock_hold_t(int cuda_device) {
    thread_ = std::jthread([cuda_device](std::stop_token stop) {
      IDXGIFactory1 *factory = nullptr;
      if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || !factory) {
        BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] clock hold: CreateDXGIFactory1 failed";
        return;
      }
      IDXGIAdapter1 *found = nullptr;
      IDXGIAdapter1 *adapter = nullptr;
      for (UINT i = 0; found == nullptr && factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d {};
        std::string error;
        if (SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            platf::linux_vr::NvencCuda::find_device_by_luid(static_cast<uint32_t>(d.AdapterLuid.LowPart), static_cast<int32_t>(d.AdapterLuid.HighPart), &error) == cuda_device) {
          found = adapter;
        } else {
          adapter->Release();
        }
      }
      factory->Release();
      if (found == nullptr) {
        BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] clock hold: no adapter matches CUDA device " << cuda_device;
        return;
      }
      ID3D11Device *device = nullptr;
      ID3D11DeviceContext *context = nullptr;
      HRESULT hr = D3D11CreateDevice(found, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
      found->Release();
      ID3D11Texture2D *texture = nullptr;
      ID3D11RenderTargetView *view = nullptr;
      if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC desc {};
        desc.Width = desc.Height = 64;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = device->CreateTexture2D(&desc, nullptr, &texture);
      }
      if (SUCCEEDED(hr)) {
        hr = device->CreateRenderTargetView(texture, nullptr, &view);
      }
      if (SUCCEEDED(hr)) {
        BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] clock hold: on for CUDA device " << cuda_device;
        std::mutex mu;
        std::condition_variable_any cv;
        std::unique_lock lock(mu);
        const float color[4] = {};
        while (!stop.stop_requested() && device->GetDeviceRemovedReason() == S_OK) {
          context->ClearRenderTargetView(view, color);
          context->Flush();
          cv.wait_for(lock, stop, std::chrono::milliseconds(50), [] {
            return false;
          });
        }
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-OFFLOAD] clock hold: D3D11 setup failed on CUDA device " << cuda_device << " hr=" << static_cast<long>(hr);
      }
      if (view) {
        view->Release();
      }
      if (texture) {
        texture->Release();
      }
      if (context) {
        context->Release();
      }
      if (device) {
        device->Release();
      }
    });
  }

  gpu_clock_hold_t::~gpu_clock_hold_t() = default;  // jthread：要求停止並等它收完

}  // namespace platf::win_vr
