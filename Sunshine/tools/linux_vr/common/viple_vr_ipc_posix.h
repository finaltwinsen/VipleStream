// §VR-IPC（2026-12-07）控制通道的 Linux／POSIX 傳輸（§VR-IPC-PORT 2026-12-08 從 viple_vr_ipc.h 拆出，程式逐行照搬、行為不變）。
// 線上格式在 viple_vr_ipc_proto.h；這份是 abstract AF_UNIX socket、SCM_RIGHTS、SO_PEERCRED、dl_iterate_phdr 這些 POSIX 部分。
// Windows 的對應在 viple_vr_ipc_win32.h。呼叫端照舊 include viple_vr_ipc.h（依平台挑傳輸）。
#pragma once

#include "viple_vr_ipc_proto.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <strings.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

namespace viple_vr_ipc {

  // ── 名稱 ────────────────────────────────────────────────────────────

  inline std::string control_name(uid_t uid) {
    return std::string(kNamePrefix) + std::to_string((unsigned long) uid);
  }

  inline std::string capture_name(uid_t uid) {
    return control_name(uid) + kCaptureSuffix;
  }

  /// abstract 位址：sun_path[0] = '\0'，後面接名稱（不含結尾 '\0'）。回傳要給 bind／connect 的長度；名稱太長回 0。
  inline socklen_t make_abstract_addr(const std::string &name, sockaddr_un &addr) {
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (name.empty() || name.size() + 1 > sizeof(addr.sun_path)) return 0;
    std::memcpy(addr.sun_path + 1, name.data(), name.size());
    return (socklen_t) (offsetof(sockaddr_un, sun_path) + 1 + name.size());
  }

  // ── Wine／Proton 的輔助程式（runtime 與 layer 共用）─────────────────────

  /// 這個行程名稱（/proc/self/comm，最多 15 字元）是不是 Wine／Proton 的輔助程式
  inline bool is_wine_helper_comm(const char *comm) {
    static const char *const kHelpers[] = {"explorer.exe", "xalia.exe", "steam.exe", "services.exe", "winedevice.exe", "plugplay.exe",
      "svchost.exe", "rpcss.exe", "tabtip.exe", "conhost.exe", "wineboot.exe", "start.exe", "rundll32.exe", "winemenubuilder.exe",
      "wineserver", "pressure-vessel-wrap", "steam-runtime-launcher-service"};
    if (!comm) return false;
    // §REVIEW-1215 R030：/proc/self/comm 最多 15 字元，比對前先把清單項目截成 15 字元
    for (const char *h : kHelpers) {
      const size_t hlen = std::strlen(h);
      const size_t lim = hlen > 15 ? 15 : hlen;
      if (::strncasecmp(comm, h, lim) == 0 && comm[lim] == '\0') return true;
    }
    return false;
  }

  /// /proc/self/comm（去掉結尾換行）；讀不到回空字串
  inline std::string self_comm() {
    char buf[64] = {};
    const int fd = ::open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    std::string s(buf, n > 0 ? (size_t) n : 0);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
  }

  // ── socket 小工具 ─────────────────────────────────────────────────

