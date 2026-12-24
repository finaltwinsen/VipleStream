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
//   之後連線保持開著（server 以此知道 runtime 還活著）。layer 之後在同一條連線上送 LayerReport（中途停分眼，§VR-DUALGPU B5），
//   server 在同一條連線上送 LayerCommand（§DUAL-VERIFY：要求核對、要求停分眼）。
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
//
// §VR-IPC-PORT（2026-12-08，異色瞳 Windows 化 W1）：這份只有線上格式（訊息結構、列舉、kVersion、static_assert、純函式），
// 只 include C++ 標準標頭，Linux 與 Windows（MinGW g++、MSVC）都要編得過。上面說明裡的 abstract socket、SCM_RIGHTS、
// memfd、SO_PEERCRED 是 Linux 傳輸（viple_vr_ipc_posix.h）的做法；Windows 傳輸在 viple_vr_ipc_win32.h
// （named pipe、DuplicateHandle、CreateFileMapping），訊息版面兩邊完全相同。呼叫端照舊 include viple_vr_ipc.h。
// 規則：這裡不可以出現平台型別（uid_t、HANDLE、socklen_t…）；handle 一律經 PlatformHandle（檔尾）在訊息外傳遞。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace viple_vr_ipc {

  inline constexpr uint32_t kMagic = 0x43504956u;  // 'VIPC'
  /// 任何不相容的改動加一。runtime、layer、server 由同一個安裝包帶來，正常永遠相同。
  inline constexpr uint16_t kVersion = 1;

  inline constexpr const char *kNamePrefix = "viplestream-vr-";
  inline constexpr const char *kCaptureSuffix = "-cap";

  /// §REVIEW-1224 S4-7：Linux 路徑式 socket 與 eye_state 所在的目錄。XDG_RUNTIME_DIR 是絕對路徑就用它，否則每個 uid 一個目錄。
  /// server 的 default_capture_socket_path()、runtime 的 runtime_dir() 是同樣的規則，要一起改
  inline std::string runtime_socket_dir(const char *xdg, unsigned long uid) {
    return xdg && xdg[0] == '/' ? std::string(xdg) + "/viple-vr" : "/tmp/viple-vr-" + std::to_string(uid);
  }

  enum class MsgType : uint16_t {
    Hello = 1,
    Session = 2,
    LayerProfile = 3,  ///< server → layer：Session 之後，flags 有 kSessionLayerProfile 才送
    /// layer → server（握手之後、同一條連線）：分眼狀態改變。§VR-DUALGPU B5 目前只送 DualDegraded（中途停分眼）。
    /// 舊版 server 收到只記一行 log，不影響連線
    LayerReport = 4,
    /// server → layer（握手之後、同一條連線；§DUAL-VERIFY 2026-12-17）：要 layer 做一件事，見 LayerCommand。
    /// 舊版 layer 握手之後從不讀這條連線，送了也不影響（每則 64 bytes、一場頂多幾十則，塞不滿緩衝）；kVersion 不變
    LayerCommand = 5,
  };

  /// LayerReport.reason：layer 為什麼中途停分眼（server 記進失敗紀錄、client 顯示原因）
  enum class DegradeReason : uint32_t {
    Unknown = 0,
    Unsupported = 1,  ///< 遊戲用到第二張卡做不到一致結果的功能（例：結果給 GPU 用的 query、指定映射位址）
    AddressDiffers = 2,  ///< 兩張卡的記憶體位址（buffer device address）不同
    StereoUnknown = 3,  ///< 立體繪圖認不出來（保留：目前認不出時兩張卡都畫，不停分眼）
    VerifyMismatch = 4,  ///< 兩張卡畫同一幀的右眼不一樣，而且是第二張卡畫錯（§DUAL-VERIFY，見 VerifyOutcome）
    DevInjected = 5,  ///< 開發用的故障注入（VIPLE_MIRROR_DEV_FAULT=degrade:<秒>）
    CaptureUnreachable = 6,  ///< layer 連不上擷取端：不是遊戲分不了眼，搭 DualDeclined 時 server 只記 log、不記失敗
    // §DUAL-BFAIL（2026-12-17）：第二張卡自己出的錯，不是遊戲用到什麼功能。值要小於 0x80（NOTICE 6 的 0x80 起是 host 自己的判斷）
    SecondGpuNoMemory = 7,  ///< 在第二張卡配置記憶體失敗
    SecondGpuFailed = 8,  ///< 第二張卡的提交或等待回錯誤（VK_ERROR_DEVICE_LOST 等）
    SecondGpuStalled = 9,  ///< 第二張卡一直沒做完已送出的工作（卡住）
  };

  /// 原因是不是第二張卡自己出錯
  inline constexpr bool degrade_reason_second_gpu(uint32_t r) {
    return r >= (uint32_t) DegradeReason::SecondGpuNoMemory && r <= (uint32_t) DegradeReason::SecondGpuStalled;
  }

  inline const char *degrade_reason_name(uint32_t r) {
    switch ((DegradeReason) r) {
      case DegradeReason::Unsupported: return "unsupported feature";
      case DegradeReason::AddressDiffers: return "memory addresses differ between the GPUs";
      case DegradeReason::StereoUnknown: return "stereo rendering not recognised";
      case DegradeReason::VerifyMismatch: return "pixel check mismatch";
      case DegradeReason::DevInjected: return "development fault injection";
      case DegradeReason::CaptureUnreachable: return "capture connection failed";
      case DegradeReason::SecondGpuNoMemory: return "the second GPU is out of memory";
      case DegradeReason::SecondGpuFailed: return "the second GPU reported an error";
      case DegradeReason::SecondGpuStalled: return "the second GPU stopped responding";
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
  inline constexpr uint32_t kSessionWaitCapture = 4u;  ///< §VR-CAP-WAIT：xrWaitFrame 等第 k−2 幀的擷取 fence（舊 runtime 不認得就忽略）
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

  /// LayerCommand.cmd
  enum class LayerCmd : uint32_t {
    None = 0,
    VerifyNow = 1,  ///< 現在核對一次：第一張卡也畫右眼，跟第二張卡同一幀的右眼比。結果用 LayerState::VerifyResult 回
    StopSplit = 2,  ///< 停分眼、第一張卡接手兩眼（畫面不斷）。reason＝DegradeReason；結果用 LayerState::DualDegraded 回
  };

  /// server → layer（見 MsgType::LayerCommand）
  struct LayerCommand {
    Header h;
    uint32_t cmd;  ///< LayerCmd（不認得的略過、記一行 log）
    uint32_t reason;  ///< StopSplit：DegradeReason；其餘 0
    uint32_t seq;  ///< server 的序號（1 起）
    uint32_t reserved;
    char detail[32];  ///< 給 log 的說明，不保證有結尾的 NUL
  };

  static_assert(sizeof(LayerCommand) == 64, "LayerCommand 是 64 bytes");
  static_assert(sizeof(Header) == 16, "Header 是 16 bytes，magic／version 的位置永遠不變");
  static_assert(offsetof(Header, version) == 4, "version 的偏移永遠不變");
  static_assert(sizeof(Hello) == 64, "Hello 是 64 bytes");
  static_assert(sizeof(Session) == 160, "Session 是 160 bytes");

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
    /// §VR-COMPAT（2026-12-09）：只走 LayerReport（viple_vr_layer_report 不收）。分眼成立的 layer 每個 MP-STAT 視窗（約 5 秒）
    /// 報一次「draw 真的有沒有分到單眼」（欄位的意義見 make_split_stats）。server 看它判斷一卡一眼名義上成立、實際上兩張卡都在
    /// 畫兩眼（例：認不出眼睛陣列，每個 draw 都送兩張卡）。版面不變、kVersion 不變；舊 server 只記一行 log
    SplitStats = 4,
    /// §DUAL-VERIFY（2026-12-17）：只走 LayerReport。一次「兩張卡各畫一份右眼」核對的結果（欄位見 make_verify_result）
    VerifyResult = 5,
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

  /// §VR-COMPAT：SplitStats 的欄位。reason 低 16 位＝分到單眼的 draw 佔全部的千分比（逐眼分類的左／右眼＋multiview 分眼的 draw），
  /// 高 16 位＝因逐眼路由而只送一張卡的 draw 佔全部的千分比（不含旁觀鏡頭、前置繪圖層跳過等非眼別單卡繪製）；reserved＝每幀 draw 數（上限 65535）；detail＝給 log 的每幀數字
  inline LayerReport make_split_stats(uint32_t pid, uint32_t split_permille, uint32_t one_gpu_permille, uint32_t draws_per_frame, const char *detail) {
    LayerReport m = make_layer_report(LayerState::SplitStats, DegradeReason::Unknown, pid, detail);
    m.reason = (split_permille > 1000 ? 1000u : split_permille) | ((one_gpu_permille > 1000 ? 1000u : one_gpu_permille) << 16);
    m.reserved = draws_per_frame > 65535 ? 65535u : draws_per_frame;
    return m;
  }

  inline void split_stats_fields(const LayerReport &m, uint32_t *split_permille, uint32_t *one_gpu_permille, uint32_t *draws_per_frame) {
    const uint32_t s = m.reason & 0xffffu, o = m.reason >> 16;
    if (split_permille) *split_permille = s > 1000 ? 1000u : s;
    if (one_gpu_permille) *one_gpu_permille = o > 1000 ? 1000u : o;
    if (draws_per_frame) *draws_per_frame = m.reserved;
  }

  // §AUTO-ALL（2026-12-20）：原本一個常數同時管下面兩件事，現在分開，互不為前提。
  // 第二張卡的右眼空白或凍住（§DUAL-VERIFY-HARD，明確故障）不看這兩個常數，連續兩輪就停分眼（viple_layer_verify.inc 的 pv_finish）。

  /// 「自動」要不要也給沒有已知設定的遊戲用兩張卡（server 用；兩個平台相同）。
  /// true 的依據：做不到的遊戲開場前就擋掉；第二張卡出錯、沒有畫面、右眼空白或凍住都有當場的偵測會改回一張，並記下來讓「自動」下次略過。
  /// 接得住與接不住的失敗列在 docs/specs/vr_compat_ladder.md 第 6 節
  inline constexpr bool kAutoDualAllGames = true;

  /// 核對到「兩張卡畫的右眼內容不同、而且判成第二張卡畫錯」時要不要停分眼（layer 用）。
  ///   false＝只記 log，連續兩次就在頭盔的狀態面板提示，兩張卡照用。
  /// 這是使用者 2026-12-18 的決定（內容不同可能是遊戲自己只畫在右眼的 HUD、各自模擬的粒子），不是「驗過就打開」：
  /// 裁判拿左眼比，這兩種先天分不出來（viple_layer_verify.h 的 referee），誤判一次就把這一場的兩張卡關掉、切不回來
  inline constexpr bool kVerifyContentActs = false;

  /// 一次核對的結論。只有 SecondWrong 代表分眼真的有問題：兩張卡不一樣時，也可能是平常沒畫右眼的第一張卡缺東西
  enum class VerifyOutcome : uint32_t {
    Unknown = 0,
    Same = 1,  ///< 兩張卡畫的右眼一樣
    Converged = 2,  ///< 一開始不一樣，第一張卡追上之後就一樣（TAA 的歷史、自動曝光）
    SecondWrong = 3,  ///< 追不上，而且第二張卡那份明顯比較不像左眼：第二張卡畫錯
    FirstStale = 4,  ///< 追不上，但第一張卡那份比較不像左眼：是第一張卡缺內容，不是分眼的錯
    Unsure = 5,  ///< 追不上，分不出誰對：只記 log
    NotPossible = 6,  ///< 這款遊戲或這個時候沒辦法核對
  };

  inline const char *verify_outcome_name(uint32_t o) {
    switch ((VerifyOutcome) o) {
      case VerifyOutcome::Same: return "same";
      case VerifyOutcome::Converged: return "converged";
      case VerifyOutcome::SecondWrong: return "second GPU wrong";
      case VerifyOutcome::FirstStale: return "first GPU stale";
      case VerifyOutcome::Unsure: return "unsure";
      case VerifyOutcome::NotPossible: return "not possible";
      default: return "unknown";
    }
  }

  /// §DUAL-VERIFY：VerifyResult 的欄位。reason 低 16 位＝VerifyOutcome、高 16 位＝最不一樣那一塊的平均差（0～255）；
  /// reserved 低 16 位＝不一樣的塊佔全部的千分比、高 16 位＝這次核對用了幾幀；detail＝給 log 的數字
  inline LayerReport make_verify_result(uint32_t pid, VerifyOutcome outcome, uint32_t worst_block, uint32_t bad_permille, uint32_t frames, const char *detail) {
    LayerReport m = make_layer_report(LayerState::VerifyResult, DegradeReason::Unknown, pid, detail);
    m.reason = ((uint32_t) outcome & 0xffffu) | ((worst_block > 255 ? 255u : worst_block) << 16);
    m.reserved = (bad_permille > 1000 ? 1000u : bad_permille) | ((frames > 65535 ? 65535u : frames) << 16);
    return m;
  }

  inline void verify_result_fields(const LayerReport &m, uint32_t *outcome, uint32_t *worst_block, uint32_t *bad_permille, uint32_t *frames) {
    if (outcome) *outcome = m.reason & 0xffffu;
    if (worst_block) *worst_block = m.reason >> 16;
    if (bad_permille) *bad_permille = m.reserved & 0xffffu;
    if (frames) *frames = m.reserved >> 16;
  }

  inline LayerCommand make_layer_command(LayerCmd cmd, DegradeReason reason, uint32_t seq, const char *detail) {
    LayerCommand m {};
    m.h = make_header(MsgType::LayerCommand, sizeof(LayerCommand));
    m.cmd = (uint32_t) cmd;
    m.reason = (uint32_t) reason;
    m.seq = seq;
    copy_str(m.detail, sizeof(m.detail), detail);
    return m;
  }

  inline Decode decode_layer_command(const void *bytes, size_t size, LayerCommand &out, uint16_t *peer_version = nullptr) {
    const Decode d = decode_header(bytes, size, MsgType::LayerCommand, sizeof(LayerCommand), peer_version);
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

  // ── 平台 handle（§VR-IPC-PORT）──────────────────────────────────────
  //
  // 共享區與其他「跟著訊息走」的作業系統物件。訊息本體（Hello、Session…）裡從來不放 handle 值，handle 一律由傳輸層
  // 在訊息外帶（Linux：SCM_RIGHTS；Windows：傳輸層自己的 HandleFrame，見 viple_vr_ipc_win32.h），所以兩個平台的訊息
  // 版面一樣、kVersion 不必因平台而分。
  //   Linux    PlatformHandle＝int（fd），無效值 -1
  //   Windows  PlatformHandle＝void*（HANDLE），無效值 nullptr（CreateFileMapping 失敗回 NULL；注意 pipe 的
  //            CreateFile 失敗值是 INVALID_HANDLE_VALUE，連線不是 PlatformHandle，由 win32 的 Conn 自己管）
  // 傳輸層對呼叫端提供同一組名稱（型別不同、形狀相同）：
  //   send_msg(conn, bytes, size, handles, n)        一則訊息＋最多 kMaxHandles 個 handle
  //   recv_msg(conn, buf, cap, handles, max, &n, ms)  回 bytes；0＝對方關閉；-1＝錯誤或逾時
  //   handshake(conn, hello, ms)                       client 端握手，HandshakeResult.region_fd[] 是 PlatformHandle
  //   close_handle(h)                                   關一個收到的 PlatformHandle（無效值不動）
  //   peer 身分：Linux peer_uid()（SO_PEERCRED）；Windows peer_identity()（pid＋token 使用者 SID）
  // 共享區的建立與對映：Linux 目前在 server（vr_linux_ipc.cpp 的 make_region_memfd）與 runtime（viple_xr_ipc_client.h
  // 的 mmap）裡，Windows 在 viple_vr_ipc_win32.h 的 region_create()／region_map()。
#if defined(_WIN32)
  using PlatformHandle = void *;
  inline constexpr PlatformHandle kInvalidPlatformHandle = nullptr;
#else
  using PlatformHandle = int;
  inline constexpr PlatformHandle kInvalidPlatformHandle = -1;
#endif
  /// 一則訊息最多帶幾個 handle（兩個傳輸都是 8，跟原本 send_msg 的上限一致）
  inline constexpr int kMaxHandles = 8;

  inline bool platform_handle_valid(PlatformHandle h) {
    return h != kInvalidPlatformHandle;
  }

}  // namespace viple_vr_ipc
