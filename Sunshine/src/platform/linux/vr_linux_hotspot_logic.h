/**
 * @file src/platform/linux/vr_linux_hotspot_logic.h
 * @brief §HOTSPOT-LINUX（2026-12-07）：Linux 主機加入頭盔熱點的純邏輯（挑網卡、世代與狀態快照、加入看門狗）。
 *
 * 不碰 D-Bus、不碰系統：vr_linux_hotspot.cpp 把 NetworkManager 讀到的東西填進來、照這裡的判斷動作。
 * 單元測試（tests/linux_vr/test_hotspot.cpp）直接 include 這個檔。
 *
 * 語意對齊 Windows（platform/windows/misc.cpp 的 hotspot_wd）：
 *   - req_gen：每一則 INFO／QUERY 加一（expect），CLOSED 也往前推；closed_gen：這一則已經有了不是 INFO 的答案。
 *     排著或處理中的請求「req_gen 變了，或 closed_gen 等於它」＝過期，不寫快照、不 arm。
 *   - pub_*：給 S2C HOTSPOT_STATUS 的快照；pub_hold＝新的一輪開始了、上一輪的看門狗不可以再改快照。
 * 和 Windows 不同的地方：
 *   - 不重啟網卡（Linux 沒有對應的、低風險的做法），restarts 一律 0。
 *   - 收場就離開熱點並刪掉暫時連線設定（Windows 留著 manual 設定檔）；跨場的寬限一樣是 keepalive 的 25 秒。
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// local includes
#include "vr_linux_nl80211.h"

namespace platf::linux_hotspot {
  using clock = std::chrono::steady_clock;

  /// Valve 的專用無線適配器（Realtek RTL8832CU，核心 rtw89_8852cu）。只當同分時的優先順序，不是必要條件。
  constexpr std::uint16_t kValveVid = 0x28DE;
  constexpr std::uint16_t kValvePid = 0x2432;

  /**
   * @brief §REVIEW-1224 S4-6：把 NetworkManager 錯誤文字裡的連線名稱換成 `<connection>`，其餘（含「because …」的原因）留著。
   *
   * 從第一個單引號換到最後一個單引號：名稱本身可以有單引號。只有一個單引號（被截斷）時換到結尾。
   */
  inline std::string mask_connection_name(const std::string &message) {
    const auto open = message.find('\'');
    if (open == std::string::npos) {
      return message;
    }
    const auto close = message.rfind('\'');
    return message.substr(0, open + 1) + "<connection>" + (close > open ? message.substr(close) : std::string {});
  }

  /// 暫時連線設定的名稱（connection.id）。殘留清除只刪這個名稱、而且 UUID 對得上標記檔的那一筆。
  constexpr const char *kConnId = "VipleStream-Headset-Hotspot";

  // NetworkManager 的列舉值（nm-dbus-interface.h；不 include libnm 的標頭，只抄要用的幾個）
  constexpr std::uint32_t kNmDeviceTypeWifi = 2;
  constexpr std::uint32_t kNmDevStateUnavailable = 20;
  constexpr std::uint32_t kNmDevStateDisconnected = 30;
  constexpr std::uint32_t kNmDevStatePrepare = 40;
  constexpr std::uint32_t kNmDevStateActivated = 100;
  constexpr std::uint32_t kNmDevStateDeactivating = 110;
  constexpr std::uint32_t kNmDevStateFailed = 120;
  constexpr std::uint32_t kNmWifiCapFreqValid = 0x100;
  constexpr std::uint32_t kNmWifiCap5GHz = 0x400;

  // NMDeviceStateReason 裡會出現在加入失敗的幾個
  constexpr std::uint32_t kNmReasonIpConfigUnavailable = 5;
  constexpr std::uint32_t kNmReasonNoSecrets = 7;
  constexpr std::uint32_t kNmReasonSupplicantDisconnect = 8;
  constexpr std::uint32_t kNmReasonSupplicantConfigFailed = 9;
  constexpr std::uint32_t kNmReasonSupplicantFailed = 10;
  constexpr std::uint32_t kNmReasonDhcpStartFailed = 15;
  constexpr std::uint32_t kNmReasonDhcpError = 16;
  constexpr std::uint32_t kNmReasonDhcpFailed = 17;
  constexpr std::uint32_t kNmReasonSsidNotFound = 53;

  /// 不是 NetworkManager 原因碼、我們自己的失敗碼（放進 HOTSPOT_STATUS 的 wlanReason；高位元避開 NM 的值）
  constexpr std::uint32_t kReasonNmUnavailable = 0x4E4D0001;  ///< 系統匯流排上沒有 NetworkManager
  constexpr std::uint32_t kReasonPermission = 0x4E4D0002;  ///< polkit 不允許（server 不在使用者的工作階段裡）
  constexpr std::uint32_t kReasonAddFailed = 0x4E4D0003;  ///< AddAndActivateConnection 回錯誤
  constexpr std::uint32_t kReasonSixGhz = 0x4E4D0004;  ///< §HOTSPOT-5G-FALLBACK：網卡用不了熱點的 6 GHz 頻道（沒有開始連）

  /// 一張 NetworkManager 裝置（只填挑網卡要用的欄位）
  struct nm_device_t {
    std::string path;  ///< D-Bus 物件路徑
    std::string iface;  ///< 介面名稱（log 用；不是個資）
    std::uint32_t type = 0;  ///< NMDeviceType
    std::uint32_t state = 0;  ///< NMDeviceState
    std::uint32_t caps = 0;  ///< WirelessCapabilities（只有無線裝置有）
    std::uint16_t usb_vid = 0;  ///< USB 裝置才有；0＝不是 USB 或讀不到
    std::uint16_t usb_pid = 0;
    bool ours = false;  ///< 這張網卡目前的連線是我們建的暫時設定
    bool on_target = false;  ///< 這張網卡目前連著（或正在連）頭盔熱點的 SSID（不管是誰建的設定）
    nl::six_ghz_e six_ghz = nl::six_ghz_e::unknown;  ///< §HOTSPOT-5G-FALLBACK：能不能用熱點的 6 GHz 頻道（熱點不在 6 GHz、或查詢時不填）
  };

  /// §HOTSPOT-BORROW（2026-12-13）：借用「連著別的網路」的無線網卡的條件。
  /// 使用者決定：VR 串流時不管網卡原本連著什麼都借用，前提是這一場 client 的路徑不在這張卡上、而且那條路徑活著
  /// （例如 client 經有線 eno1 連進來，wlan0 原本連家用 Wi-Fi）。結束時把原本那筆連線接回去。
  struct borrow_ctx_t {
    bool allowed = false;  ///< vr_hotspot_borrow_wifi（預設開）
    /// 這一場 client 的路徑所在的網卡：client 連進來的本機位址所屬網卡＋路由到 client 位址的出口網卡。空＝不知道（不借）
    std::vector<std::string> client_ifaces;
    bool client_path_alive = false;  ///< 上面每一張都 up／running、有位址
  };

  enum class borrow_e : std::uint8_t {
    ok,
    disabled,  ///< 設定關閉
    client_unknown,  ///< 不知道 client 走哪張卡（沒記到 launch 的位址、或對不到網卡）
    client_on_this,  ///< client 的路徑就在這張卡上：絕對不借
    no_other_path,  ///< client 的那條路徑沒有活著（借走這張就可能斷線）
  };

  inline const char *borrow_name(borrow_e b) {
    switch (b) {
      case borrow_e::ok:
        return "ok";
      case borrow_e::disabled:
        return "disabled in the settings";
      case borrow_e::client_unknown:
        return "the client's path is unknown";
      case borrow_e::client_on_this:
        return "the client streams over this interface";
      case borrow_e::no_other_path:
        return "the client's path is not up";
    }
    return "?";
  }

  /// 這張（已連著別的網路的）無線網卡可不可以借
  inline borrow_e can_borrow(const std::string &iface, const borrow_ctx_t &c) {
    if (!c.allowed) {
      return borrow_e::disabled;
    }
    if (c.client_ifaces.empty()) {
      return borrow_e::client_unknown;
    }
    if (std::find(c.client_ifaces.begin(), c.client_ifaces.end(), iface) != c.client_ifaces.end()) {
      return borrow_e::client_on_this;
    }
    if (!c.client_path_alive) {
      return borrow_e::no_other_path;
    }
    return borrow_e::ok;
  }

  struct pick_t {
    int index = -1;  ///< 挑到的裝置；-1＝沒有
    bool already = false;  ///< 這張已經連著（或正在連）頭盔熱點，不必再加入
    bool borrowed = false;  ///< §HOTSPOT-BORROW：挑到的這張原本連著別的網路（要記下原連線、結束時接回去）
    int busy = 0;  ///< 連著別的網路、而且不借的無線網卡數
    int settling = 0;  ///< busy 裡面正在連或正在斷、連好就可以借的無線網卡數（見 wait_for_pick）
    int unavailable = 0;  ///< 關著、rfkill、沒受管理的無線網卡數
    int band_mismatch = 0;  ///< 不支援熱點頻段的無線網卡數
    int need_5ghz = 0;  ///< §HOTSPOT-5G-FALLBACK：其他條件都可以、只是用不了熱點 6 GHz 頻道的無線網卡數
    std::string need_5ghz_iface;  ///< 其中最後一張（log 用）
    nl::six_ghz_e six_ghz_block = nl::six_ghz_e::unknown;  ///< 那一張用不了的原因（log 用）
    borrow_e borrow_block = borrow_e::ok;  ///< 最後一張不借的原因（log 用）
  };

  /// 熱點頻段要不要 5 GHz 以上的能力。band：VIPLE_VR_HOTSPOT_BAND_*（0＝不知道，照 Windows 當成 6 GHz）
  inline bool band_needs_5ghz(std::uint8_t band) {
    return band == 0 || band == 5 || band == 6;
  }

  /// §HOTSPOT-5G-FALLBACK：熱點要不要當成 6 GHz（0＝不知道，server 一向當 6 GHz）
  inline bool band_is_6ghz(std::uint8_t band) {
    return band == 0 || band == 6;
  }

  /**
   * @brief 挑一張無線網卡去加入頭盔熱點。
   * @details 規則：
   *   1. 只看無線網卡（NM 的 DeviceType 2）。
   *   2. 已經連著（或正在連）頭盔熱點的那張直接用（already）。
   *   3. 關著、rfkill、沒受管理（state < DISCONNECTED）的不用。
   *   4. 熱點在 5／6 GHz 時，NM 回報的能力明確沒有 5 GHz 的不用（NM 沒有 6 GHz 的能力位元，6 GHz 只能實際連連看）。
   *   5. 閒著的（DISCONNECTED／FAILED）優先。
   *   6. §HOTSPOT-BORROW：沒有閒著的時候，已連上別的網路（ACTIVATED）而且 can_borrow 為 ok 的可以借；
   *      正在連、正在斷（過渡狀態）的一律不動；連好就可以借的另外記在 settling，呼叫端可以等一下再挑。ctx 預設不允許借用（舊行為）。
   *   7. 同一級裡 Valve 適配器優先，其次介面名稱排序（結果固定）。
   *   8. §HOTSPOT-5G-FALLBACK：熱點在 6 GHz、而核心說這張用不了那個頻道的不挑（所以也不會借），記在 need_5ghz；
   *      有別張能用就用別張，都沒有時呼叫端回報「改開 5 GHz 就能連」。
   */
  inline pick_t pick_device(const std::vector<nm_device_t> &devs, std::uint8_t band, const borrow_ctx_t &ctx = {}) {
    pick_t out;
    int best = -1;
    bool best_borrow = false;
    for (int i = 0; i < (int) devs.size(); ++i) {
      const auto &d = devs[i];
      if (d.type != kNmDeviceTypeWifi) {
        continue;
      }
      const bool engaged = d.state >= kNmDevStatePrepare && d.state <= kNmDevStateActivated;
      if (engaged && (d.ours || d.on_target)) {
        out.index = i;
        out.already = true;
        out.borrowed = false;
        return out;
      }
      bool borrow = false;
      if (engaged || d.state == kNmDevStateDeactivating) {
        const auto b = can_borrow(d.iface, ctx);
        if (d.state != kNmDevStateActivated) {
          // 正在連或正在斷：不搶。條件不符的不等（等的途中碰到它短暫斷線，會把使用者正在換網路的網卡當成閒著的拿走）
          if (b == borrow_e::ok && band_needs_5ghz(band) && (d.caps & kNmWifiCapFreqValid) && !(d.caps & kNmWifiCap5GHz)) {
            ++out.band_mismatch;
          } else if (b == borrow_e::ok && band_is_6ghz(band) && nl::six_ghz_blocked(d.six_ghz)) {
            ++out.need_5ghz;  // 連好了也用不了這個 6 GHz 頻道：現在就可以回報
            out.need_5ghz_iface = d.iface;
            out.six_ghz_block = d.six_ghz;
          } else {
            ++out.busy;
            if (b == borrow_e::ok) {
              ++out.settling;
            }
          }
          continue;
        }
        if (b != borrow_e::ok) {
          out.borrow_block = b;
          ++out.busy;
          continue;
        }
        borrow = true;
      } else if (d.state < kNmDevStateDisconnected) {
        ++out.unavailable;
        continue;
      }
      // DISCONNECTED 或 FAILED（FAILED 很快會回到 DISCONNECTED，可以拿來用），或可以借的 ACTIVATED
      if (band_needs_5ghz(band) && (d.caps & kNmWifiCapFreqValid) && !(d.caps & kNmWifiCap5GHz)) {
        ++out.band_mismatch;
        continue;
      }
      if (band_is_6ghz(band) && nl::six_ghz_blocked(d.six_ghz)) {
        ++out.need_5ghz;
        out.need_5ghz_iface = d.iface;
        out.six_ghz_block = d.six_ghz;
        continue;
      }
      if (best < 0) {
        best = i;
        best_borrow = borrow;
        continue;
      }
      if (best_borrow != borrow) {
        if (!borrow) {  // 閒著的勝過借來的
          best = i;
          best_borrow = false;
        }
        continue;
      }
      const auto &b = devs[best];
      const bool dv = d.usb_vid == kValveVid && d.usb_pid == kValvePid;
      const bool bv = b.usb_vid == kValveVid && b.usb_pid == kValvePid;
      if (dv != bv) {
        if (dv) {
          best = i;
        }
      } else if (d.iface < b.iface) {
        best = i;
      }
    }
    out.index = best;
    out.borrowed = best >= 0 && best_borrow;
    return out;
  }

  // ---------------------------------------------------------------------------------------------
  // §HOTSPOT-BORROW：借用紀錄與還原
  // ---------------------------------------------------------------------------------------------

  /// 借用前這張卡上的那筆連線（只記 UUID 與網卡名稱；連線名稱通常就是 SSID，不記）
  struct borrow_rec_t {
    std::string dev_path;
    std::string iface;
    std::string orig_uuid;  ///< 借用前的連線設定 UUID
    bool dev_autoconnect_was = true;  ///< 借用前 Device.Autoconnect 的值
    bool dev_autoconnect_set = false;  ///< 我們把 Device.Autoconnect 關掉了（結束時要改回去）
  };

  enum class restore_e : std::uint8_t {
    none,  ///< 不動：沒有原連線，或使用者／NM 已經在這張卡上連了別的
    already,  ///< 原連線已經接回去了
    activate,  ///< 啟用原連線
  };

  /**
   * @brief 結束時要不要把原連線接回去。
   * @param active_uuid_now 這張卡現在的連線（空＝沒有）
   * @param engaged 這張卡現在是不是正在連或已連上（PREPARE～ACTIVATED）
   * @param activated 這張卡現在是 ACTIVATED（「已經接回」只認連好的；正在連的照樣明確啟用一次並等它連上）
   * @param our_uuid 我們的暫時連線
   */
  inline restore_e restore_plan(const std::string &orig_uuid, const std::string &active_uuid_now, bool engaged, bool activated, const std::string &our_uuid) {
    if (orig_uuid.empty()) {
      return restore_e::none;
    }
    if (!active_uuid_now.empty() && active_uuid_now == orig_uuid) {
      return activated ? restore_e::already : restore_e::activate;
    }
    if (engaged && !active_uuid_now.empty() && active_uuid_now != our_uuid) {
      return restore_e::none;  // 中途有人（使用者或 NM）在這張卡上接了別的：尊重現況
    }
    return restore_e::activate;
  }

  /// 標記檔內容：第一行我們的暫時連線 UUID（可以是空行），第二行（借用時才有）"borrow <iface> <原連線 UUID> <autoconnect 0/1>"
  struct marker_t {
    std::string our_uuid;
    bool has_borrow = false;
    std::string iface;
    std::string orig_uuid;
    bool dev_autoconnect_was = true;
  };

  inline std::string marker_format(const marker_t &m) {
    std::string s = m.our_uuid + "\n";
    if (m.has_borrow) {
      s += "borrow " + m.iface + " " + m.orig_uuid + " " + (m.dev_autoconnect_was ? "1" : "0") + "\n";
    }
    return s;
  }

  inline bool uuid_like(const std::string &u) {
    if (u.size() != 36) {
      return false;
    }
    for (std::size_t i = 0; i < u.size(); ++i) {
      const char c = u[i];
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (c != '-') {
          return false;
        }
      } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
        return false;
      }
    }
    return true;
  }

  inline bool iface_like(const std::string &s) {
    if (s.empty() || s.size() > 15) {  // IFNAMSIZ - 1
      return false;
    }
    for (char c : s) {
      if (c == ' ' || c == '/' || c == '\n' || c == '\r' || c == '\t' || c == '\0') {
        return false;
      }
    }
    return true;
  }

  /// 讀標記檔。格式不對的部分當成沒有（不會拿來動任何連線）
  inline marker_t marker_parse(const std::string &text) {
    marker_t m;
    std::size_t pos = 0;
    int line_no = 0;
    while (pos < text.size()) {
      auto nl = text.find('\n', pos);
      if (nl == std::string::npos) {
        nl = text.size();
      }
      std::string line = text.substr(pos, nl - pos);
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
      }
      if (line_no == 0) {
        if (uuid_like(line)) {
          m.our_uuid = line;
        }
      } else if (line.rfind("borrow ", 0) == 0) {
        const auto a = line.find(' ', 7);
        const auto b = a == std::string::npos ? a : line.find(' ', a + 1);
        if (a != std::string::npos && b != std::string::npos) {
          const auto iface = line.substr(7, a - 7);
          const auto uuid = line.substr(a + 1, b - a - 1);
          const auto ac = line.substr(b + 1);
          if (iface_like(iface) && uuid_like(uuid) && (ac == "0" || ac == "1")) {
            m.has_borrow = true;
            m.iface = iface;
            m.orig_uuid = uuid;
            m.dev_autoconnect_was = ac == "1";
          }
        }
      }
      ++line_no;
      pos = nl + 1;
    }
    return m;
  }

  /// 失敗原因是不是「已經看到熱點、走到認證或拿位址才失敗」（Windows 的 F_SEEN）
  inline bool reason_seen(std::uint32_t r) {
    switch (r) {
      case kNmReasonIpConfigUnavailable:
      case kNmReasonNoSecrets:
      case kNmReasonSupplicantDisconnect:
      case kNmReasonSupplicantConfigFailed:
      case kNmReasonSupplicantFailed:
      case kNmReasonDhcpStartFailed:
      case kNmReasonDhcpError:
      case kNmReasonDhcpFailed:
        return true;
      default:
        return false;
    }
  }

  /// 讀 sysfs 的 idVendor／idProduct（"28de\n"）。讀不懂回 0
  inline std::uint16_t parse_hex16(const std::string &s) {
    std::uint32_t v = 0;
    int n = 0;
    for (char c : s) {
      int d;
      if (c >= '0' && c <= '9') {
        d = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        d = c - 'a' + 10;
      } else if (c >= 'A' && c <= 'F') {
        d = c - 'A' + 10;
      } else if (c == '\n' || c == ' ' || c == '\r' || c == '\t') {
        if (n > 0) {
          break;
        }
        continue;
      } else {
        return 0;
      }
      v = v * 16 + d;
      if (++n > 4) {
        return 0;
      }
    }
    return n == 0 ? 0 : static_cast<std::uint16_t>(v);
  }

  // ---------------------------------------------------------------------------------------------
  // 世代與狀態快照（呼叫端持鎖）
  // ---------------------------------------------------------------------------------------------

  /// 狀態值（和 VipleVr.h 的 VIPLE_VR_HS_* 相同；這裡抄一份，純邏輯不依賴 common-c 的標頭）
  enum : std::uint8_t {
    HS_UNSUPPORTED = 1,
    HS_NO_ADAPTER = 4,
    HS_READY = 5,
    HS_TRYING = 6,
    HS_JOINED = 7,
    HS_UNREACHABLE = 8,
    HS_FAILED = 9,
    HS_LEFT = 10,
    HS_GAVE_UP = 11,
  };
  constexpr std::uint8_t HS_F_SEEN = 0x01;
  constexpr std::uint8_t HS_F_NEED_5GHZ = 0x08;

  /// 一次加入（或查詢）沒有成功時要回報的東西
  struct verdict_t {
    std::uint8_t state = 0;
    std::uint8_t flags = 0;
    std::uint32_t reason = 0;
  };

  /// 沒有挑到網卡時怎麼回報。§HOTSPOT-5G-FALLBACK：有網卡、只是用不了這個 6 GHz 頻道 → UNREACHABLE＋NEED_5GHZ（舊 client 只看 state）
  inline verdict_t no_pick_verdict(const pick_t &p) {
    if (p.need_5ghz > 0) {
      return {HS_UNREACHABLE, HS_F_NEED_5GHZ, kReasonSixGhz};
    }
    return {HS_NO_ADAPTER, 0, 0};
  }

  /**
   * @brief 沒有挑到網卡，但有一張連好就可以借：等一下再挑，不要馬上回 NO_ADAPTER（client 把它當靜態原因，這一場就不再開熱點）。
   * @details §HOTSPOT-5G-FALLBACK：看門狗查到要改 5 GHz 時會先把借來的網卡還給原本的連線，client 幾秒後送來 5 GHz 的 INFO 時
   *          那張卡常常還在連。上一場剛收場、下一場馬上開始也一樣。
   */
  inline bool wait_for_pick(const pick_t &p) {
    return p.index < 0 && p.need_5ghz == 0 && p.settling > 0;
  }

  /// QUERY 的回答。查詢時熱點沒開、頻段還沒定（用不了 6 GHz 的網卡可以改開 5 GHz），所以不查頻道旗標，有網卡就回 READY。
  /// 正在連回原本連線的那張也算（真的要連時會等它，見 wait_for_pick）
  inline std::uint8_t query_state(const pick_t &p) {
    return p.index >= 0 || p.need_5ghz > 0 || wait_for_pick(p) ? HS_READY : HS_NO_ADAPTER;
  }

  struct round_book_t {
    std::uint32_t req_gen = 0;
    std::uint32_t closed_gen = 0;
    std::uint32_t armed_gen = 0;
    bool armed = false;
    bool ever_joined = false;  ///< 這次 arm 之後連上過（cancel_pending 用）

    std::uint32_t pub_seq = 0;
    std::uint8_t pub_state = 0;
    std::uint8_t pub_flags = 0;
    std::uint8_t pub_attempts = 0;
    std::uint32_t pub_reason = 0;
    bool pub_hold = false;
    clock::time_point pub_at {};

    struct expect_t {
      std::uint32_t seq;
      std::uint32_t gen;
    };

    expect_t expect() {
      pub_hold = true;
      ++req_gen;
      return {pub_seq, req_gen};
    }

    bool stale(std::uint32_t gen) const {
      return req_gen != gen || closed_gen == gen;
    }

    /// 頭盔說熱點關了。回傳：原本有沒有在監看（呼叫端要離開熱點）
    bool stop() {
      closed_gen = req_gen;
      ++req_gen;
      const bool was = armed;
      armed = false;
      pub_hold = true;
      return was;
    }

    enum class cancel_e {
      none,  ///< 已經有更新的請求，或這一則已經 closed
      closed_only,  ///< 標 closed；還沒 arm 的 connect 自己退出，已經連上過的留給跨場延續
      stop_unjoined,  ///< 已 arm 但從沒連上：比照 stop，呼叫端要離開熱點
    };

    cancel_e cancel_pending(std::uint32_t gen) {
      if (gen == 0 || req_gen != gen || closed_gen == gen) {
        return cancel_e::none;
      }
      if (armed && armed_gen == gen && !ever_joined) {
        stop();
        return cancel_e::stop_unjoined;
      }
      closed_gen = gen;
      return cancel_e::closed_only;
    }

    /// connect／query 的結果。is_query：查詢只比 req_gen（它在開頭就把自己標成 closed）
    bool publish(std::uint32_t gen, bool is_query, std::uint8_t state, std::uint8_t flags, std::uint32_t reason, std::uint8_t attempts, clock::time_point now) {
      if (is_query ? req_gen != gen : stale(gen)) {
        return false;
      }
      put(state, flags, reason, attempts, now);
      return true;
    }

    /// 看門狗的結果：只有它自己這一輪（armed_gen＝gen）而且沒有更新的請求時才寫
    bool watch_publish(std::uint32_t gen, std::uint8_t state, std::uint8_t flags, std::uint32_t reason, std::uint8_t attempts, clock::time_point now) {
      if (!armed || armed_gen != gen || req_gen != gen) {
        return false;
      }
      put(state, flags, reason, attempts, now);
      return true;
    }

    bool arm(std::uint32_t gen) {
      if (stale(gen)) {
        return false;
      }
      armed = true;
      armed_gen = gen;
      ever_joined = false;
      return true;
    }

  private:
    void put(std::uint8_t state, std::uint8_t flags, std::uint32_t reason, std::uint8_t attempts, clock::time_point now) {
      ++pub_seq;
      pub_state = state;
      pub_flags = flags;
      pub_reason = reason;
      pub_attempts = attempts;
      pub_at = now;
      pub_hold = false;
    }
  };

  // ---------------------------------------------------------------------------------------------
  // 加入看門狗：每 0.5 秒看一次 NetworkManager，決定要不要再連、要不要離開、要不要更新快照
  // ---------------------------------------------------------------------------------------------

  struct tracker_cfg_t {
    std::chrono::milliseconds join_window {40'000};  ///< 這麼久都沒連上就下判定（Windows §VR-HOTSPOT-FASTJOIN 也是 40 秒）
    std::chrono::milliseconds retry_gap {3'000};  ///< 判定前，連線斷掉或失敗後隔多久再連
    std::chrono::milliseconds slow_gap {15'000};  ///< 判定後的慢速重試間隔
    std::chrono::milliseconds alive {25'000};  ///< keepalive 的存活期限（串流每 10 秒續一次）
  };

  /// 一次觀察（vr_linux_hotspot.cpp 從 NM 讀）
  struct obs_t {
    bool engaged = false;  ///< 我們的連線還在（正在連或已連上）
    bool activated = false;  ///< NM 說已連上
    bool has_ip = false;  ///< 介面拿到 IPv4 位址
    std::uint32_t reason = 0;  ///< 最近一次失敗的 NMDeviceStateReason（0＝沒有）
  };

  enum class act_e {
    none,
    activate,  ///< 重新挑網卡、建暫時設定、連線
    leave,  ///< 存活期限到了：離開熱點、刪設定、收工
  };

  enum class phase_e {
    idle,
    joining,
    joined,
    left,
    given_up,
  };

  struct step_t {
    act_e act = act_e::none;
    bool publish = false;
    std::uint8_t state = 0;
    std::uint8_t flags = 0;
    std::uint32_t reason = 0;
  };

  class join_tracker_t {
  public:
    explicit join_tracker_t(tracker_cfg_t cfg = {}):
        cfg_(cfg) {
    }

    /// connect 剛發出第一次連線（或沿用已經連著的那張）之後呼叫
    void arm(clock::time_point now) {
      phase_ = phase_e::joining;
      armed_at_ = now;
      last_attempt_ = now;
      phase_at_ = now;
      alive_until_ = now + cfg_.alive;
      attempts_ = 1;
      seen_ = false;
      ever_joined_ = false;
      last_reason_ = 0;
    }

    void keepalive(clock::time_point now) {
      if (phase_ != phase_e::idle) {
        alive_until_ = now + cfg_.alive;
      }
    }

    /// 頭盔關了熱點、查詢、或 cancel_pending 判定要停：下一步就離開
    void expire() {
      alive_until_ = {};
    }

    void note_attempt(clock::time_point now) {
      last_attempt_ = now;
      if (attempts_ < 255) {
        ++attempts_;
      }
    }

    step_t step(clock::time_point now, const obs_t &o) {
      step_t out;
      if (phase_ == phase_e::idle) {
        return out;
      }
      if (now >= alive_until_) {
        phase_ = phase_e::idle;
        out.act = act_e::leave;
        return out;
      }
      if (o.reason != 0) {
        last_reason_ = o.reason;
        if (reason_seen(o.reason)) {
          seen_ = true;
        }
      }
      if (o.engaged && o.activated && o.has_ip) {
        if (phase_ != phase_e::joined) {
          phase_ = phase_e::joined;
          phase_at_ = now;
          ever_joined_ = true;
          return pub(out, HS_JOINED, 0);
        }
        return out;
      }
      if (o.engaged) {
        // §REVIEW-1215 R009：不修——在這裡套 40 秒判定會每隔 slow_gap 打斷一條還在連線中的連線（呼叫端重試前會先離開），狀態機的改動沒有測試案例也沒有實機驗過。
        return out;  // 正在連、或連上了還在拿位址：等
      }
      // 我們的連線不在了（失敗、被斷、網卡被拔）
      if (phase_ == phase_e::joined) {
        phase_ = phase_e::left;
        phase_at_ = now;
        out.act = act_e::activate;
        return pub(out, HS_LEFT, last_reason_);
      }
      const auto gap = phase_ == phase_e::given_up ? cfg_.slow_gap : cfg_.retry_gap;
      if (phase_ == phase_e::joining && now - armed_at_ >= cfg_.join_window) {
        phase_ = phase_e::given_up;
        phase_at_ = now;
        pub(out, seen_ ? HS_FAILED : HS_UNREACHABLE, last_reason_);
      } else if (phase_ == phase_e::left && now - phase_at_ >= cfg_.join_window) {
        phase_ = phase_e::given_up;
        phase_at_ = now;
        pub(out, HS_GAVE_UP, last_reason_);
      }
      if (now - last_attempt_ >= gap) {
        out.act = act_e::activate;
      }
      return out;
    }

    phase_e phase() const {
      return phase_;
    }

    bool ever_joined() const {
      return ever_joined_;
    }

    std::uint8_t attempts() const {
      return attempts_;
    }

    bool seen() const {
      return seen_;
    }

    clock::time_point armed_at() const {
      return armed_at_;
    }

  private:
    step_t &pub(step_t &out, std::uint8_t state, std::uint32_t reason) {
      out.publish = true;
      out.state = state;
      out.flags = seen_ ? HS_F_SEEN : 0;
      out.reason = reason;
      return out;
    }

    tracker_cfg_t cfg_;
    phase_e phase_ = phase_e::idle;
    clock::time_point armed_at_ {};
    clock::time_point last_attempt_ {};
    clock::time_point phase_at_ {};
    clock::time_point alive_until_ {};
    std::uint8_t attempts_ = 0;
    bool seen_ = false;
    bool ever_joined_ = false;
    std::uint32_t last_reason_ = 0;
  };

  // ---------------------------------------------------------------------------------------------
  // §VR-HOTSPOT-6G-HIDDEN-1214：釘頻與掃描結果摘要
  // 12-14 CachyOS（Intel AX210）四場都在 NM「association took too long／ssid-not-found」放棄，wpa_supplicant 一直停在
  // scanning、從沒看到熱點。這台的 6 GHz 全部是 no-IR（被動掃描），NM 清單裡的 6 GHz BSS 只有家用路由器那幾個；
  // 頭盔熱點（隱藏 SSID、只有 6 GHz、沒有 2.4/5 GHz 的鄰居報告帶出來）在 6135 MHz 一次都沒出現。
  //   - 釘頻：client 有送頻道（TLV 的 channel 欄位，舊 client 是 0）時，在暫時連線設定加 band＋channel，
  //     NM 會交給 wpa_supplicant 的 freq_list，只挑那個頻率上的 BSS。頻道是 0 就不釘、不猜。
  //   - 摘要：判定連不到時，把 NM 看到的 AP 清單整理成一行 log（不印 SSID、BSSID），分辨「6135 上什麼都沒聽到」
  //     （距離／RF／驅動沒掃）與「聽到隱藏 BSS 但沒問出名字」（no-IR 不能主動 probe）。
  // ---------------------------------------------------------------------------------------------

  /// TLV 的 band（VipleVr.h 的 VIPLE_VR_HOTSPOT_BAND_*；0＝未知，server 一向當 6 GHz）
  constexpr std::uint8_t kBand2G = 2;
  constexpr std::uint8_t kBand5G = 5;
  constexpr std::uint8_t kBand6G = 6;

  /// 頻道 → 中心頻率（MHz）。不合法回 0
  inline std::uint32_t channel_freq(std::uint8_t band, std::uint32_t ch) {
    if (band == kBand6G || band == 0) {
      if (ch == 2) {
        return 5935;
      }
      if (ch >= 1 && ch <= 233 && ch % 4 == 1) {
        return 5950 + 5 * ch;
      }
      return 0;
    }
    if (band == kBand5G) {
      return ch >= 32 && ch <= 177 ? 5000 + 5 * ch : 0;
    }
    if (band == kBand2G) {
      if (ch >= 1 && ch <= 13) {
        return 2407 + 5 * ch;
      }
      return ch == 14 ? 2484 : 0;
    }
    return 0;
  }

  /// 頻率屬於哪個頻段（kBand*；不認得回 0）
  inline std::uint8_t freq_band(std::uint32_t mhz) {
    if (mhz >= 2400 && mhz < 2500) {
      return kBand2G;
    }
    if (mhz >= 5150 && mhz < 5925) {
      return kBand5G;
    }
    if (mhz >= 5925 && mhz <= 7125) {
      return kBand6G;
    }
    return 0;
  }

  struct wifi_pin_t {
    const char *nm_band = nullptr;  ///< NM 的 802-11-wireless.band（"6GHz"、"a"、"bg"）；nullptr＝不釘
    std::uint32_t channel = 0;
    std::uint32_t freq = 0;  ///< MHz，log 與掃描摘要用
  };

  /// client 給了合法頻道才釘（頻段＋頻道一起）；沒給或不合法就不釘
  inline wifi_pin_t plan_pin(std::uint8_t band, std::uint8_t channel) {
    wifi_pin_t p;
    const auto f = channel_freq(band, channel);
    if (channel == 0 || f == 0) {
      return p;
    }
    p.nm_band = (band == kBand6G || band == 0) ? "6GHz" : band == kBand5G ? "a" : "bg";
    p.channel = channel;
    p.freq = f;
    return p;
  }

  /// 同一個頻段（0＝不知道，當 6 GHz）
  inline bool same_band(std::uint8_t a, std::uint8_t b) {
    return a == b || (band_is_6ghz(a) && band_is_6ghz(b));
  }

  /**
   * @brief §HOTSPOT-5G-FALLBACK：同一個 SSID 的新 INFO 能不能沿用上一輪的連線。
   * @details 頭盔把熱點從 6 GHz 換到 5 GHz 時 SSID、金鑰、BSSID 都一樣，只看 SSID 會沿用釘在舊頻道的設定。頻段或頻道變了就要重新連；
   *          頻道有一邊是 0（不知道）時不算變。
   */
  inline bool can_reuse_round(std::uint8_t old_band, std::uint8_t old_channel, std::uint8_t band, std::uint8_t channel) {
    return same_band(old_band, band) && (old_channel == 0 || channel == 0 || old_channel == channel);
  }

  /// 看門狗重連時釘哪個頻道（0＝不釘）。5 GHz 的熱點跟著頭盔的家用 Wi-Fi 走，頭盔漫遊之後頻道就不是 INFO 說的那個，
  /// 一直釘著舊的會連不回來；5 GHz 可以主動掃描，不釘也找得到。6 GHz 照舊釘（§VR-HOTSPOT-6G-HIDDEN-1214）
  inline std::uint8_t retry_channel(std::uint8_t band, std::uint8_t channel) {
    return band == kBand5G ? 0 : channel;
  }

  /// NM AccessPoint 的一筆觀察（vr_linux_hotspot.cpp 從 D-Bus 讀；SSID 只拿長度與是否等於熱點，不保留內容）
  struct ap_obs_t {
    std::uint32_t freq = 0;
    std::uint8_t strength = 0;  ///< NM 的 0–100
    std::uint32_t ssid_len = 0;
    bool ssid_match = false;
  };

  struct scan_view_t {
    int total = 0;
    int band_n = 0;  ///< 熱點頻段上的 BSS 數
    int band_hidden = 0;
    int target_n = 0;  ///< 熱點頻率上的 BSS 數（不知道頻率時＝-1）
    int target_hidden = 0;
    int target_best = -1;  ///< 熱點頻率上最強的訊號（沒有＝-1）
    int match_n = 0;  ///< SSID 對得上的 BSS 數（任何頻率）
    std::string band_freqs;  ///< 熱點頻段上各頻率的數量，例如 "6375x2(h1)"
  };

  /// target_freq＝0 表示不知道熱點在哪個頻率（client 沒送頻道）
  inline scan_view_t summarize_scan(const std::vector<ap_obs_t> &aps, std::uint8_t band, std::uint32_t target_freq) {
    scan_view_t v;
    const std::uint8_t want = band == 0 ? kBand6G : band;
    if (target_freq == 0) {
      v.target_n = -1;
    }
    std::vector<std::pair<std::uint32_t, std::pair<int, int>>> per;  // freq → (數量, 隱藏)
    for (const auto &a : aps) {
      ++v.total;
      if (a.ssid_match) {
        ++v.match_n;
      }
      if (freq_band(a.freq) == want) {
        ++v.band_n;
        if (a.ssid_len == 0) {
          ++v.band_hidden;
        }
        auto it = std::find_if(per.begin(), per.end(), [&a](const auto &e) {
          return e.first == a.freq;
        });
        if (it == per.end()) {
          per.push_back({a.freq, {0, 0}});
          it = per.end() - 1;
        }
        ++it->second.first;
        if (a.ssid_len == 0) {
          ++it->second.second;
        }
      }
      if (target_freq != 0 && a.freq == target_freq) {
        ++v.target_n;
        if (a.ssid_len == 0) {
          ++v.target_hidden;
        }
        v.target_best = std::max<int>(v.target_best, a.strength);
      }
    }
    std::sort(per.begin(), per.end());
    for (const auto &e : per) {
      if (!v.band_freqs.empty()) {
        v.band_freqs += ',';
      }
      v.band_freqs += std::to_string(e.first) + "x" + std::to_string(e.second.first);
      if (e.second.second > 0) {
        v.band_freqs += "(h" + std::to_string(e.second.second) + ")";
      }
    }
    if (v.band_freqs.empty()) {
      v.band_freqs = "none";
    }
    return v;
  }
}  // namespace platf::linux_hotspot
