/**
 * @file src/platform/windows/vr_win_runtime.cpp
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME）的系統操作：隨附檔、SteamVR、遊戲行程、CUDA 暖機猜測（說明在 vr_win_runtime.h）。
 */
// standard includes
#include <algorithm>
#include <system_error>

// platform includes
#include <winsock2.h>  // 要在 windows.h 之前（後面的 Boost 標頭可能帶 Asio）
#include <windows.h>
#include <dxgi.h>
#include <tlhelp32.h>

// local includes
#include "src/logging.h"
#include "src/platform/linux/nvenc_cuda.h"
#include "src/platform/windows/steam_scanner.h"
#include "src/platform/windows/vr_win_runtime.h"
#include "src/platform/windows/vr_win_user.h"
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

  wr::assets_result_t find_runtime_assets(bool need_dxvk, bool want_layer) {
    return wr::find_assets(server_exe_dir(), need_dxvk, want_layer, is_file);
  }

  bool steamvr_running() {
    return ::vr::platform::vrserver_pid() != 0;
  }

  wr::decision_t runtime_decide(wr::decision_inputs_t in) {
    if (in.mode_enabled) {
      if (in.game) {
        // M1 不載 layer（want_layer=false）；DXVK 照遊戲表
        const wr::assets_result_t a = find_runtime_assets(in.game->dxvk, false);
        in.assets_ok = a.ok;
        in.assets_why = a.why;
      }
      in.ptx_ok = !find_vr_ptx().empty();
      in.steamvr_running = steamvr_running();
    }
    return wr::decide(in);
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
        return path_from_u8(app.install_dir);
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

}  // namespace platf::win_vr
