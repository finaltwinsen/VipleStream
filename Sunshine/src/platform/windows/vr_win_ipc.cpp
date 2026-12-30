/**
 * @file src/platform/windows/vr_win_ipc.cpp
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME）：§VR-IPC 控制通道的 server 端（named pipe）與三個共享區（CreateFileMapping）。
 *
 * 宣告在 src/platform/linux/vr_linux_ipc.h（Linux 版在 vr_linux_ipc.cpp，訊息與回覆規則相同），傳輸是
 * tools/linux_vr/common/viple_vr_ipc_win32.h。跟 Linux 不同的地方：
 *   - 身分：server 以 SYSTEM 在 session 0 跑，遊戲在主控台使用者的工作階段。pipe 只收「主控台工作階段、主控台使用者」的連線
 *     （expect_user_sid／expect_session，不寫死 session 1）。名稱用那個工作階段的編號。
 *   - 共享區：tracking 只複製 FILE_MAP_READ 給 runtime（對應 Linux 的唯讀 seal），stamp／haptic 可讀寫。共享區的 DACL 不給
 *     互動使用者任何權限，runtime 自己再複製也升不了權限（viple_vr_ipc_win32.h 的 region_sddl）。
 *   - 遊戲行程：這一場遊戲送 Hello 的行程，接上當下就開一個行程 handle 握著（pipe 還連著，pid 不可能已被重用），
 *     收場時用它結束遊戲（ipc_terminate_runtimes），不靠事後再拿 pid 去開。
 */
// standard includes
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// local includes（先 include win32 傳輸：它要在 windows.h 之前定 WIN32_LEAN_AND_MEAN）
#include "tools/linux_vr/common/viple_vr_ipc.h"
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/platform/linux/vr_linux_log.h"
#include "src/platform/windows/vr_win_user.h"
#include "src/vr/vr_win_runtime_policy.h"

namespace platf::linux_vr {
  namespace ipc = viple_vr_ipc;

  namespace {
    const char *server_build() {
#ifdef PROJECT_VERSION
      return PROJECT_VERSION;
#else
      return "";
#endif
    }

    const char *role_name(uint32_t role) {
      switch (role) {
        case (uint32_t) ipc::Role::Runtime:
          return "runtime";
        case (uint32_t) ipc::Role::Layer:
          return "layer";
        case (uint32_t) ipc::Role::Tool:
          return "tool";
        default:
          return "?";
      }
    }

    const char *mode_name(uint32_t mode) {
      switch (mode) {
        case (uint32_t) ipc::LayerMode::Off:
          return "off";
        case (uint32_t) ipc::LayerMode::Present:
          return "present";
        case (uint32_t) ipc::LayerMode::Dual:
          return "dual";
        default:
          return "?";
      }
    }

    // 行程映像的完整路徑；開不了或已經結束回空字串
    std::wstring process_image(DWORD pid) {
      const HANDLE h = pid != 0 ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
      if (!h) {
        return {};
      }
      std::wstring buf(1024, L'\0');
      DWORD n = static_cast<DWORD>(buf.size());
      const bool ok = QueryFullProcessImageNameW(h, 0, buf.data(), &n) != 0;
      CloseHandle(h);
      buf.resize(ok ? n : 0);
      return buf;
    }

    std::string narrow(const std::wstring &w) {
      std::string s;
      for (wchar_t c : w) {
        s += c < 0x80 ? (char) c : '?';
      }
      return s;
    }
  }  // namespace

  // ── 三個共享區（整個行程一份）────────────────────────────────────────

  namespace {
    std::mutex g_region_mu;
    HANDLE g_region[ipc::kRegionCount] = {nullptr, nullptr, nullptr};
    std::atomic<void *> g_region_ptr[ipc::kRegionCount] = {nullptr, nullptr, nullptr};

    // 持有 g_region_mu
    void ensure_region_locked(uint32_t region) {
      if (region >= ipc::kRegionCount || g_region[region] != nullptr) {
        return;
      }
      static const char *const kNames[ipc::kRegionCount] = {"tracking", "stamp", "haptic"};
      void *view = nullptr;
      std::string err;
      const HANDLE h = (HANDLE) ipc::region_create(ipc::kRegionBytes, &view, &err);
      if (!h) {
        BOOST_LOG(error) << "[VIPLE-VR-IPC] region " << kNames[region] << " failed: " << err;
        return;
      }
      g_region[region] = h;
      // 這個指標交出去之後就不再改（不 unmap），讀寫端不必上鎖
      g_region_ptr[region].store(view, std::memory_order_release);
    }
  }  // namespace

  void *ipc_region(uint32_t region) {
    if (region >= ipc::kRegionCount) {
      return nullptr;
    }
    if (void *p = g_region_ptr[region].load(std::memory_order_acquire)) {
      return p;
    }
    std::lock_guard lk(g_region_mu);
    ensure_region_locked(region);
    return g_region_ptr[region].load(std::memory_order_acquire);
  }

  region_handle_t ipc_region_handle(uint32_t region) {
    if (region >= ipc::kRegionCount) {
      return nullptr;
    }
    std::lock_guard lk(g_region_mu);
    ensure_region_locked(region);
    return g_region[region];
  }