  /// 對方的 uid（SO_PEERCRED）；拿不到回 (uid_t) -1
  inline uid_t peer_uid(int fd, pid_t *pid = nullptr) {
    ucred cr {};
    socklen_t len = sizeof(cr);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 || len != sizeof(cr)) return (uid_t) -1;
    if (pid) *pid = cr.pid;
    return cr.uid;
  }

  /// 連 abstract socket，並核對對方 uid＝expect_uid（別的帳號先佔了這個名稱時拒絕）。失敗回 -1，*err 放原因。
  inline int connect_abstract(const std::string &name, uid_t expect_uid, std::string *err = nullptr) {
    sockaddr_un addr;
    const socklen_t len = make_abstract_addr(name, addr);
    if (len == 0) {
      if (err) *err = "name too long";
      return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      if (err) *err = std::string("socket: ") + std::strerror(errno);
      return -1;
    }
    if (::connect(fd, (const sockaddr *) &addr, len) != 0) {
      if (err) *err = std::string("connect: ") + std::strerror(errno);
      ::close(fd);
      return -1;
    }
    const uid_t peer = peer_uid(fd);
    if (peer != expect_uid) {
      if (err) *err = "peer uid " + std::to_string((long) (int) peer) + " is not " + std::to_string((unsigned long) expect_uid);
      ::close(fd);
      return -1;
    }
    return fd;
  }

  /// 一則訊息＋最多 nfds 個 fd。成功回 true。
  inline bool send_msg(int fd, const void *bytes, size_t size, const int *fds, int nfds) {
    iovec iov {const_cast<void *>(bytes), size};
    msghdr mh {};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * 8)];
    std::memset(ctrl, 0, sizeof(ctrl));
    if (nfds > 0) {
      if (nfds > 8) return false;
      mh.msg_control = ctrl;
      mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t) nfds);
      cmsghdr *cm = CMSG_FIRSTHDR(&mh);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t) nfds);
      std::memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t) nfds);
    }
    ssize_t n;
    do {
      n = ::sendmsg(fd, &mh, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t) size;
  }

  /// 等最多 timeout_ms 收一則訊息（含 SCM_RIGHTS）。回傳 bytes（0＝對方關閉、-1＝錯誤或逾時，errno＝ETIMEDOUT）。
  /// 收到的 fd 一律 CLOEXEC，放進 fds（最多 maxfds 個；多出來的直接關掉），*nfds＝實際個數。
  inline ssize_t recv_msg(int fd, void *buf, size_t cap, int *fds, int maxfds, int *nfds, int timeout_ms) {
    if (nfds) *nfds = 0;
    if (timeout_ms >= 0) {
      pollfd p {fd, POLLIN, 0};
      int r;
      do {
        r = ::poll(&p, 1, timeout_ms);
      } while (r < 0 && errno == EINTR);
      if (r == 0) {
        errno = ETIMEDOUT;
        return -1;
      }
      if (r < 0) return -1;
    }
    iovec iov {buf, cap};
    msghdr mh {};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * 8)];
    std::memset(ctrl, 0, sizeof(ctrl));
    mh.msg_control = ctrl;
    mh.msg_controllen = sizeof(ctrl);
    ssize_t n;
    do {
      n = ::recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    for (cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
      if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
      const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const int *raw = (const int *) CMSG_DATA(cm);
      for (size_t i = 0; i < count; i++) {
        int rfd;
        std::memcpy(&rfd, raw + i, sizeof(int));
        if (fds && nfds && *nfds < maxfds) fds[(*nfds)++] = rfd;
        else ::close(rfd);
      }
    }
    // §REVIEW-1215 R030：同類補修，控制資料（SCM_RIGHTS）被截斷時也整則丟棄並關掉已收的 fd
    if (n > 0 && (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
      errno = EMSGSIZE;
      if (fds && nfds) {
        for (int i = 0; i < *nfds; i++) ::close(fds[i]);
        *nfds = 0;
      }
      return -1;
    }
    return n;
  }

  // ── client 端握手（runtime、layer、工具共用）─────────────────────────

  struct HandshakeResult {
    bool ok = false;
    bool version_mismatch = false;  ///< 明確的不相容（兩邊任一方看到 version 不同）
    uint16_t peer_version = 0;
    std::string error;
    Session session {};
    int region_fd[kRegionCount] = {-1, -1, -1};  ///< 呼叫端擁有；沒有帶的是 -1
    std::string layer_profile;  ///< Session 有 kSessionLayerProfile 時收到的 KEY=VALUE 文字
  };

  /// 已連上的 fd 上送 Hello、收 Session 與 region fd。timeout_ms 是等 Session 的上限。
  inline HandshakeResult handshake(int fd, const Hello &hello, int timeout_ms = 2000) {
    HandshakeResult r;
    if (!send_msg(fd, &hello, sizeof(hello), nullptr, 0)) {
      r.error = std::string("send hello: ") + std::strerror(errno);
      return r;
    }
    alignas(8) unsigned char buf[512];
    int fds[8];
    int nfds = 0;
    const ssize_t n = recv_msg(fd, buf, sizeof(buf), fds, 8, &nfds, timeout_ms);
    if (n <= 0) {
      r.error = n == 0 ? "server closed the connection" : std::string("recv session: ") + std::strerror(errno);
      return r;
    }
    auto close_all = [&] {
      for (int i = 0; i < nfds; i++) ::close(fds[i]);
      nfds = 0;
    };
    const Decode d = decode_session(buf, (size_t) n, r.session, &r.peer_version);
    if (d == Decode::VersionMismatch) {
      close_all();
      r.version_mismatch = true;
      r.error = "server ipc version " + std::to_string(r.peer_version) + ", ours " + std::to_string(kVersion);
      return r;
    }
    if (d != Decode::Ok) {
      close_all();
      r.error = std::string("bad session message: ") + decode_name(d);
      return r;
    }
    if (r.session.status == (uint32_t) Status::VersionMismatch) {
      close_all();
      r.version_mismatch = true;
      r.error = "server rejected our ipc version " + std::to_string(kVersion);
      return r;
    }
    if (r.session.status != (uint32_t) Status::Ok) {
      close_all();
      r.error = "server status " + std::to_string(r.session.status);
      return r;
    }
    if (popcount_mask(r.session.region_mask) != nfds) {
      close_all();
      r.error = "region fd count " + std::to_string(nfds) + " does not match mask " + std::to_string(r.session.region_mask);
      return r;
    }
    int k = 0;
    for (uint32_t i = 0; i < kRegionCount; i++) {
      if (r.session.region_mask & (1u << i)) r.region_fd[i] = fds[k++];
    }
    if (r.session.flags & kSessionLayerProfile) {
      alignas(8) unsigned char pbuf[sizeof(LayerProfile) + 16];
      int pfds[8];
      int npfds = 0;
      const ssize_t pn = recv_msg(fd, pbuf, sizeof(pbuf), pfds, 8, &npfds, timeout_ms);
      for (int i = 0; i < npfds; i++) ::close(pfds[i]);
      const Decode pd = pn > 0 ? decode_layer_profile(pbuf, (size_t) pn, r.layer_profile) : Decode::TooShort;
      if (pd != Decode::Ok) {
        for (int &f : r.region_fd) {
          if (f >= 0) ::close(f);
          f = -1;
        }
        r.error = pn <= 0 ? std::string("recv layer profile: ") + (pn == 0 ? "server closed the connection" : std::strerror(errno))
                          : std::string("bad layer profile: ") + decode_name(pd);
        return r;
      }
    }
    r.ok = true;
    return r;
  }

  inline constexpr const char *kRuntimeSoname = "libviple_openxr.so";

  /// layer 用：找同一個行程裡已載入的 runtime，取它的查詢函式。沒載入回 false（不會因此把 runtime 載進來）。
  inline bool find_runtime_entry(LayerInfoFn *info, LayerReportFn *report) {
    struct Ctx {
      std::string path;
    } ctx;
    dl_iterate_phdr(
      [](dl_phdr_info *pi, size_t, void *p) -> int {
        const char *name = pi->dlpi_name ? pi->dlpi_name : "";
        const char *slash = std::strrchr(name, '/');
        const char *base = slash ? slash + 1 : name;
        if (std::strcmp(base, kRuntimeSoname) != 0) return 0;
        static_cast<Ctx *>(p)->path = name;
        return 1;
      },
      &ctx);
    if (ctx.path.empty()) return false;
    void *h = dlopen(ctx.path.c_str(), RTLD_NOW | RTLD_NOLOAD | RTLD_LOCAL);
    if (!h) return false;
    // 不 dlclose：runtime 由 OpenXR loader 管，這裡只多一個參照，行程結束前都不會卸載
    if (info) *info = (LayerInfoFn) dlsym(h, "viple_vr_layer_info");
    if (report) *report = (LayerReportFn) dlsym(h, "viple_vr_layer_report");
    return info ? *info != nullptr : true;
  }

  // ── runtime 問同一個行程裡的雙卡 layer ──────────────────────────────
  //
  // layer 匯出 C 函式 `uint32_t viple_dualgpu_layer_state(void)`（LayerState）：Unknown＝應用程式的 VkDevice 還沒建、
  // DualReady＝分眼設定成立而且找到第二張卡、DualDeclined＝不分眼（server 說直通、沒有分眼設定、只看到一張卡）。
  // runtime 在 xrCreateSession 問一次（遊戲的 VkDevice 一定已經建好），比 layer 主動回報可靠：layer 的 vkCreateDevice
  // 常常早於 OpenXR runtime 被載入。

  inline constexpr const char *kLayerSonamePrefix = "libVkLayer_viple_dualgpu";
  using DualLayerStateFn = uint32_t (*)();

  namespace posix_detail {
    /// 這個行程裡已載入的雙卡 layer（不會因此載入它）。*loaded＝有沒有；回 handle 或 nullptr
    inline void *dual_layer_handle(bool *loaded) {
      struct Ctx {
        std::string path;
      } ctx;
      dl_iterate_phdr(
        [](dl_phdr_info *pi, size_t, void *p) -> int {
          const char *name = pi->dlpi_name ? pi->dlpi_name : "";
          const char *slash = std::strrchr(name, '/');
          if (std::strncmp(slash ? slash + 1 : name, kLayerSonamePrefix, std::strlen(kLayerSonamePrefix)) != 0) return 0;
          static_cast<Ctx *>(p)->path = name;
          return 1;
        },
        &ctx);
      *loaded = !ctx.path.empty();
      // 不 dlclose：layer 由 Vulkan loader 管
      return *loaded ? dlopen(ctx.path.c_str(), RTLD_NOW | RTLD_NOLOAD | RTLD_LOCAL) : nullptr;
    }
  }  // namespace posix_detail

  /// 雙卡 layer 有沒有載入這個行程；有的話 *state 放它回報的 LayerState（舊版 layer 沒有匯出查詢函式＝Unknown）
  inline bool query_dual_layer(uint32_t *state) {
    if (state) *state = (uint32_t) LayerState::Unknown;
    bool loaded = false;
    if (void *h = posix_detail::dual_layer_handle(&loaded)) {
      auto fn = (DualLayerStateFn) dlsym(h, "viple_dualgpu_layer_state");
      if (fn && state) *state = fn();
    }
    return loaded;
  }

  /// runtime 匯出的其他函式（§DUAL-SWAP-EYES；對應 find_dual_layer_export）；沒載入或舊版 runtime 沒有＝nullptr
  inline void *find_runtime_export(const char *name) {
    struct Ctx {
      std::string path;
    } ctx;
    dl_iterate_phdr(
      [](dl_phdr_info *pi, size_t, void *p) -> int {
        const char *name = pi->dlpi_name ? pi->dlpi_name : "";
        const char *slash = std::strrchr(name, '/');
        const char *base = slash ? slash + 1 : name;
        if (std::strcmp(base, kRuntimeSoname) != 0) return 0;
        static_cast<Ctx *>(p)->path = name;
        return 1;
      },
      &ctx);
    if (ctx.path.empty()) return nullptr;
    void *h = dlopen(ctx.path.c_str(), RTLD_NOW | RTLD_NOLOAD | RTLD_LOCAL);
    return h ? dlsym(h, name) : nullptr;
  }

  /// 雙卡 layer 匯出的其他函式（§XR-QUAD）；沒載入或舊版 layer 沒有＝nullptr。每次都多一個參照：找到之後自己留著
  inline void *find_dual_layer_export(const char *name) {
    bool loaded = false;
    void *h = posix_detail::dual_layer_handle(&loaded);
    return h ? dlsym(h, name) : nullptr;
  }

  // ── §VR-IPC-PORT 傳輸中立的小工具（新增，原本的程式沒有用到）────────────────

  /// 關一個收到的 PlatformHandle（fd）；無效值不動
  inline void close_handle(PlatformHandle h) {
    if (h >= 0) ::close(h);
  }

}  // namespace viple_vr_ipc
