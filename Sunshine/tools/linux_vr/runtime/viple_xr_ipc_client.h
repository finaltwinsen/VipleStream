// §VR-IPC runtime 端：連 server 的 abstract 控制 socket、拿場次參數與三個 memfd；給同一個行程裡的雙卡 layer 開一個擷取轉接。
// 協定在 ../common/viple_vr_ipc.h。連不上（server 不在場次、舊版 server）時呼叫端退回 $XDG_RUNTIME_DIR/viple-vr 路徑式。
// §VR-XR-PORT（2026-12-08）Windows：控制通道是 named pipe（viple_vr_ipc_win32.h），共享區是 server 複製進來的
// file mapping handle（tracking 只有讀權限）；路徑式退路是 plat::runtime_dir()。擷取轉接（CaptureRelay）只有 Linux 需要
// （Steam 容器看不到主機的路徑），Windows 不編譯它。
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
  #include <fcntl.h>
  #include <poll.h>
  #include <sys/mman.h>
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <sys/un.h>
  #include <time.h>
  #include <unistd.h>
#endif

#include "../common/viple_vr_ipc.h"
#include "viple_xr_log.h"
#include "viple_xr_platform.h"

namespace viple_xr {

  namespace ipcn = viple_vr_ipc;

  inline void ipc_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
  inline void ipc_logf(const char *fmt, ...) {
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    char line[700];
    snprintf(line, sizeof(line), "[VIPLE-XR-IPC] %s", buf);
    log_line(line);
  }

  enum class IpcResult {
    Connected,  ///< 連上、版本相同、拿到參數
    Unavailable,  ///< 沒有 server 在聽（不在場次、舊版 server）：退回路徑式
    Mismatch,  ///< 版本不同：明確失敗，不退回路徑式
  };

  struct IpcState {
    std::mutex m;
#if defined(_WIN32)
    ipcn::Conn conn;  ///< 控制連線（named pipe），連上之後保持開著
#else
    int fd = -1;  ///< 控制連線，連上之後保持開著
#endif
    bool connected = false;
    bool mismatch = false;
    std::string mismatch_text;
    ipcn::Session session {};
    void *region[ipcn::kRegionCount] = {nullptr, nullptr, nullptr};  ///< 對映後不 munmap（讀寫端拿到指標後不必上鎖）
    int64_t next_try_ns = 0;
    uint64_t attempts = 0;
  };

  inline IpcState &ipc_state() {
    static IpcState s;
    return s;
  }

  inline int64_t ipc_mono_ns() {
    return plat::mono_ns();
  }

  inline uint32_t ipc_env_appid() {
    // 只拿來辨識行程（Steam 開的遊戲整棵行程都有），不是設定
    const char *v = getenv("SteamAppId");
    return v ? (uint32_t) strtoul(v, nullptr, 10) : 0u;
  }

  inline const char *ipc_build() {
#ifdef VIPLE_BUILD_VERSION
    return VIPLE_BUILD_VERSION;
#else
    return "";
#endif
  }