  // ── 遊戲所在的工作階段與使用者 ─────────────────────────────────────────

  bool ipc_game_identity(std::wstring *user_sid, uint32_t *session_id, std::string *why) {
    std::wstring sid;
    uint32_t sess = 0;
    if (::vr::platform::win_user::console_identity(&sid, &sess)) {
      if (user_sid) {
        *user_sid = sid;
      }
      if (session_id) {
        *session_id = sess;
      }
      return true;
    }
    // 拿不到主控台使用者的 token：沒有人登入，或 server 不是 SYSTEM（開發時以使用者身分跑）。
    // 後者而且自己就在主控台工作階段時，遊戲跟 server 是同一個帳號：用自己的 SID
    const DWORD console = WTSGetActiveConsoleSessionId();
    if (console == 0xFFFFFFFFu) {
      if (why) {
        *why = "no active console session";
      }
      return false;
    }
    const uint32_t own = ipc::current_session_id();
    if (own == (uint32_t) console && ipc::current_user_sid(&sid)) {
      if (user_sid) {
        *user_sid = sid;
      }
      if (session_id) {
        *session_id = own;
      }
      return true;
    }
    if (why) {
      *why = "no signed-in user on the console session " + std::to_string((unsigned long) console);
    }
    return false;
  }

  std::string ipc_capture_name() {
    uint32_t sess = 0;
    if (!ipc_game_identity(nullptr, &sess, nullptr)) {
      sess = ipc::current_session_id();
    }
    return ipc::capture_name(sess);
  }

  // ── ControlServer ─────────────────────────────────────────────────

