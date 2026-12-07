// §VR-IPC（2026-12-07）server ↔ 遊戲行程（OpenXR runtime、雙卡 Vulkan layer）的控制通道。
// server、runtime、layer、單元測試都 include 這一份；只用 C++17 標準函式庫與 POSIX，不依賴 Boost、Vulkan、OpenXR。
//
// 為什麼要有：Steam 開的遊戲跑在 pressure-vessel 容器（SteamLinuxRuntime_4）裡，容器的 /run/user/<uid> 是私有的 tmpfs，
// 看不到 server 的 $XDG_RUNTIME_DIR/viple-vr（capture.sock、tracking、stamp、haptic、runtime.conf），環境變數也傳不進去；
// 但容器和主機共用網路命名空間，abstract Unix socket 看得到（B0 實測，temp 筆記不入 repo）。
//
// 傳輸：AF_UNIX SOCK_SEQPACKET、abstract 名稱（sun_path[0] == '\0'）：
//   控制  "viplestream-vr-<uid>"      server 只在 VR 場次 ACTIVE 期間聽（armed）；不在場次時連不上＝runtime 退回路徑式
//   擷取  "viplestream-vr-<uid>-cap"  VXR1 擷取協定（viple_xr_proto.h），跟 $XDG_RUNTIME_DIR/viple-vr/capture.sock 同一個 server、同一套訊息
// abstract socket 沒有檔案權限可擋：兩邊都要用 SO_PEERCRED 核對對方的 uid＝自己的 uid（connect_abstract()／peer_uid()）。
//
// 握手（每則訊息一個 packet，主機位元組序；兩端在同一台機器）：
//   遊戲行程 → server：Hello{role, pid, SteamAppId, build}
//   server → 遊戲行程：Session{status, 場次參數, layer 模式, region_mask} ＋ SCM_RIGHTS 帶 region_mask 裡每個 region 的 memfd（照編號由小到大）
//   （只給 layer／工具）Session.flags 有 kSessionLayerProfile 時，緊接著再送一則 LayerProfile：這一場這款遊戲的 layer 設定
//   （每行 KEY=VALUE，鍵名就是開發用的 VIPLE_MIRROR_* 環境變數名稱）。舊版 layer 不認得這個旗標，不讀第二則也不受影響。
//   之後連線保持開著（server 以此知道 runtime 還活著）。layer 之後在同一條連線上送 LayerReport（中途停分眼，§VR-DUALGPU B5）。
// 誰是這一場的遊戲：場次期間 layer 以 implicit layer 載進使用者每一個 Vulkan 程式。Session.steam_appid 不是 0 時，
//   Hello.steam_appid 對不上的 layer 一律拿到 layer_mode=Off（直通、不建第二張卡）。
// 版本：Header 的 magic、version 兩欄永遠不搬家。version 不同＝不相容：server 回 status=VersionMismatch（不帶 fd）並記 log，
// runtime 看到也記 log 並讓 xrCreateInstance／xrGetSystem 明確失敗（不默默退回路徑式，免得接上別的 server 的檔案）。
//
// memfd（每個 4096 bytes、版面在 runtime/viple_xr_track.h；server 整個行程只建一次，每場、每個連線都給同一組）：
//   region 0 tracking  server 寫、runtime 讀（seqlock）。server 加了 F_SEAL_FUTURE_WRITE：對方只能唯讀對映
//   region 1 stamp     runtime 寫、server 讀（seqlock）
//   region 2 haptic    runtime 寫、server 讀（單寫單讀的環）
// 三個都封了 F_SEAL_SHRINK／F_SEAL_GROW：對方縮小檔案會讓 server 讀到 SIGBUS，封住就不可能。
// eye_state（runtime 寫、layer 讀）不在這裡：runtime 和 layer 在同一個行程（同一個容器），照舊用 runtime 自己的
// $XDG_RUNTIME_DIR/viple-vr/eye_state，另外經 viple_vr_layer_info() 給指標（見下方 LayerInfo）。
#pragma once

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

  inline constexpr uint32_t kMagic = 0x43504956u;  // 'VIPC'
  /// 任何不相容的改動加一。runtime、layer、server 由同一個安裝包帶來，正常永遠相同。
  inline constexpr uint16_t kVersion = 1;

  inline constexpr const char *kNamePrefix = "viplestream-vr-";
  inline constexpr const char *kCaptureSuffix = "-cap";

  enum class MsgType : uint16_t {
    Hello = 1,
    Session = 2,
    LayerProfile = 3,  ///< server → layer：Session 之後，flags 有 kSessionLayerProfile 才送
    /// layer → server（握手之後、同一條連線）：分眼狀態改變。§VR-DUALGPU B5 目前只送 DualDegraded（中途停分眼）。
    /// 舊版 server 收到只記一行 log，不影響連線
    LayerReport = 4,
  };

  /// LayerReport.reason：layer 為什麼中途停分眼（server 記進失敗紀錄、client 顯示原因）
  enum class DegradeReason : uint32_t {
    Unknown = 0,
    Unsupported = 1,  ///< 遊戲用到第二張卡做不到一致結果的功能（例：結果給 GPU 用的 query、指定映射位址）
    AddressDiffers = 2,  ///< 兩張卡的記憶體位址（buffer device address）不同
    StereoUnknown = 3,  ///< 立體繪圖認不出來（保留：目前認不出時兩張卡都畫，不停分眼）
    VerifyMismatch = 4,  ///< 線上逐像素核對不符（保留：線上核對還沒做）
    DevInjected = 5,  ///< 開發用的故障注入（VIPLE_MIRROR_DEV_FAULT=degrade:<秒>）
  };

  inline const char *degrade_reason_name(uint32_t r) {
    switch ((DegradeReason) r) {
      case DegradeReason::Unsupported: return "unsupported feature";
      case DegradeReason::AddressDiffers: return "memory addresses differ between the GPUs";
      case DegradeReason::StereoUnknown: return "stereo rendering not recognised";
      case DegradeReason::VerifyMismatch: return "pixel check mismatch";
      case DegradeReason::DevInjected: return "development fault injection";
      default: return "unknown";
    }
  }

  enum class Role : uint32_t {
    Runtime = 1,  ///< libviple_openxr.so：拿場次參數＋三個 region
    Layer = 2,  ///< 雙卡 Vulkan layer：只拿場次參數（region_mask 為 0）
    Tool = 3,  ///< 測試／診斷工具：同 Layer
  };

  enum class Status : uint32_t {
    Ok = 0,
    VersionMismatch = 1,
    NotArmed = 2,  ///< 保留：server 不在場次時根本不聽，正常收不到這個
    BadRole = 3,
    BadMessage = 4,
  };

  /// 雙卡 layer 這一場該做什麼（DESIGN：off＝passthrough、present＝只改 presentMode／排卡、dual＝一卡一眼）
  enum class LayerMode : uint32_t {
    Off = 0,
    Present = 1,
    Dual = 2,
  };

  enum Region : uint32_t {
    kRegionTracking = 0,
    kRegionStamp = 1,
    kRegionHaptic = 2,
    kRegionCount = 3,
  };
  inline constexpr uint32_t kRegionBytes = 4096;
  inline constexpr uint32_t kAllRegions = (1u << kRegionCount) - 1u;

  /// Session.flags
  inline constexpr uint32_t kSessionLayerCapture = 1u;  ///< layer 分眼成立時由 layer 擷取（runtime 不自己擷取）
  inline constexpr uint32_t kSessionLayerProfile = 2u;  ///< Session 之後緊接著一則 LayerProfile（只給 layer／工具）

  struct Header {
    uint32_t magic;
    uint16_t version;
    uint16_t type;  ///< MsgType
    uint32_t size;  ///< 整則訊息的 bytes（含 Header）
    uint32_t reserved;
  };

  /// Hello.flags：送 Hello 的是 Wine／Proton 的輔助程式（explorer.exe、Proton 的 steam.exe…），不是遊戲本體。
  /// 它們和遊戲在同一棵 Steam 行程樹、SteamAppId 相同，Proton 的 steam.exe 還會開一次 OpenXR instance；server 等
  /// 「遊戲的 runtime 接上了」時不可把它算進去（12-07 端到端實測早了約 5 秒宣告開始）。舊版 server 不看這一位
  inline constexpr uint32_t kHelloHelperProcess = 1u;

  struct Hello {
    Header h;
    uint32_t role;  ///< Role
    uint32_t pid;
    uint32_t steam_appid;  ///< 行程環境的 SteamAppId（沒有＝0）
    uint32_t flags;  ///< kHello*
    char build[32];  ///< VipleStream 版號（沒有就空字串），只記 log
  };

  struct Session {
    Header h;
    uint32_t status;  ///< Status
    uint32_t generation;  ///< server 每 arm 一次加一
    uint32_t eye_width;  ///< 每眼像素（0＝server 沒給，runtime 用自己的預設）
    uint32_t eye_height;
    uint32_t hz_milli;  ///< 更新率 ×1000（0＝沒給）
    uint32_t layer_mode;  ///< LayerMode
    uint32_t flags;  ///< kSession*
    uint32_t region_mask;  ///< 這則訊息帶了哪些 region 的 fd（bit n＝Region n）
    uint32_t region_bytes;  ///< 每個 region 的大小（kRegionBytes）
    uint32_t server_pid;
    uint32_t steam_appid;  ///< 這一場的遊戲（0＝不限定）；舊版 server 這一欄是保留的 0
    uint32_t reserved1;
    char build[32];
    char capture_name[64];  ///< 擷取 socket 的 abstract 名稱（不含開頭的 '\0'）；空＝這個 server 沒有 abstract 擷取
  };

  /// layer 設定的文字長度上限（不含結尾的 NUL）
  inline constexpr uint32_t kLayerProfileMax = 1000;

  struct LayerProfile {
    Header h;
    uint32_t len;  ///< text 的有效 bytes
    uint32_t reserved;
    char text[kLayerProfileMax];  ///< 每行 KEY=VALUE（換行分隔），不保證有結尾的 NUL
  };

  static_assert(sizeof(LayerProfile) == 1024, "LayerProfile 是 1024 bytes");

  /// layer → server：分眼狀態改變（見 MsgType::LayerReport）
  struct LayerReport {
    Header h;
    uint32_t state;  ///< LayerState（下方）
    uint32_t reason;  ///< DegradeReason
    uint32_t pid;
    uint32_t reserved;
    char detail[96];  ///< 給 log 的說明（例：哪個 Vulkan 函式），不保證有結尾的 NUL
  };

  static_assert(sizeof(LayerReport) == 128, "LayerReport 是 128 bytes");
  static_assert(sizeof(Header) == 16, "Header 是 16 bytes，magic／version 的位置永遠不變");
  static_assert(offsetof(Header, version) == 4, "version 的偏移永遠不變");
  static_assert(sizeof(Hello) == 64, "Hello 是 64 bytes");
  static_assert(sizeof(Session) == 160, "Session 是 160 bytes");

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

  inline void copy_str(char *dst, size_t cap, const char *src) {
    std::memset(dst, 0, cap);
    if (src) std::snprintf(dst, cap, "%s", src);
  }

  /// 固定長度欄位轉字串（不保證來源有結尾 '\0'）
  inline std::string field_str(const char *src, size_t cap) {
    size_t n = 0;
    while (n < cap && src[n] != '\0') n++;
    return std::string(src, n);
  }

  // ── 編解碼（純函式，單元測試直接打）──────────────────────────────────

  inline Header make_header(MsgType type, uint32_t size, uint16_t version = kVersion) {
    Header h {};
    h.magic = kMagic;
    h.version = version;
    h.type = (uint16_t) type;
    h.size = size;
    return h;
  }

  inline Hello make_hello(Role role, uint32_t pid, uint32_t steam_appid, const char *build) {
    Hello m {};
    m.h = make_header(MsgType::Hello, sizeof(Hello));
    m.role = (uint32_t) role;
    m.pid = pid;
    m.steam_appid = steam_appid;
    copy_str(m.build, sizeof(m.build), build);
    return m;
  }

  enum class Decode {
    Ok,
    TooShort,  ///< 連 Header 都不完整
    BadMagic,
    VersionMismatch,  ///< magic 對、version 不同（version 欄位有效，可以記 log）
    BadType,
    BadSize,  ///< 版本相同但大小不對
  };

  inline const char *decode_name(Decode d) {
    switch (d) {
      case Decode::Ok: return "ok";
      case Decode::TooShort: return "too short";
      case Decode::BadMagic: return "bad magic";
      case Decode::VersionMismatch: return "version mismatch";
      case Decode::BadType: return "unexpected type";
      case Decode::BadSize: return "bad size";
    }
    return "?";
  }

  /// 先看 Header。version 不同時回 VersionMismatch 並把對方的 version 放進 *peer_version（不再往下看）。
  inline Decode decode_header(const void *bytes, size_t size, MsgType want, uint32_t want_size, uint16_t *peer_version) {
    if (!bytes || size < sizeof(Header)) return Decode::TooShort;
    Header h;
    std::memcpy(&h, bytes, sizeof(h));
    if (h.magic != kMagic) return Decode::BadMagic;
    if (peer_version) *peer_version = h.version;
    if (h.version != kVersion) return Decode::VersionMismatch;
    if (h.type != (uint16_t) want) return Decode::BadType;
    if (h.size != want_size || size != want_size) return Decode::BadSize;
    return Decode::Ok;
  }

  inline Decode decode_hello(const void *bytes, size_t size, Hello &out, uint16_t *peer_version = nullptr) {
    const Decode d = decode_header(bytes, size, MsgType::Hello, sizeof(Hello), peer_version);
    if (d != Decode::Ok) return d;
    std::memcpy(&out, bytes, sizeof(out));
    if (out.role != (uint32_t) Role::Runtime && out.role != (uint32_t) Role::Layer && out.role != (uint32_t) Role::Tool) return Decode::BadType;
    return Decode::Ok;
  }

  inline Decode decode_session(const void *bytes, size_t size, Session &out, uint16_t *peer_version = nullptr) {
    const Decode d = decode_header(bytes, size, MsgType::Session, sizeof(Session), peer_version);
    if (d != Decode::Ok) return d;
    std::memcpy(&out, bytes, sizeof(out));
    if ((out.region_mask & ~kAllRegions) != 0) return Decode::BadSize;
    return Decode::Ok;
  }

  /// 組 LayerProfile。text 超過上限回 false（不截斷：截掉一半的設定比沒有設定更糟）。
  inline bool make_layer_profile(const std::string &text, LayerProfile &out) {
    std::memset(&out, 0, sizeof(out));
    if (text.size() > kLayerProfileMax) return false;
    out.h = make_header(MsgType::LayerProfile, sizeof(LayerProfile));
    out.len = (uint32_t) text.size();
    std::memcpy(out.text, text.data(), text.size());
    return true;
  }

  inline Decode decode_layer_profile(const void *bytes, size_t size, std::string &text, uint16_t *peer_version = nullptr) {
    const Decode d = decode_header(bytes, size, MsgType::LayerProfile, sizeof(LayerProfile), peer_version);
    if (d != Decode::Ok) return d;
    LayerProfile m;
    std::memcpy(&m, bytes, sizeof(m));
    if (m.len > kLayerProfileMax) return Decode::BadSize;
    text.assign(m.text, m.len);
    return Decode::Ok;
  }

  /// 在 KEY=VALUE 文字裡找 key（整個鍵名相同才算）。找到回 true，*value 放值。
  inline bool profile_get(const std::string &text, const char *key, std::string *value) {
    if (!key || !*key) return false;
    const size_t klen = std::strlen(key);
    size_t pos = 0;
    while (pos < text.size()) {
      size_t end = text.find('\n', pos);
      if (end == std::string::npos) end = text.size();
      if (end - pos > klen && text.compare(pos, klen, key) == 0 && text[pos + klen] == '=') {
        if (value) value->assign(text, pos + klen + 1, end - pos - klen - 1);
        return true;
      }
      pos = end + 1;
    }
    return false;
  }

  inline int popcount_mask(uint32_t m) {
    int n = 0;
    for (; m; m &= m - 1) n++;
    return n;
  }

  // ── Wine／Proton 的輔助程式（runtime 與 layer 共用）─────────────────────

  /// 這個行程名稱（/proc/self/comm，最多 15 字元）是不是 Wine／Proton 的輔助程式
  inline bool is_wine_helper_comm(const char *comm) {
    static const char *const kHelpers[] = {"explorer.exe", "xalia.exe", "steam.exe", "services.exe", "winedevice.exe", "plugplay.exe",
      "svchost.exe", "rpcss.exe", "tabtip.exe", "conhost.exe", "wineboot.exe", "start.exe", "rundll32.exe", "winemenubuilder.exe",
      "wineserver", "pressure-vessel-wrap", "steam-runtime-launcher-service"};
    if (!comm) return false;
    for (const char *h : kHelpers) {
      if (::strcasecmp(comm, h) == 0) return true;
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
    if (n > 0 && (mh.msg_flags & MSG_TRUNC)) {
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

  // ── runtime 給同一個行程裡的 layer 讀的查詢點 ──────────────────────────
  //
  // runtime 匯出 C 函式 `const viple_vr_ipc::LayerInfo *viple_vr_layer_info(void)` 與
  // `void viple_vr_layer_report(uint32_t state, const char *reason)`。
  // OpenXR loader 用 RTLD_LOCAL 載入 runtime，dlsym(RTLD_DEFAULT, …) 找不到：layer 要用 find_layer_info()
  // （dl_iterate_phdr 找到已載入的 libviple_openxr.so，再 dlopen(RTLD_NOLOAD) 取符號）。
  // runtime 晚於 layer 載入時（layer 的 vkCreateInstance 比 xrCreateInstance 早）會找不到：layer 要在 vkCreateDevice／第一幀再問。

  inline constexpr uint32_t kLayerInfoVersion = 1;

  /// LayerInfo.transport
  enum class Transport : uint32_t {
    None = 0,  ///< 還沒連上任何 server
    Ipc = 1,  ///< abstract 控制 socket（容器裡也通）
    Path = 2,  ///< 退回 $XDG_RUNTIME_DIR/viple-vr（開發用、不經 Steam 的腳本）
  };

  /// viple_vr_layer_report 的 state
  enum class LayerState : uint32_t {
    Unknown = 0,
    DualReady = 1,  ///< 兩張卡都建好、分眼成立：runtime 交給 layer 擷取
    DualDeclined = 2,  ///< 不分眼（只看到一張卡、擴充不夠……）：runtime 自己擷取並排
    /// §VR-DUALGPU B5：分眼成立過、場次中途停了。layer 改成第一張卡畫兩眼、兩條擷取連線都從第一張卡送（runtime 不必換）
    DualDegraded = 3,
  };

  inline LayerReport make_layer_report(LayerState state, DegradeReason reason, uint32_t pid, const char *detail) {
    LayerReport m {};
    m.h = make_header(MsgType::LayerReport, sizeof(LayerReport));
    m.state = (uint32_t) state;
    m.reason = (uint32_t) reason;
    m.pid = pid;
    copy_str(m.detail, sizeof(m.detail), detail);
    return m;
  }

  inline Decode decode_layer_report(const void *bytes, size_t size, LayerReport &out, uint16_t *peer_version = nullptr) {
    const Decode d = decode_header(bytes, size, MsgType::LayerReport, sizeof(LayerReport), peer_version);
    if (d != Decode::Ok) return d;
    std::memcpy(&out, bytes, sizeof(out));
    return Decode::Ok;
  }

  struct LayerInfo {
    uint32_t struct_size;  ///< sizeof(LayerInfo)；之後只往後加欄位
    uint32_t info_version;  ///< kLayerInfoVersion
    uint32_t ipc_version;  ///< kVersion
    uint32_t transport;  ///< Transport
    uint32_t generation;  ///< Session.generation（路徑式為 0）
    uint32_t layer_mode;  ///< LayerMode（路徑式：runtime.conf 的 layer_capture=1 → Dual，否則 Off）
    uint32_t flags;  ///< Session.flags
    uint32_t eye_width, eye_height, hz_milli;  ///< runtime 實際用的（server 給的或 runtime.conf）
    uint32_t steam_appid;
    uint32_t reserved;
    void *eye_state;  ///< VipleEyeState*（viple_eye_state.h）；runtime 還沒建好時是 nullptr
    char capture_name[64];  ///< 擷取 abstract 名稱（空＝只有路徑式）
    char capture_path[108];  ///< 路徑式擷取 socket（$XDG_RUNTIME_DIR/viple-vr/capture.sock）
  };

  using LayerInfoFn = const LayerInfo *(*) ();
  using LayerReportFn = void (*)(uint32_t state, const char *reason);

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

  /// 雙卡 layer 有沒有載入這個行程；有的話 *state 放它回報的 LayerState（舊版 layer 沒有匯出查詢函式＝Unknown）
  inline bool query_dual_layer(uint32_t *state) {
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
    if (state) *state = (uint32_t) LayerState::Unknown;
    if (ctx.path.empty()) return false;
    void *h = dlopen(ctx.path.c_str(), RTLD_NOW | RTLD_NOLOAD | RTLD_LOCAL);
    if (h) {
      auto fn = (DualLayerStateFn) dlsym(h, "viple_dualgpu_layer_state");
      if (fn && state) *state = fn();
      // 不 dlclose：layer 由 Vulkan loader 管
    }
    return true;
  }

}  // namespace viple_vr_ipc