  /// 試著連 server。已經連上就直接回 Connected；版本不符過一次就一直回 Mismatch。
  /// force=false 時最多每 500 ms 真的試一次（xrGetSystem 可能被連續呼叫）。
  inline IpcResult ipc_connect(const char *why, bool force = false) {
    IpcState &st = ipc_state();
    std::lock_guard lk(st.m);
    if (st.connected) return IpcResult::Connected;
    if (st.mismatch) return IpcResult::Mismatch;
    const int64_t now = ipc_mono_ns();
    if (!force && now < st.next_try_ns) return IpcResult::Unavailable;
    st.next_try_ns = now + 500000000ll;
    st.attempts++;
#if defined(_WIN32)
    // Windows：\\.\pipe\viplestream-vr-<登入工作階段>。connect_pipe 核對 pipe 的擁有者（SYSTEM／Administrators／自己）
    const std::string name = ipcn::control_name(ipcn::current_session_id());
    std::string err;
    ipcn::Conn conn;
    if (!ipcn::connect_pipe(name, conn, 200, &err)) {
      if (st.attempts <= 3) ipc_logf("%s: control pipe %s not available (%s); using %s", why, name.c_str(), err.c_str(), plat::runtime_dir().c_str());
      return IpcResult::Unavailable;
    }
    ipcn::Hello hello = ipcn::make_hello(ipcn::Role::Runtime, plat::process_id(), ipc_env_appid(), ipc_build());
    ipcn::HandshakeResult r = ipcn::handshake(conn, hello, 2000);
    if (!r.ok) {
      ipcn::close_conn(conn);
      if (r.version_mismatch) {
        st.mismatch = true;
        st.mismatch_text = r.error;
        ipc_logf("ERROR: %s: %s -- the server and this runtime come from different VipleStream builds; refusing to run", why, r.error.c_str());
        return IpcResult::Mismatch;
      }
      ipc_logf("%s: handshake with pipe %s failed: %s", why, name.c_str(), r.error.c_str());
      return IpcResult::Unavailable;
    }
    // server 複製進來的 file mapping handle → 對映。tracking 只讀（server 複製時只給 FILE_MAP_READ）；stamp、haptic 可寫。
    // 對映之後 handle 就可以關（view 會把 mapping 留著）。
    void *maps[ipcn::kRegionCount] = {nullptr, nullptr, nullptr};
    bool ok = true;
    for (uint32_t i = 0; i < ipcn::kRegionCount; i++) {
      const ipcn::PlatformHandle h = r.region_fd[i];
      if (!ipcn::platform_handle_valid(h)) {
        ok = false;
        continue;
      }
      void *p = ipcn::region_map(h, ipcn::kRegionBytes, i != ipcn::kRegionTracking);
      if (!p) {
        ipc_logf("%s: MapViewOfFile region %u failed: %s", why, i, ipcn::last_error_str().c_str());
        ok = false;
      } else {
        maps[i] = p;
      }
      ipcn::close_handle(h);
    }
    if (!ok) {
      for (void *p : maps) ipcn::region_unmap(p);
      ipcn::close_conn(conn);
      ipc_logf("%s: server sent incomplete regions (mask=0x%x); using %s", why, r.session.region_mask, plat::runtime_dir().c_str());
      return IpcResult::Unavailable;
    }
    // tracking 必須是唯讀對映（server 給的 handle 只有讀權限；這裡實際查一次頁面保護並記 log）
    MEMORY_BASIC_INFORMATION mbi {};
    const bool tracking_ro = VirtualQuery(maps[ipcn::kRegionTracking], &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.Protect == PAGE_READONLY;
    st.conn = conn;
    st.session = r.session;
    for (uint32_t i = 0; i < ipcn::kRegionCount; i++) st.region[i] = maps[i];
    st.connected = true;
    ipc_logf("%s: connected pipe %s gen=%u server_pid=%u build=%s eye=%ux%u hz=%.3f layer_mode=%u layer_capture=%u capture=%s tracking=%s",
      why, name.c_str(), r.session.generation, r.session.server_pid, ipcn::field_str(r.session.build, sizeof(r.session.build)).c_str(),
      r.session.eye_width, r.session.eye_height, r.session.hz_milli / 1000.0, r.session.layer_mode,
      (r.session.flags & ipcn::kSessionLayerCapture) ? 1u : 0u, ipcn::field_str(r.session.capture_name, sizeof(r.session.capture_name)).c_str(),
      tracking_ro ? "read-only" : "WRITABLE(unexpected)");
    return IpcResult::Connected;
#else
    const std::string name = ipcn::control_name(getuid());
    std::string err;
    const int fd = ipcn::connect_abstract(name, getuid(), &err);
    if (fd < 0) {
      if (st.attempts <= 3) ipc_logf("%s: control @%s not available (%s); using $XDG_RUNTIME_DIR/viple-vr", why, name.c_str(), err.c_str());
      return IpcResult::Unavailable;
    }
    ipcn::Hello hello = ipcn::make_hello(ipcn::Role::Runtime, (uint32_t) getpid(), ipc_env_appid(), ipc_build());
    // Proton 的 steam.exe 等輔助程式也會開 OpenXR instance：標出來，server 不把它當成「遊戲接上了」
    const std::string comm = ipcn::self_comm();
    if (ipcn::is_wine_helper_comm(comm.c_str())) hello.flags |= ipcn::kHelloHelperProcess;
    ipcn::HandshakeResult r = ipcn::handshake(fd, hello, 2000);
    if (!r.ok) {
      ::close(fd);
      if (r.version_mismatch) {
        st.mismatch = true;
        st.mismatch_text = r.error;
        ipc_logf("ERROR: %s: %s -- the server and this runtime come from different VipleStream builds; refusing to run", why, r.error.c_str());
        return IpcResult::Mismatch;
      }
      ipc_logf("%s: handshake with @%s failed: %s", why, name.c_str(), r.error.c_str());
      return IpcResult::Unavailable;
    }
    // memfd → 對映。tracking 只讀（server 寫）；stamp、haptic 可寫（我們寫）
    void *maps[ipcn::kRegionCount] = {nullptr, nullptr, nullptr};
    bool ok = true;
    for (uint32_t i = 0; i < ipcn::kRegionCount; i++) {
      const int rfd = r.region_fd[i];
      if (rfd < 0) {
        ok = false;
        continue;
      }
      struct stat sb {};
      if (fstat(rfd, &sb) != 0 || (size_t) sb.st_size < ipcn::kRegionBytes) {
        ok = false;
      } else {
        const int prot = i == ipcn::kRegionTracking ? PROT_READ : (PROT_READ | PROT_WRITE);
        void *p = mmap(nullptr, ipcn::kRegionBytes, prot, MAP_SHARED, rfd, 0);
        if (p == MAP_FAILED) {
          ipc_logf("%s: mmap region %u failed: %s", why, i, strerror(errno));
          ok = false;
        } else {
          maps[i] = p;
        }
      }
      ::close(rfd);
    }
    if (!ok) {
      for (void *p : maps) {
        if (p) munmap(p, ipcn::kRegionBytes);
      }
      ::close(fd);
      ipc_logf("%s: server sent incomplete regions (mask=0x%x); using $XDG_RUNTIME_DIR/viple-vr", why, r.session.region_mask);
      return IpcResult::Unavailable;
    }
    st.fd = fd;
    st.session = r.session;
    for (uint32_t i = 0; i < ipcn::kRegionCount; i++) st.region[i] = maps[i];
    st.connected = true;
    ipc_logf("%s: connected @%s gen=%u server_pid=%u build=%s eye=%ux%u hz=%.3f layer_mode=%u layer_capture=%u capture=@%s",
      why, name.c_str(), r.session.generation, r.session.server_pid, ipcn::field_str(r.session.build, sizeof(r.session.build)).c_str(),
      r.session.eye_width, r.session.eye_height, r.session.hz_milli / 1000.0, r.session.layer_mode,
      (r.session.flags & ipcn::kSessionLayerCapture) ? 1u : 0u, ipcn::field_str(r.session.capture_name, sizeof(r.session.capture_name)).c_str());
    return IpcResult::Connected;
#endif
  }

  inline bool ipc_connected() {
    IpcState &st = ipc_state();
    std::lock_guard lk(st.m);
    return st.connected;
  }

  /// 控制連線被 server 收掉了（場次結束 disarm、server 重啟）就當作沒連上，下一次 ipc_connect 重連拿新的參數。
  /// 舊的對映不 munmap（別的執行緒可能還拿著指標）。
  inline void ipc_drop_if_closed() {
    IpcState &st = ipc_state();
    std::lock_guard lk(st.m);
    if (!st.connected) return;
#if defined(_WIN32)
    // server 收掉 pipe 之後 PeekNamedPipe 回 ERROR_BROKEN_PIPE（還連著時不會阻塞，也不會讀走資料）
    DWORD avail = 0;
    if (PeekNamedPipe(st.conn.pipe, nullptr, 0, nullptr, &avail, nullptr)) return;
    const DWORD e = GetLastError();
    if (e != ERROR_BROKEN_PIPE && e != ERROR_PIPE_NOT_CONNECTED && e != ERROR_NO_DATA && e != ERROR_INVALID_HANDLE) return;
    ipcn::close_conn(st.conn);
#else
    pollfd p {st.fd, POLLIN | POLLRDHUP, 0};
    if (poll(&p, 1, 0) <= 0) return;
    if (!(p.revents & (POLLHUP | POLLRDHUP | POLLERR | POLLNVAL))) return;
    ::close(st.fd);
    st.fd = -1;
#endif
    st.connected = false;
    st.next_try_ns = 0;
    st.attempts = 0;
    ipc_logf("control connection closed by the server (gen=%u); will reconnect", st.session.generation);
  }

  /// 連上之後的共享區（沒連上回 nullptr）
  inline void *ipc_region_ptr(uint32_t region) {
    IpcState &st = ipc_state();
    std::lock_guard lk(st.m);
    return st.connected && region < ipcn::kRegionCount ? st.region[region] : nullptr;
  }

  inline ipcn::Session ipc_session() {
    IpcState &st = ipc_state();
    std::lock_guard lk(st.m);
    return st.session;
  }

#if !defined(_WIN32)
  // ── 擷取轉接（給同一個行程裡、只認得路徑式 capture.sock 的雙卡 layer）──
  //
  // Steam 容器裡 $XDG_RUNTIME_DIR 是私有的，layer 照舊連 $XDG_RUNTIME_DIR/viple-vr/capture.sock 會連不到 server。
  // 那個路徑沒有人在聽時，runtime 在那裡聽，把每條連線原樣（含 SCM_RIGHTS 的 fd）轉到 server 的 abstract 擷取 socket。
  // 路徑上已經有活的 server（不在容器裡、server 正在擷取）就不動它。layer 改用 viple_vr_layer_info() 的 capture_name
  // 直接連 abstract 之後，這個轉接就不需要了。
  class CaptureRelay {
  public:
    /// 只會成功一次（之後的呼叫直接回 true）；之後行程結束前都在。
    bool start(const std::string &path, const std::string &target) {
      std::lock_guard lk(m_);
      if (started_) return true;
      if (path.empty() || target.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return false;
      struct stat sb {};
      if (lstat(path.c_str(), &sb) == 0) {
        if (!S_ISSOCK(sb.st_mode)) {
          ipc_logf("capture relay: %s exists and is not a socket; not touching it", path.c_str());
          return false;
        }
        const int probe = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        sockaddr_un a {};
        a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", path.c_str());
        const bool live = probe >= 0 && connect(probe, (sockaddr *) &a, sizeof(a)) == 0;
        const int e = errno;
        if (probe >= 0) ::close(probe);
        if (live) return false;  // 真的 server 在聽：不需要轉接
        if (e != ECONNREFUSED) return false;
        unlink(path.c_str());  // 上一個行程留下、已經沒人聽的 socket 檔
      }
      const std::string dir = path.substr(0, path.rfind('/'));
      mkdir(dir.c_str(), 0700);
      const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
      if (fd < 0) return false;
      sockaddr_un a {};
      a.sun_family = AF_UNIX;
      snprintf(a.sun_path, sizeof(a.sun_path), "%s", path.c_str());
      if (bind(fd, (sockaddr *) &a, sizeof(a)) != 0 || listen(fd, 4) != 0) {
        ipc_logf("capture relay: cannot listen on %s: %s", path.c_str(), strerror(errno));
        ::close(fd);
        return false;
      }
      chmod(path.c_str(), 0600);
      listen_fd_ = fd;
      target_ = target;
      started_ = true;
      std::thread([this] { run(); }).detach();
      ipc_logf("capture relay: %s -> @%s (for a layer that only knows the path)", path.c_str(), target.c_str());
      return true;
    }

  private:
    struct Pair {
      int a = -1;  ///< 本行程的 layer 那一端
      int b = -1;  ///< server 那一端
    };

    // 轉一則訊息（含 fd）。回 false＝這一對該收掉
    static bool forward(int from, int to) {
      alignas(8) unsigned char buf[4096];
      int fds[8];
      int nfds = 0;
      const ssize_t n = ipcn::recv_msg(from, buf, sizeof(buf), fds, 8, &nfds, -1);
      if (n <= 0) {
        for (int i = 0; i < nfds; i++) ::close(fds[i]);
        return n < 0 && (errno == EAGAIN || errno == EINTR);
      }
      const bool ok = ipcn::send_msg(to, buf, (size_t) n, fds, nfds);
      for (int i = 0; i < nfds; i++) ::close(fds[i]);
      return ok;
    }

    void run() {
      std::vector<Pair> pairs;
      std::vector<pollfd> pfds;
      for (;;) {
        pfds.clear();
        pfds.push_back({listen_fd_, POLLIN, 0});
        for (const Pair &p : pairs) {
          pfds.push_back({p.a, POLLIN, 0});
          pfds.push_back({p.b, POLLIN, 0});
        }
        if (poll(pfds.data(), (nfds_t) pfds.size(), -1) < 0) {
          if (errno == EINTR) continue;
          return;
        }
        for (size_t k = pairs.size(); k-- > 0;) {
          const short ra = pfds[1 + 2 * k].revents, rb = pfds[2 + 2 * k].revents;
          bool keep = true;
          if (keep && ra) keep = !(ra & POLLNVAL) && forward(pairs[k].a, pairs[k].b);
          if (keep && rb) keep = !(rb & POLLNVAL) && forward(pairs[k].b, pairs[k].a);
          if (!keep) {
            ::close(pairs[k].a);
            ::close(pairs[k].b);
            pairs.erase(pairs.begin() + (std::ptrdiff_t) k);
            ipc_logf("capture relay: a connection closed (%zu left)", pairs.size());
          }
        }
        if (pfds[0].revents & POLLIN) {
          const int c = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
          if (c < 0) continue;
          if (ipcn::peer_uid(c) != getuid() || pairs.size() >= 8) {
            ::close(c);
            continue;
          }
          std::string err;
          const int s = ipcn::connect_abstract(target_, getuid(), &err);
          if (s < 0) {
            ipc_logf("capture relay: server @%s not reachable (%s); dropping the local connection", target_.c_str(), err.c_str());
            ::close(c);
            continue;
          }
          pairs.push_back({c, s});
          ipc_logf("capture relay: connected a local capture to @%s (%zu active)", target_.c_str(), pairs.size());
        }
      }
    }

    std::mutex m_;
    bool started_ = false;
    int listen_fd_ = -1;
    std::string target_;
  };

  inline CaptureRelay &capture_relay() {
    static CaptureRelay *r = new CaptureRelay();  // 不解構：轉接執行緒到行程結束都在用它
    return *r;
  }
#endif  // !_WIN32（擷取轉接只有 Linux 需要）

}  // namespace viple_xr