  ipc::Session ControlServer::make_reply(const ipc::Hello &hello, const ipc_session_t &session, uint32_t generation, const region_handle_t region_fd[ipc::kRegionCount],
    const std::string &capture_name) {
    ipc::Session s {};
    s.h = ipc::make_header(ipc::MsgType::Session, sizeof(ipc::Session));
    s.status = (uint32_t) ipc::Status::Ok;
    s.generation = generation;
    s.eye_width = session.eye_width;
    s.eye_height = session.eye_height;
    s.hz_milli = session.hz_milli;
    s.layer_mode = (uint32_t) session.layer_mode;
    s.flags = (session.layer_capture ? ipc::kSessionLayerCapture : 0u) | (session.wait_capture ? ipc::kSessionWaitCapture : 0u);
    s.region_bytes = ipc::kRegionBytes;
    s.server_pid = (uint32_t) GetCurrentProcessId();
    s.steam_appid = session.steam_appid;
    if (hello.role == (uint32_t) ipc::Role::Layer || hello.role == (uint32_t) ipc::Role::Tool) {
      if (session.steam_appid != 0 && hello.steam_appid != session.steam_appid) {
        // 不是這一場的遊戲（使用者別的 Vulkan 程式、Steam 自己）：直通
        s.layer_mode = (uint32_t) ipc::LayerMode::Off;
      } else if (session.layer_mode != ipc::LayerMode::Off && !session.layer_profile.empty() &&
                 session.layer_profile.size() <= ipc::kLayerProfileMax) {
        // §REVIEW-1215 R019：不成立——上面 appid 不符分支會把 s.layer_mode 設成 Off 並走 if，
        // 這是 else if 不會再進到這裡；走到此時 s.layer_mode 與 session.layer_mode 相同，條件等價。
        s.flags |= ipc::kSessionLayerProfile;
      }
    }
    ipc::copy_str(s.build, sizeof(s.build), server_build());
    ipc::copy_str(s.capture_name, sizeof(s.capture_name), capture_name.c_str());
    // runtime 才拿 region；layer／工具只要參數
    if (hello.role == (uint32_t) ipc::Role::Runtime) {
      for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
        if (region_fd[i] != nullptr) {
          s.region_mask |= 1u << i;
        }
      }
    }
    return s;
  }

  struct ControlServer::Impl {
    struct Client {
      ipc::Conn conn;
      uint32_t pid = 0;  ///< Hello.pid（沒有就是 pipe 的對方 pid）
      uint32_t role = 0;
      bool this_game = false;
      bool helper = false;  ///< Hello 帶 kHelloHelperProcess
      bool dual_layer = false;  ///< 這一場遊戲的 layer、而且拿到的模式不是 Off：命令只送給它
    };

    struct GameProc {
      HANDLE process = nullptr;  ///< SYNCHRONIZE｜PROCESS_TERMINATE｜PROCESS_QUERY_LIMITED_INFORMATION
      uint32_t pid = 0;
    };

    Options opt;
    ipc_session_t session;
    uint32_t generation = 0;
    ipc::Listener listener;
    std::vector<Client> clients;  ///< 只在執行緒裡改；live_runtimes() 讀時持有 mu
    std::vector<GameProc> procs;  ///< 持有 mu
    std::thread thread;
    std::atomic<bool> quit {false};
    mutable std::mutex mu;
    Stats st;
    std::string err;
    // §DUAL-BFAIL／§DUAL-VERIFY：要送給 layer 的命令。誰都可以排（持有 mu），只有控制連線的執行緒送
    std::deque<ipc::LayerCommand> outbox;
    uint32_t command_seq = 0;

    static constexpr size_t kMaxClients = 16;
    static constexpr size_t kMaxProcs = 16;

    // 這一場遊戲送過 Hello 的行程：握一個 handle，收場時用它結束（持有 mu）
    void hold_process_locked(uint32_t pid) {
      for (const GameProc &p : procs) {
        if (p.pid == pid && WaitForSingleObject(p.process, 0) == WAIT_TIMEOUT) {
          return;
        }
      }
      if (procs.size() >= kMaxProcs) {
        return;
      }
      const HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (!h) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] cannot hold game process pid=" << pid << ": " << ipc::last_error_str();
        return;
      }
      procs.push_back({h, pid});
    }

    void on_layer_report(const Client &c, const unsigned char *buf, size_t n) {
      ipc::LayerReport r {};
      const ipc::Decode d = ipc::decode_layer_report(buf, n, r);
      if (d != ipc::Decode::Ok) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] bad layer report from pid=" << c.conn.peer_pid << ": " << ipc::decode_name(d) << " size=" << n;
        return;
      }
      const std::string detail = ipc::field_str(r.detail, sizeof(r.detail));
      if (c.role != (uint32_t) ipc::Role::Layer || !c.this_game) {
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " layer report state=" << r.state << " ignored (not this session's game layer)";
        return;
      }
      if (r.state == (uint32_t) ipc::LayerState::SplitStats) {
        // §VR-COMPAT：分眼統計（約 5 秒一則）。編排器的健康檢查判斷一卡一眼是不是真的有分眼
        layer_split_t ls;
        ipc::split_stats_fields(r, &ls.split_permille, &ls.one_gpu_permille, &ls.draws_per_frame);
        ls.detail = detail;
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] layer pid=" << c.conn.peer_pid << " split stats: split=" << ls.split_permille / 10.0 << "% one-GPU="
                        << ls.one_gpu_permille / 10.0 << "% draws/frame=" << ls.draws_per_frame << " (" << detail << ")";
        std::lock_guard lk(mu);
        ++st.layer_split;
        st.last_split = std::move(ls);
        return;
      }
      if (r.state == (uint32_t) ipc::LayerState::VerifyResult) {
        layer_verify_t lv;
        lv.pid = r.pid != 0 ? r.pid : (uint32_t) c.conn.peer_pid;
        ipc::verify_result_fields(r, &lv.outcome, &lv.worst_block, &lv.bad_permille, &lv.frames);
        lv.detail = detail;
        BOOST_LOG(info) << "[VIPLE-DUAL-VERIFY] layer pid=" << lv.pid << " result=" << ipc::verify_outcome_name(lv.outcome) << " worst_block=" << lv.worst_block
                        << " bad_blocks=" << lv.bad_permille / 10.0 << "% frames=" << lv.frames << (detail.empty() ? "" : " (" + detail + ")");
        std::lock_guard lk(mu);
        ++st.layer_verify;
        st.last_verify = std::move(lv);
        return;
      }
      // §DUAL-ABANDON（2026-12-16）：layer 宣告過能分眼、之後發現沒有任何裝置會用第二張卡（原生 Vulkan 的遊戲），擷取已經交回
      // runtime（並排、單卡）。和中途停止分眼同一個結果：記 failed.dual、場次照走、通知頭盔，不重開遊戲
      const bool abandoned = r.state == (uint32_t) ipc::LayerState::DualDeclined &&
                             (r.reason == (uint32_t) ipc::DegradeReason::Unsupported ||
                              // §DUAL-BFAIL：第一個擷取幀之前第二張卡就壞了；注入的也算，不然頭盔收不到通知
                              r.reason == (uint32_t) ipc::DegradeReason::DevInjected || ipc::degrade_reason_second_gpu(r.reason));
      if (r.state != (uint32_t) ipc::LayerState::DualDegraded && !abandoned) {
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " layer report state=" << r.state << " (" << detail << ")";
        return;
      }
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] layer pid=" << r.pid << (abandoned ? " cannot split the eyes for this game: " : " stopped splitting the eyes mid-session: ") << ipc::degrade_reason_name(r.reason)
                         << " (" << detail << ") - the first GPU now renders both eyes";
      std::lock_guard lk(mu);
      ++st.layer_degraded;
      st.last_degraded.pid = r.pid != 0 ? r.pid : c.conn.peer_pid;
      st.last_degraded.reason = r.reason;
      st.last_degraded.detail = detail;
    }

    // 已握手的連線：讀一則（有資料才讀）。回 false＝這條連線該收掉
    bool poll_client(Client &c) {
      DWORD avail = 0;
      if (!PeekNamedPipe(c.conn.pipe, nullptr, 0, nullptr, &avail, nullptr)) {
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " disconnected";
        return false;
      }
      if (avail == 0) {
        return true;
      }
      alignas(8) unsigned char buf[512];
      ipc::PlatformHandle hs[ipc::kMaxHandles];
      int nh = 0;
      const std::ptrdiff_t n = ipc::recv_msg(c.conn, buf, sizeof(buf), hs, ipc::kMaxHandles, &nh, 100);
      for (int i = 0; i < nh; i++) {
        ipc::close_handle(hs[i]);  // 對方目前沒有理由送 handle 過來
      }
      if (n == 0) {
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " disconnected";
        return false;
      }
      if (n < 0) {
        const DWORD e = GetLastError();
        if (e == ERROR_TIMEOUT) {
          return true;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " read failed: " << ipc::win32_error_str(e);
        return e == ERROR_MORE_DATA || e == ERROR_INVALID_DATA;  // 壞掉的一則丟掉，連線留著
      }
      uint16_t type = 0;
      if ((size_t) n >= sizeof(ipc::Header)) {
        std::memcpy(&type, buf + offsetof(ipc::Header, type), sizeof(type));
      }
      if (type == (uint16_t) ipc::MsgType::LayerReport) {
        on_layer_report(c, buf, (size_t) n);
        return true;
      }
      BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " sent message type=" << type << " (not handled in this version)";
      return true;
    }

    // 剛接上的連線：等 Hello、回 Session（＋共享區、layer 設定）。回 false＝不留這條連線（呼叫端關）
    bool greet(Client &c) {
      alignas(8) unsigned char buf[512];
      ipc::PlatformHandle hs[ipc::kMaxHandles];
      int nh = 0;
      const std::ptrdiff_t n = ipc::recv_msg(c.conn, buf, sizeof(buf), hs, ipc::kMaxHandles, &nh, opt.hello_timeout_ms);
      for (int i = 0; i < nh; i++) {
        ipc::close_handle(hs[i]);
      }
      if (n <= 0) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] pid=" << c.conn.peer_pid << " sent no hello within " << opt.hello_timeout_ms << " ms";
        return false;
      }
      ipc::Hello hello {};
      uint16_t peer_version = 0;
      const ipc::Decode d = ipc::decode_hello(buf, (size_t) n, hello, &peer_version);
      if (d == ipc::Decode::VersionMismatch) {
        {
          std::lock_guard lk(mu);
          ++st.version_mismatch;
        }
        BOOST_LOG(error) << "[VIPLE-VR-IPC] version mismatch pid=" << c.conn.peer_pid << " peer=" << peer_version << " server=" << ipc::kVersion
                         << " -- the game process loaded a runtime/layer from a different VipleStream build";
        ipc::Session s {};
        s.h = ipc::make_header(ipc::MsgType::Session, sizeof(ipc::Session));
        s.status = (uint32_t) ipc::Status::VersionMismatch;
        s.server_pid = (uint32_t) GetCurrentProcessId();
        ipc::copy_str(s.build, sizeof(s.build), server_build());
        ipc::send_msg(c.conn, &s, sizeof(s), nullptr, 0);
        return false;
      }
      if (d != ipc::Decode::Ok) {
        {
          std::lock_guard lk(mu);
          ++st.bad_hello;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] bad hello from pid=" << c.conn.peer_pid << ": " << ipc::decode_name(d) << " size=" << n;
        return false;
      }
      ipc::Session s;
      std::string profile;
      {
        std::lock_guard lk(mu);
        s = make_reply(hello, session, generation, opt.region_fd, opt.capture_name);
        if (s.flags & ipc::kSessionLayerProfile) {
          profile = session.layer_profile;
        }
      }
      ipc::PlatformHandle out[ipc::kRegionCount];
      uint32_t access[ipc::kRegionCount];
      int nout = 0;
      for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
        if (s.region_mask & (1u << i)) {
          out[nout] = opt.region_fd[i];
          // tracking 只給讀（runtime 不能寫 server 的追蹤資料）；stamp、haptic 要讓 runtime 寫
          access[nout] = i == ipc::kRegionTracking ? ipc::kAccessRegionRead : ipc::kAccessRegionReadWrite;
          ++nout;
        }
      }
      if (!ipc::send_msg(c.conn, &s, sizeof(s), out, nout, access)) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] send session to pid=" << c.conn.peer_pid << " failed: " << ipc::last_error_str();
        return false;
      }
      if (s.flags & ipc::kSessionLayerProfile) {
        ipc::LayerProfile lp;
        if (!ipc::make_layer_profile(profile, lp) || !ipc::send_msg(c.conn, &lp, sizeof(lp), nullptr, 0)) {
          BOOST_LOG(warning) << "[VIPLE-VR-IPC] send layer profile to pid=" << c.conn.peer_pid << " failed: " << ipc::last_error_str();
          return false;
        }
      }
      c.pid = hello.pid != 0 ? hello.pid : c.conn.peer_pid;
      c.role = hello.role;
      c.helper = (hello.flags & ipc::kHelloHelperProcess) != 0;
      // §REVIEW-1215 R019：不修——遊戲行程不一定帶 SteamAppId（經啟動器或子行程起來的會回報 0），把 0 排除會讓真正的遊戲
      // 不算這一場的 runtime，場次被誤判成遊戲已結束；無關的 OpenXR 程式撐住場次只在使用者另外開一個時才發生。
      // §VR-STEAM-NOT-GAME：例外是 Steam 用戶端自己（SteamVR 的場次剛結束就接著走這條路時，Steam 會來查 VR，比遊戲還早接上）。
      // 看 pipe 對方的 pid（傳輸層核對過身分），查不到映像就照舊當成可能是遊戲
      const bool steam_client = hello.steam_appid == 0 && ::vr::win_runtime::steam_client_image(process_image(c.conn.peer_pid));
      c.this_game = !steam_client && (session.steam_appid == 0 || hello.steam_appid == 0 || hello.steam_appid == session.steam_appid);
      c.dual_layer = hello.role == (uint32_t) ipc::Role::Layer && c.this_game && s.layer_mode != (uint32_t) ipc::LayerMode::Off;
      {
        std::lock_guard lk(mu);
        ++st.sessions_sent;
        if (hello.role == (uint32_t) ipc::Role::Runtime && !c.helper && c.this_game) {
          ++st.runtime_hellos;
          st.last_runtime_pid = c.pid;
          // 收場時要結束的行程只握 SteamAppId 完全相符（不是 0）的：場次期間 HKLM 的 ActiveRuntime 是全機的，主控台工作階段裡
          // 別的 OpenXR 程式（沒有 SteamAppId）也會載入 runtime、送 Hello，不能把它們一起關掉。遊戲本體另外照安裝目錄收
          // （vr_win_runtime.cpp 的 terminate_game_processes）。用 pipe 的對方 pid（傳輸層核對過身分）；Hello.pid 只記 log
          if (session.steam_appid != 0 && hello.steam_appid == session.steam_appid) {
            hold_process_locked(c.conn.peer_pid);
          }
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-IPC] " << role_name(hello.role) << " pid=" << hello.pid << " (peer pid=" << c.conn.peer_pid << " session=" << c.conn.peer_session
                      << ") appid=" << hello.steam_appid << " build=" << ipc::field_str(hello.build, sizeof(hello.build)) << " -> gen=" << s.generation << " eye="
                      << s.eye_width << "x" << s.eye_height << " hz=" << s.hz_milli / 1000.0 << " layer=" << mode_name(s.layer_mode)
                      << " layer_capture=" << ((s.flags & ipc::kSessionLayerCapture) ? 1 : 0) << " profile=" << profile.size() << "B"
                      << ((session.steam_appid != 0 && hello.steam_appid != session.steam_appid && hello.role != (uint32_t) ipc::Role::Runtime) ? " (not this session's game)" : "")
                      << (steam_client ? " (Steam client, not the game)" : "")
                      << " regions=0x" << std::hex << s.region_mask << std::dec;
      return true;
    }

    // 送一則不帶 handle 的訊息，最多等 timeout_ms。ipc::send_msg 的寫入沒有時限：對方一直不讀（舊版 layer 握手之後從不讀）、
    // 緩衝又滿了時會把這條執行緒卡住，之後的 Hello 都沒人回
    static bool send_small(ipc::Conn &c, const void *bytes, size_t size, int timeout_ms) {
      ipc::HandleFrame f {};
      f.magic = ipc::kHandleFrameMagic;
      f.mode = (uint16_t) ipc::HandleMode::None;
      f.payload_bytes = (uint32_t) size;
      std::vector<unsigned char> msg(sizeof(f) + size);
      std::memcpy(msg.data(), &f, sizeof(f));
      std::memcpy(msg.data() + sizeof(f), bytes, size);
      DWORD done = 0;
      return ipc::win32_detail::io(c.pipe, true, msg.data(), (DWORD) msg.size(), &done, timeout_ms) && done == msg.size();
    }

    void flush_commands() {
      std::deque<ipc::LayerCommand> out;
      {
        std::lock_guard lk(mu);
        out.swap(outbox);
      }
      for (const ipc::LayerCommand &m : out) {
        uint64_t sent = 0;
        for (Client &c : clients) {
          if (!c.dual_layer) {
            continue;
          }
          if (send_small(c.conn, &m, sizeof(m), 100)) {
            ++sent;
          } else {
            // 對方沒在讀（舊版 layer；64 KB 的緩衝塞滿了）或剛好斷線：連線的收尾照舊由讀的那邊做。
            // 之後不再送給它：每一則都要等滿時限，累積起來別的連線的 Hello 會等太久
            BOOST_LOG(warning) << "[VIPLE-VR-IPC] layer command seq=" << m.seq << " to pid=" << c.conn.peer_pid << " failed: " << ipc::last_error_str()
                               << "; no further commands to this connection";
            c.dual_layer = false;
          }
        }
        {
          std::lock_guard lk(mu);
          st.commands_sent += sent;
          st.commands_dropped += sent == 0 ? 1 : 0;
        }
        BOOST_LOG(info) << "[VIPLE-VR-IPC] layer command seq=" << m.seq << " cmd=" << m.cmd << " reason=" << ipc::degrade_reason_name(m.reason) << " ("
                        << ipc::field_str(m.detail, sizeof(m.detail)) << ") -> " << sent << " layer(s)" << (sent == 0 ? ": no layer of this game is connected, dropped" : "");
      }
    }

    void thread_main() {
      while (!quit.load()) {
        for (size_t k = clients.size(); k-- > 0;) {
          if (!poll_client(clients[k])) {
            std::lock_guard lk(mu);
            ipc::close_conn(clients[k].conn);
            clients.erase(clients.begin() + (std::ptrdiff_t) k);
          }
        }
        flush_commands();  // 這個迴圈最慢 100 ms 一圈（accept_pipe 的等待），命令的延遲就是這麼多
        ipc::Conn c;
        std::string e;
        if (!ipc::accept_pipe(listener, c, 100, &e)) {
          if (GetLastError() != ERROR_TIMEOUT) {
            BOOST_LOG(warning) << "[VIPLE-VR-IPC] accept: " << e;
            {
              std::lock_guard lk(mu);
              ++st.rejected_uid;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));  // 壞掉的 instance 已丟掉；別空轉
          }
          continue;
        }
        {
          std::lock_guard lk(mu);
          ++st.accepted;
        }
        if (clients.size() >= kMaxClients) {
          BOOST_LOG(warning) << "[VIPLE-VR-IPC] too many connections; dropping pid=" << c.peer_pid;
          ipc::close_conn(c);
          continue;
        }
        Client client;
        client.conn = c;
        if (!greet(client)) {
          ipc::close_conn(client.conn);
          continue;
        }
        std::lock_guard lk(mu);
        clients.push_back(client);
      }
    }
  };

  ControlServer::ControlServer():
      impl_(new Impl) {
  }

  ControlServer::~ControlServer() {
    stop();
    delete impl_;
  }

  bool ControlServer::start(const Options &options, const ipc_session_t &session, uint32_t generation) {
    if (impl_->thread.joinable()) {
      return true;
    }
    impl_->opt = options;
    impl_->session = session;
    impl_->generation = generation;
    std::string e;
    if (!ipc::listen_pipe(options.name, options.user_sid, options.session_id, impl_->listener, &e)) {
      std::lock_guard lk(impl_->mu);
      impl_->err = "listen \\\\.\\pipe\\" + options.name + ": " + e;
      return false;
    }
    impl_->quit = false;
    impl_->thread = std::thread([this] {
      impl_->thread_main();
    });
    return true;
  }

  void ControlServer::stop() {
    if (!impl_ || !impl_->thread.joinable()) {
      return;
    }
    impl_->quit = true;
    impl_->thread.join();
    std::lock_guard lk(impl_->mu);
    for (auto &c : impl_->clients) {
      ipc::close_conn(c.conn);
    }
    impl_->clients.clear();
    for (auto &p : impl_->procs) {
      CloseHandle(p.process);
    }
    impl_->procs.clear();
    ipc::close_listener(impl_->listener);
  }

  bool ControlServer::running() const {
    return impl_->thread.joinable();
  }

  ControlServer::Stats ControlServer::stats() const {
    std::lock_guard lk(impl_->mu);
    return impl_->st;
  }

  uint32_t ControlServer::send_layer_command(ipc::LayerCmd cmd, ipc::DegradeReason reason, const std::string &detail) {
    if (!running()) {
      return 0;
    }
    uint32_t seq;
    {
      std::lock_guard lk(impl_->mu);
      if (impl_->outbox.size() >= kMaxQueuedCommands) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] layer command queue is full, dropping cmd=" << (uint32_t) cmd;
        ++impl_->st.commands_dropped;
        return 0;
      }
      if (++impl_->command_seq == 0) {
        ++impl_->command_seq;
      }
      seq = impl_->command_seq;
      impl_->outbox.push_back(ipc::make_layer_command(cmd, reason, seq, detail.c_str()));
    }
    return seq;
  }

  std::string ControlServer::last_error() const {
    std::lock_guard lk(impl_->mu);
    return impl_->err;
  }

  int ControlServer::live_runtimes() const {
    std::lock_guard lk(impl_->mu);
    int n = 0;
    for (const auto &c : impl_->clients) {
      if (c.role == (uint32_t) ipc::Role::Runtime && c.this_game && !c.helper) {
        ++n;
      }
    }
    return n;
  }

  int ControlServer::terminate_runtimes(std::string *detail) {
    std::vector<Impl::GameProc> procs;
    {
      std::lock_guard lk(impl_->mu);
      procs.swap(impl_->procs);
    }
    int killed = 0;
    std::string d;
    for (auto &p : procs) {
      if (WaitForSingleObject(p.process, 0) != WAIT_TIMEOUT) {
        d += (d.empty() ? "" : ", ") + std::string("pid=") + std::to_string(p.pid) + " already exited";
      } else if (TerminateProcess(p.process, 0)) {
        WaitForSingleObject(p.process, 3000);
        ++killed;
        d += (d.empty() ? "" : ", ") + std::string("pid=") + std::to_string(p.pid) + " terminated";
      } else {
        d += (d.empty() ? "" : ", ") + std::string("pid=") + std::to_string(p.pid) + " terminate failed (" + ipc::last_error_str() + ")";
      }
      CloseHandle(p.process);
    }
    if (detail) {
      *detail = d.empty() ? std::string("no game process held") : d;
    }
    return killed;
  }

  // ── 全域 arm／disarm ──────────────────────────────────────────────

  namespace {
    std::mutex g_arm_mu;
    ControlServer *g_server = nullptr;
    uint32_t g_generation = 0;
  }  // namespace

  void ipc_arm(const ipc_session_t &session) {
    std::lock_guard lk(g_arm_mu);
    if (g_server) {
      g_server->stop();
      delete g_server;
      g_server = nullptr;
    }
    ControlServer::Options opt;
    std::string why;
    if (!ipc_game_identity(&opt.user_sid, &opt.session_id, &why)) {
      BOOST_LOG(warning) << "[VIPLE-VR-IPC] control pipe not armed: " << why;
      return;
    }
    opt.name = ipc::control_name(opt.session_id);
    opt.capture_name = ipc::capture_name(opt.session_id);
    for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
      opt.region_fd[i] = ipc_region_handle(i);
    }
    if (++g_generation == 0) {
      ++g_generation;
    }
    auto *server = new ControlServer();
    if (!server->start(opt, session, g_generation)) {
      // 名稱被佔了：同一個工作階段已經有另一個 VipleStream server（或別的程式）在聽，遊戲會連到它
      BOOST_LOG(warning) << "[VIPLE-VR-IPC] control pipe not available: " << server->last_error()
                         << " -- the game cannot reach this server (another VipleStream server is in a VR session?)";
      delete server;
      return;
    }
    g_server = server;
    BOOST_LOG(info) << "[VIPLE-VR-IPC] armed \\\\.\\pipe\\" << opt.name << " session=" << opt.session_id << " user=" << narrow(opt.user_sid) << " gen=" << g_generation
                    << " eye=" << session.eye_width << "x" << session.eye_height << " hz=" << session.hz_milli / 1000.0
                    << " layer=" << mode_name((uint32_t) session.layer_mode) << " layer_capture=" << (session.layer_capture ? 1 : 0) << " wait_capture=" << (session.wait_capture ? 1 : 0)
                    << " appid=" << session.steam_appid << " layer_profile=" << session.layer_profile.size() << "B"
                    << " capture=" << opt.capture_name << " regions=" << (opt.region_fd[0] != nullptr) << (opt.region_fd[1] != nullptr) << (opt.region_fd[2] != nullptr);
  }

  void ipc_disarm() {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      return;
    }
    const auto st = g_server->stats();
    g_server->stop();
    delete g_server;
    g_server = nullptr;
    BOOST_LOG(info) << "[VIPLE-VR-IPC] disarmed sessions_sent=" << st.sessions_sent << " rejected=" << st.rejected_uid << " version_mismatch=" << st.version_mismatch
                    << " bad_hello=" << st.bad_hello << " runtime_hellos=" << st.runtime_hellos << " layer_degraded=" << st.layer_degraded
                    << " layer_verify=" << st.layer_verify << " layer_commands=" << st.commands_sent;
  }

  bool ipc_armed() {
    std::lock_guard lk(g_arm_mu);
    return g_server != nullptr && g_server->running();
  }

  uint64_t ipc_runtime_hellos(uint32_t *last_pid) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last_pid) {
        *last_pid = 0;
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last_pid) {
      *last_pid = st.last_runtime_pid;
    }
    return st.runtime_hellos;
  }

  uint64_t ipc_layer_split(layer_split_t *last) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last) {
        *last = {};
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last) {
      *last = st.last_split;
    }
    return st.layer_split;
  }

  uint64_t ipc_layer_verify(layer_verify_t *last) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last) {
        *last = {};
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last) {
      *last = st.last_verify;
    }
    return st.layer_verify;
  }

  uint32_t ipc_send_layer_command(ipc::LayerCmd cmd, ipc::DegradeReason reason, const std::string &detail) {
    std::lock_guard lk(g_arm_mu);
    return g_server ? g_server->send_layer_command(cmd, reason, detail) : 0;
  }

  uint64_t ipc_layer_degraded(layer_degraded_t *last) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last) {
        *last = {};
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last) {
      *last = st.last_degraded;
    }
    return st.layer_degraded;
  }

  int ipc_live_runtimes() {
    std::lock_guard lk(g_arm_mu);
    return g_server ? g_server->live_runtimes() : 0;
  }

  int ipc_terminate_runtimes(std::string *detail) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (detail) {
        *detail = "control pipe not armed";
      }
      return 0;
    }
    return g_server->terminate_runtimes(detail);
  }

  // ── §VR-DUALGPU B5：每一眼最近一次收到擷取幀的時刻（同 vr_linux_ipc.cpp）────────────
  namespace {
    std::atomic<int64_t> g_eye_frame_ns[2] = {0, 0};
    std::atomic<int64_t> g_eye_first_ns[2] = {0, 0};
    std::mutex g_eye_uuid_mtx;
    uint8_t g_eye_uuid[2][16] {};

    bool non_zero_uuid(const uint8_t u[16]) {
      for (int i = 0; i < 16; ++i) {
        if (u[i] != 0) {
          return true;
        }
      }
      return false;
    }

    int64_t steady_ns() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
  }  // namespace

  void note_capture_frame(int eye) {
    if (eye == 0 || eye == 1) {
      const int64_t now = steady_ns();
      int64_t zero = 0;
      g_eye_first_ns[eye].compare_exchange_strong(zero, now, std::memory_order_relaxed);
      g_eye_frame_ns[eye].store(now, std::memory_order_relaxed);
    }
  }

  int64_t capture_streamed_ms(int eye) {
    if (eye != 0 && eye != 1) {
      return -1;
    }
    const int64_t first = g_eye_first_ns[eye].load(std::memory_order_relaxed);
    const int64_t last = g_eye_frame_ns[eye].load(std::memory_order_relaxed);
    return first == 0 || last == 0 ? -1 : (last - first) / 1000000;
  }

  int64_t capture_frame_age_ms(int eye) {
    if (eye != 0 && eye != 1) {
      return -1;
    }
    const int64_t t = g_eye_frame_ns[eye].load(std::memory_order_relaxed);
    return t == 0 ? -1 : (steady_ns() - t) / 1000000;
  }

  void reset_capture_frames() {
    g_eye_frame_ns[0].store(0);
    g_eye_frame_ns[1].store(0);
    g_eye_first_ns[0].store(0);
    g_eye_first_ns[1].store(0);
    std::lock_guard lk(g_eye_uuid_mtx);
    std::memset(g_eye_uuid, 0, sizeof(g_eye_uuid));
  }

  void note_capture_eye_uuid(int eye, const uint8_t uuid[16]) {
    if ((eye != 0 && eye != 1) || uuid == nullptr) {
      return;
    }
    std::lock_guard lk(g_eye_uuid_mtx);
    std::memcpy(g_eye_uuid[eye], uuid, 16);
  }

  bool capture_first_gpu_uuid(uint8_t out[16]) {
    if (out == nullptr) {
      return false;
    }
    std::lock_guard lk(g_eye_uuid_mtx);
    if (!non_zero_uuid(g_eye_uuid[0])) {
      return false;
    }
    std::memcpy(out, g_eye_uuid[0], 16);
    return true;
  }

  bool capture_second_gpu_uuid(uint8_t out[16]) {
    if (out == nullptr) {
      return false;
    }
    std::lock_guard lk(g_eye_uuid_mtx);
    if (!non_zero_uuid(g_eye_uuid[1])) {
      return false;
    }
    if (non_zero_uuid(g_eye_uuid[0]) && std::memcmp(g_eye_uuid[0], g_eye_uuid[1], 16) == 0) {
      return false;
    }
    std::memcpy(out, g_eye_uuid[1], 16);
    return true;
  }

  // ── §VR-COMPAT：任何模式的擷取幀（同 vr_linux_ipc.cpp）──────────────────────
  namespace {
    std::atomic<int64_t> g_any_first_ns {0};
    std::atomic<int64_t> g_any_last_ns {0};
    std::atomic<int64_t> g_pushed_first_ns {0};
    std::atomic<int64_t> g_pushed_last_ns {0};
    std::atomic<uint64_t> g_pushed_frames {0};
  }  // namespace

  void note_capture_any() {
    const int64_t now = steady_ns();
    int64_t zero = 0;
    g_any_first_ns.compare_exchange_strong(zero, now, std::memory_order_relaxed);
    g_any_last_ns.store(now, std::memory_order_relaxed);
  }

  int64_t capture_any_streamed_ms() {
    const int64_t first = g_any_first_ns.load(std::memory_order_relaxed);
    const int64_t last = g_any_last_ns.load(std::memory_order_relaxed);
    return first == 0 || last == 0 ? -1 : (last - first) / 1000000;
  }

  int64_t capture_any_frame_age_ms() {
    const int64_t t = g_any_last_ns.load(std::memory_order_relaxed);
    return t == 0 ? -1 : (steady_ns() - t) / 1000000;
  }

  void note_capture_pushed() {
    const int64_t now = steady_ns();
    int64_t zero = 0;
    g_pushed_first_ns.compare_exchange_strong(zero, now, std::memory_order_relaxed);
    g_pushed_frames.fetch_add(1, std::memory_order_relaxed);
    g_pushed_last_ns.store(now, std::memory_order_relaxed);
  }

  capture_pushed_stats_t capture_pushed_stats() {
    capture_pushed_stats_t s;
    const int64_t first = g_pushed_first_ns.load(std::memory_order_relaxed);
    const int64_t last = g_pushed_last_ns.load(std::memory_order_relaxed);
    s.frames = g_pushed_frames.load(std::memory_order_relaxed);
    s.span_ms = (first == 0 || last < first) ? -1 : (last - first) / 1000000;
    return s;
  }

  void reset_capture_any() {
    g_any_first_ns.store(0);
    g_any_last_ns.store(0);
    g_pushed_first_ns.store(0);
    g_pushed_last_ns.store(0);
    g_pushed_frames.store(0);
  }

}  // namespace platf::linux_vr
