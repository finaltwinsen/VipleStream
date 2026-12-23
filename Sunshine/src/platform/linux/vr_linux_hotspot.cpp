/**
 * @file src/platform/linux/vr_linux_hotspot.cpp
 * @brief §HOTSPOT-LINUX（2026-12-07）：Linux 主機在 VR／平面場次自動讓無線網卡加入頭盔熱點（多連線的第二條專線）。
 *
 * 做法：NetworkManager 的 D-Bus（GIO；server 本來就連結 gio-2.0，不起 nmcli 子行程）。
 *   - 挑網卡：「閒著」（DISCONNECTED）的無線網卡優先，Valve 適配器（USB 28DE:2432）優先。規則在 vr_linux_hotspot_logic.h 的 pick_device。
 *   - §HOTSPOT-BORROW（2026-12-13，使用者決定）：沒有閒著的時候借用連著別的網路的那張（vr_hotspot_borrow_wifi，預設開），
 *     前提是這一場 client 的路徑不在那張卡上、而且活著（nvhttp 的 /launch、/resume 記下位址，borrow_ctx 對回網卡）。
 *     借用前記下原連線 UUID 與 Device.Autoconnect（標記檔也寫一份），借用期間暫停那張卡的 autoconnect；結束時明確啟用原連線，
 *     被 kill／當掉則由下一次啟動的 startup_recover 接回。
 *   - 暫時連線設定：AddAndActivateConnection2，persist=volatile（只在記憶體、斷線就自動刪）、
 *     bind-activation=dbus-client（server 的 D-Bus 連線一斷——包括被 kill、當掉——NetworkManager 就把它斷開並刪掉）。
 *     不自動連線、不設預設路由、不收 DNS。connection.permissions 只給 server 這個使用者。
 *     舊版 NetworkManager 沒有 AddAndActivateConnection2 時退回 AddConnectionUnsaved＋ActivateConnection（一樣不寫硬碟）。
 *   - 標記檔 <appdata>/vr_hotspot.marker 記這一輪的 UUID（不含 SSID、金鑰）；啟動時看到就刪掉那一筆設定（只刪名稱對得上的）。
 *   - 拿到位址之後多連線自己會看到（stream.cpp 的 §VR-MULTILINK-HOTADD 每秒列一次網卡），不必另外通知。
 *   - 權限：NetworkManager 的 polkit 動作 network-control 與 settings.modify.own。server 若是 system unit（例如 KMS 擷取用的
 *     viplestream-server-kms.service，User＝桌面使用者），行程不在任何 logind 工作階段裡，polkit 預設要管理員認證 → 拒絕。
 *     這時回 UNSUPPORTED、記一次 log（附需要的 polkit 規則在 docs/linux_hotspot.md），場次照常單路。
 *   - §HOTSPOT-5G-FALLBACK（2026-12-22）：熱點在 6 GHz 時，連線前先向 nl80211 問網卡能不能用那個頻道（vr_linux_nl80211.h）。
 *     不能用就馬上回 UNREACHABLE＋NEED_5GHZ，不連、不借；頭盔把熱點換到 5 GHz 之後會再送一次 INFO，照新的頻段連。
 *
 * 安全：SSID 與金鑰不進 log；金鑰在離開熱點時清掉（GLib 內部的 GVariant 副本無法清，見 docs）。
 */
#include "vr_linux_hotspot.h"

#include "vr_linux_hotspot_logic.h"

// standard includes
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pwd.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// lib includes
#include <gio/gio.h>
#include <moonlight-common-c/src/VipleVr.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/stream_read.h"

using namespace std::literals;

namespace platf {
  namespace lh = linux_hotspot;

  static_assert(lh::HS_UNSUPPORTED == VIPLE_VR_HS_UNSUPPORTED && lh::HS_NO_ADAPTER == VIPLE_VR_HS_NO_ADAPTER && lh::HS_READY == VIPLE_VR_HS_READY &&
                lh::HS_TRYING == VIPLE_VR_HS_TRYING && lh::HS_JOINED == VIPLE_VR_HS_JOINED && lh::HS_UNREACHABLE == VIPLE_VR_HS_UNREACHABLE &&
                lh::HS_FAILED == VIPLE_VR_HS_FAILED && lh::HS_LEFT == VIPLE_VR_HS_LEFT && lh::HS_GAVE_UP == VIPLE_VR_HS_GAVE_UP &&
                lh::HS_F_SEEN == VIPLE_VR_HS_F_SEEN && lh::HS_F_NEED_5GHZ == VIPLE_VR_HS_F_NEED_5GHZ,
                "hotspot state values must match VipleVr.h");

  namespace {
    constexpr const char *kNm = "org.freedesktop.NetworkManager";
    constexpr const char *kNmPath = "/org/freedesktop/NetworkManager";
    constexpr const char *kNmSettingsPath = "/org/freedesktop/NetworkManager/Settings";
    constexpr const char *kIfDevice = "org.freedesktop.NetworkManager.Device";
    constexpr const char *kIfWireless = "org.freedesktop.NetworkManager.Device.Wireless";
    constexpr const char *kIfActive = "org.freedesktop.NetworkManager.Connection.Active";
    constexpr const char *kIfSettings = "org.freedesktop.NetworkManager.Settings";
    constexpr const char *kIfSettingsConn = "org.freedesktop.NetworkManager.Settings.Connection";
    constexpr const char *kIfAp = "org.freedesktop.NetworkManager.AccessPoint";
    constexpr int kTimeoutMs = 3000;

    // ---------------------------------------------------------------------------------------------
    // D-Bus 小工具
    // ---------------------------------------------------------------------------------------------

    /// 系統匯流排的共用連線（行程存活期間都留著；bind-activation 綁的就是這條連線）
    GDBusConnection *bus() {
      static std::mutex m;
      static GDBusConnection *conn = nullptr;
      std::lock_guard lk(m);
      if (!conn) {
        GError *err = nullptr;
        conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
        if (err) {
          g_error_free(err);
        }
      }
      return conn;
    }

    struct call_err_t {
      bool failed = false;
      bool permission = false;  ///< NetworkManager 回 PermissionDenied（polkit 拒絕）
      bool unknown_method = false;
      bool unknown_object = false;
      std::string message;
    };

    void fill_err(GError *err, call_err_t *out) {
      if (!out || !err) {
        return;
      }
      out->failed = true;
      out->unknown_method = g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD);
      out->unknown_object = g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT) ||
                            g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE);
      if (gchar *remote = g_dbus_error_get_remote_error(err)) {
        const std::string name(remote);
        out->permission = name.find("PermissionDenied") != std::string::npos;
        out->unknown_object = out->unknown_object || name.find("UnknownObject") != std::string::npos ||
                              name.find("UnknownConnection") != std::string::npos;
        g_free(remote);
      }
      // §REVIEW-1224 S4-6：錯誤文字會帶連線設定的名稱（通常就是 Wi-Fi 名稱），log 不寫
      out->message = err->message ? lh::mask_connection_name(err->message) : "?";
    }

    /// 同步呼叫。params 是浮動參照（呼叫後由 GDBus 接手）。回傳要 g_variant_unref；失敗回 nullptr
    GVariant *call(const char *path, const char *iface, const char *method, GVariant *params, const GVariantType *reply, call_err_t *err = nullptr) {
      GDBusConnection *b = bus();
      if (!b) {
        if (params) {
          g_variant_unref(g_variant_ref_sink(params));
        }
        if (err) {
          err->failed = true;
          err->message = "no system bus";
        }
        return nullptr;
      }
      GError *e = nullptr;
      GVariant *r = g_dbus_connection_call_sync(b, kNm, path, iface, method, params, reply, G_DBUS_CALL_FLAGS_NONE, kTimeoutMs, nullptr, &e);
      if (!r) {
        fill_err(e, err);
        if (e) {
          g_error_free(e);
        }
      }
      return r;
    }

    /// 讀一個屬性，回傳拆掉 variant 外殼的值（要 unref）；失敗回 nullptr
    GVariant *prop(const std::string &path, const char *iface, const char *name, call_err_t *err = nullptr) {
      GVariant *r = call(path.c_str(), "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", iface, name), G_VARIANT_TYPE("(v)"), err);
      if (!r) {
        return nullptr;
      }
      GVariant *v = nullptr;
      g_variant_get(r, "(v)", &v);
      g_variant_unref(r);
      return v;
    }

    std::optional<std::uint32_t> prop_u(const std::string &path, const char *iface, const char *name) {
      GVariant *v = prop(path, iface, name);
      if (!v) {
        return std::nullopt;
      }
      std::optional<std::uint32_t> out;
      if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
        out = g_variant_get_uint32(v);
      }
      g_variant_unref(v);
      return out;
    }

    std::string prop_s(const std::string &path, const char *iface, const char *name) {
      GVariant *v = prop(path, iface, name);
      if (!v) {
        return {};
      }
      std::string out;
      if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH)) {
        out = g_variant_get_string(v, nullptr);
      }
      g_variant_unref(v);
      return out;
    }

    bool nm_running() {
      return !prop_s(kNmPath, kNm, "Version").empty();
    }

    /// polkit 是否允許 server 自己（不經任何認證代理）建立並啟用連線
    bool nm_permitted() {
      GVariant *r = call(kNmPath, kNm, "GetPermissions", nullptr, G_VARIANT_TYPE("(a{ss})"));
      if (!r) {
        return false;
      }
      bool control = false;
      bool own = false;
      GVariantIter *it = nullptr;
      g_variant_get(r, "(a{ss})", &it);
      const gchar *k = nullptr;
      const gchar *v = nullptr;
      while (g_variant_iter_loop(it, "{&s&s}", &k, &v)) {
        if (std::string_view(k) == "org.freedesktop.NetworkManager.network-control") {
          control = std::string_view(v) == "yes";
        } else if (std::string_view(k) == "org.freedesktop.NetworkManager.settings.modify.own") {
          own = std::string_view(v) == "yes";
        }
      }
      g_variant_iter_free(it);
      g_variant_unref(r);
      return control && own;
    }

    std::string read_line(const std::filesystem::path &p) {
      std::ifstream in(p);
      std::string s;
      std::getline(in, s);
      return s;
    }

    /// sysfs 的 USB VID／PID（Udi 是 /sys/devices/.../net/<iface>；device 指到 USB 介面，上一層是 USB 裝置）
    void read_usb_ids(const std::string &udi, lh::nm_device_t &d) {
      if (udi.rfind("/sys/", 0) != 0) {
        return;
      }
      std::error_code ec;
      const auto intf = std::filesystem::canonical(std::filesystem::path(udi) / "device", ec);
      if (ec) {
        return;
      }
      const auto usb = intf.parent_path();
      d.usb_vid = lh::parse_hex16(read_line(usb / "idVendor"));
      d.usb_pid = lh::parse_hex16(read_line(usb / "idProduct"));
    }

    bool ap_ssid_is(const std::string &ap_path, const std::string &ssid) {
      if (ssid.empty() || ap_path.empty() || ap_path == "/") {
        return false;
      }
      GVariant *v = prop(ap_path, kIfAp, "Ssid");
      if (!v) {
        return false;
      }
      gsize n = 0;
      const void *data = g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING) ? g_variant_get_fixed_array(v, &n, 1) : nullptr;
      const bool same = data && n == ssid.size() && std::memcmp(data, ssid.data(), n) == 0;
      g_variant_unref(v);
      return same;
    }

    std::vector<lh::nm_device_t> list_devices(const std::string &ssid, const std::string &our_uuid) {
      std::vector<lh::nm_device_t> out;
      GVariant *r = call(kNmPath, kNm, "GetDevices", nullptr, G_VARIANT_TYPE("(ao)"));
      if (!r) {
        return out;
      }
      GVariantIter *it = nullptr;
      g_variant_get(r, "(ao)", &it);
      const gchar *p = nullptr;
      std::vector<std::string> paths;
      while (g_variant_iter_loop(it, "&o", &p)) {
        paths.emplace_back(p);
      }
      g_variant_iter_free(it);
      g_variant_unref(r);

      for (const auto &path : paths) {
        lh::nm_device_t d;
        d.path = path;
        d.type = prop_u(path, kIfDevice, "DeviceType").value_or(0);
        if (d.type != lh::kNmDeviceTypeWifi) {
          continue;
        }
        d.iface = prop_s(path, kIfDevice, "Interface");
        d.state = prop_u(path, kIfDevice, "State").value_or(0);
        d.caps = prop_u(path, kIfWireless, "WirelessCapabilities").value_or(0);
        read_usb_ids(prop_s(path, kIfDevice, "Udi"), d);
        const auto ac = prop_s(path, kIfDevice, "ActiveConnection");
        if (!ac.empty() && ac != "/") {
          const auto uuid = prop_s(ac, kIfActive, "Uuid");
          d.ours = (!our_uuid.empty() && uuid == our_uuid) || prop_s(ac, kIfActive, "Id") == lh::kConnId;
          d.on_target = ap_ssid_is(prop_s(path, kIfWireless, "ActiveAccessPoint"), ssid);
        }
        out.push_back(std::move(d));
      }
      return out;
    }

    // ---------------------------------------------------------------------------------------------
    // §HOTSPOT-5G-FALLBACK：網卡能不能用熱點的 6 GHz 頻道（generic netlink，不需要 root）
    // ---------------------------------------------------------------------------------------------

    /// 送一則 netlink 請求、收到回答完整為止（dump 收到 DONE；單則收到 family id）。失敗或逾時回 false
    bool nl_roundtrip(int fd, const std::vector<std::uint8_t> &req, std::uint16_t family, std::uint32_t seq, bool dump, lh::nl::reply_t &out) {
      sockaddr_nl kernel {};
      kernel.nl_family = AF_NETLINK;
      if (sendto(fd, req.data(), req.size(), 0, reinterpret_cast<sockaddr *>(&kernel), sizeof(kernel)) != static_cast<ssize_t>(req.size())) {
        return false;
      }
      std::vector<std::uint8_t> buf(64 * 1024);
      const auto deadline = lh::clock::now() + 2s;
      while (lh::clock::now() < deadline) {
        sockaddr_nl from {};
        socklen_t fl = sizeof(from);
        const auto n = recvfrom(fd, buf.data(), buf.size(), MSG_TRUNC, reinterpret_cast<sockaddr *>(&from), &fl);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          return false;  // 逾時（SO_RCVTIMEO）或緩衝區滿：不可信
        }
        if (from.nl_pid != 0) {
          continue;  // 不是核心送的
        }
        if (static_cast<std::size_t>(n) > buf.size()) {
          return false;  // 截斷
        }
        lh::nl::parse_datagram({buf.data(), static_cast<std::size_t>(n)}, family, seq, out);
        if (out.failed) {
          return false;
        }
        if (dump ? out.done : out.family_id != 0) {
          return true;
        }
      }
      return false;
    }

    /// mhz＝0：不知道頻道，看整個 6 GHz。任何一步失敗都回 unknown（照舊連連看，不誤判）
    lh::nl::six_ghz_e query_six_ghz(const std::string &iface, std::uint32_t mhz) {
      const auto ifindex = if_nametoindex(iface.c_str());
      if (ifindex == 0) {
        return lh::nl::six_ghz_e::unknown;
      }
      const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
      if (fd < 0) {
        return lh::nl::six_ghz_e::unknown;
      }
      const timeval tv {1, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      auto result = lh::nl::six_ghz_e::unknown;
      lh::nl::reply_t fam;
      lh::nl::reply_t wiphy;
      if (nl_roundtrip(fd, lh::nl::request_family(1), lh::nl::kGenlIdCtrl, 1, false, fam) &&
          nl_roundtrip(fd, lh::nl::request_wiphy(fam.family_id, 2, ifindex), fam.family_id, 2, true, wiphy)) {
        result = lh::nl::judge_6ghz(wiphy, mhz);
      }
      close(fd);
      return result;
    }

    bool iface_has_ipv4(const std::string &iface) {
      if (iface.empty()) {
        return false;
      }
      ifaddrs *ifa = nullptr;
      if (getifaddrs(&ifa) != 0) {
        return false;
      }
      bool found = false;
      for (auto *p = ifa; p && !found; p = p->ifa_next) {
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET && p->ifa_name && iface == p->ifa_name) {
          const auto a = ntohl(reinterpret_cast<sockaddr_in *>(p->ifa_addr)->sin_addr.s_addr);
          found = (a >> 16) != 0xA9FE;  // 169.254／16 不算
        }
      }
      freeifaddrs(ifa);
      return found;
    }

    // ---------------------------------------------------------------------------------------------
    // §HOTSPOT-BORROW：client 的路徑在哪張卡上
    // ---------------------------------------------------------------------------------------------

    struct client_note_t {
      std::mutex m;
      std::string local_addr;  ///< client 連進來的本機位址（/launch、/resume 的 local_endpoint）
      std::string peer_addr;  ///< client 的位址
    };

    client_note_t &client_note() {
      static client_note_t *const n = new client_note_t;
      return *n;
    }

    /// 把數字位址轉成 sockaddr；失敗回 false
    bool to_sockaddr(const std::string &addr, sockaddr_storage &ss, socklen_t &len) {
      std::memset(&ss, 0, sizeof(ss));
      auto *v4 = reinterpret_cast<sockaddr_in *>(&ss);
      if (inet_pton(AF_INET, addr.c_str(), &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        len = sizeof(sockaddr_in);
        return true;
      }
      std::string a = addr;
      std::string scope;
      if (const auto pct = a.find('%'); pct != std::string::npos) {
        scope = a.substr(pct + 1);
        a.resize(pct);
      }
      auto *v6 = reinterpret_cast<sockaddr_in6 *>(&ss);
      if (inet_pton(AF_INET6, a.c_str(), &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        if (!scope.empty()) {
          v6->sin6_scope_id = if_nametoindex(scope.c_str());
        }
        len = sizeof(sockaddr_in6);
        return true;
      }
      return false;
    }

    bool same_addr(const sockaddr *a, const sockaddr_storage &b) {
      if (!a || a->sa_family != b.ss_family) {
        return false;
      }
      if (a->sa_family == AF_INET) {
        return reinterpret_cast<const sockaddr_in *>(a)->sin_addr.s_addr == reinterpret_cast<const sockaddr_in *>(&b)->sin_addr.s_addr;
      }
      if (a->sa_family == AF_INET6) {
        return std::memcmp(&reinterpret_cast<const sockaddr_in6 *>(a)->sin6_addr, &reinterpret_cast<const sockaddr_in6 *>(&b)->sin6_addr, sizeof(in6_addr)) == 0;
      }
      return false;
    }

    /// 這個本機位址在哪張網卡上（up／running 一併回傳）。找不到回空字串
    std::string iface_of_local(const sockaddr_storage &addr, bool *running) {
      ifaddrs *ifa = nullptr;
      if (getifaddrs(&ifa) != 0) {
        return {};
      }
      std::string out;
      for (auto *p = ifa; p; p = p->ifa_next) {
        if (p->ifa_name && same_addr(p->ifa_addr, addr)) {
          out = p->ifa_name;
          if (running) {
            *running = (p->ifa_flags & IFF_UP) && (p->ifa_flags & IFF_RUNNING);
          }
          break;
        }
      }
      freeifaddrs(ifa);
      return out;
    }

    /// 核心選路到 client 位址時用的來源位址（UDP connect 不送封包）。失敗回 false
    bool route_source(const sockaddr_storage &peer, socklen_t len, sockaddr_storage &src) {
      const int fd = socket(peer.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
      if (fd < 0) {
        return false;
      }
      sockaddr_storage dst = peer;
      if (dst.ss_family == AF_INET) {
        reinterpret_cast<sockaddr_in *>(&dst)->sin_port = htons(9);
      } else {
        reinterpret_cast<sockaddr_in6 *>(&dst)->sin6_port = htons(9);
      }
      bool ok = connect(fd, reinterpret_cast<sockaddr *>(&dst), len) == 0;
      socklen_t sl = sizeof(src);
      ok = ok && getsockname(fd, reinterpret_cast<sockaddr *>(&src), &sl) == 0;
      close(fd);
      return ok;
    }

    /// 借用條件：client 連進來的本機位址所在網卡＋路由到 client 的出口網卡，兩張都要 up／running
    lh::borrow_ctx_t borrow_ctx() {
      lh::borrow_ctx_t c;
      c.allowed = config::vr.hotspot_borrow_wifi;
      std::string local, peer;
      {
        auto &n = client_note();
        std::lock_guard lk(n.m);
        local = n.local_addr;
        peer = n.peer_addr;
      }
      if (local.empty() || peer.empty()) {
        return c;
      }
      sockaddr_storage la {}, pa {}, src {};
      socklen_t ll = 0, pl = 0;
      if (!to_sockaddr(local, la, ll) || !to_sockaddr(peer, pa, pl)) {
        return c;
      }
      bool alive_local = false;
      bool alive_route = false;
      const auto li = iface_of_local(la, &alive_local);
      std::string ri;
      if (route_source(pa, pl, src)) {
        ri = iface_of_local(src, &alive_route);
      }
      if (li.empty() || ri.empty()) {
        return c;  // 對不到網卡：不借
      }
      c.client_ifaces.push_back(li);
      if (ri != li) {
        c.client_ifaces.push_back(ri);
      }
      c.client_path_alive = alive_local && alive_route;
      return c;
    }

    std::string join_ifaces(const std::vector<std::string> &v) {
      std::string s;
      for (const auto &i : v) {
        s += (s.empty() ? "" : "+") + i;
      }
      return s.empty() ? "?" : s;
    }

    // ---------------------------------------------------------------------------------------------
    // §HOTSPOT-BORROW：Device.Autoconnect（執行期的值，NetworkManager 不寫進設定檔）
    // ---------------------------------------------------------------------------------------------

    std::optional<bool> dev_autoconnect(const std::string &dev_path) {
      GVariant *v = prop(dev_path, kIfDevice, "Autoconnect");
      if (!v) {
        return std::nullopt;
      }
      std::optional<bool> out;
      if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN)) {
        out = g_variant_get_boolean(v) != FALSE;
      }
      g_variant_unref(v);
      return out;
    }

    bool set_dev_autoconnect(const std::string &dev_path, bool on, call_err_t *err = nullptr) {
      GVariant *r = call(dev_path.c_str(), "org.freedesktop.DBus.Properties", "Set", g_variant_new("(ssv)", kIfDevice, "Autoconnect", g_variant_new_boolean(on ? TRUE : FALSE)), nullptr, err);
      if (!r) {
        return false;
      }
      g_variant_unref(r);
      return true;
    }

    /// 網卡目前的連線 UUID（沒有回空字串）
    std::string dev_active_uuid(const std::string &dev_path) {
      const auto ac = prop_s(dev_path, kIfDevice, "ActiveConnection");
      if (ac.empty() || ac == "/") {
        return {};
      }
      return prop_s(ac, kIfActive, "Uuid");
    }

    std::string dev_path_of_iface(const std::string &iface) {
      if (iface.empty()) {
        return {};
      }
      GVariant *r = call(kNmPath, kNm, "GetDeviceByIpIface", g_variant_new("(s)", iface.c_str()), G_VARIANT_TYPE("(o)"));
      if (!r) {
        return {};
      }
      const gchar *p = nullptr;
      g_variant_get(r, "(&o)", &p);
      std::string out = p ? p : "";
      g_variant_unref(r);
      return out;
    }

    /// 熱點 AP 的 BSSID（6 bytes）。讀不到回空
    std::string active_bssid(const std::string &dev_path) {
      const auto ap = prop_s(dev_path, kIfWireless, "ActiveAccessPoint");
      if (ap.empty() || ap == "/") {
        return {};
      }
      const auto hw = prop_s(ap, kIfAp, "HwAddress");
      std::string out;
      unsigned v[6];
      if (std::sscanf(hw.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
        for (unsigned x : v) {
          out.push_back(static_cast<char>(x));
        }
      }
      return out;
    }

    /// §VR-HOTSPOT-6G-HIDDEN-1214：判定連不到時，把 NM 在這張卡上看到的 AP 整理成一行 log。只讀屬性（不需要 wifi.scan 權限），
    /// 不印 SSID、BSSID：SSID 只比對是不是熱點、記長度（0＝隱藏）
    void log_scan_view(const std::string &dev_path, const std::string &iface, const std::string &ssid, std::uint8_t band, std::uint8_t channel) {
      if (dev_path.empty()) {
        return;
      }
      GVariant *r = call(dev_path.c_str(), kIfWireless, "GetAllAccessPoints", nullptr, G_VARIANT_TYPE("(ao)"));
      if (!r) {
        return;
      }
      std::vector<std::string> paths;
      GVariantIter *it = nullptr;
      g_variant_get(r, "(ao)", &it);
      const gchar *p = nullptr;
      while (g_variant_iter_loop(it, "&o", &p)) {
        paths.emplace_back(p);
      }
      g_variant_iter_free(it);
      g_variant_unref(r);

      std::vector<lh::ap_obs_t> aps;
      for (const auto &ap : paths) {
        lh::ap_obs_t o;
        o.freq = prop_u(ap, kIfAp, "Frequency").value_or(0);
        if (GVariant *v = prop(ap, kIfAp, "Strength")) {
          if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTE)) {
            o.strength = g_variant_get_byte(v);
          }
          g_variant_unref(v);
        }
        if (GVariant *v = prop(ap, kIfAp, "Ssid")) {
          gsize n = 0;
          const void *data = g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING) ? g_variant_get_fixed_array(v, &n, 1) : nullptr;
          o.ssid_len = static_cast<std::uint32_t>(n);
          o.ssid_match = data && !ssid.empty() && n == ssid.size() && std::memcmp(data, ssid.data(), n) == 0;
          g_variant_unref(v);
        }
        aps.push_back(o);
      }
      const auto target = lh::channel_freq(band, channel);
      const auto v = lh::summarize_scan(aps, band, channel == 0 ? 0 : target);

      // LastScan：CLOCK_BOOTTIME 的毫秒（-1＝還沒掃過）
      long long scan_age_ms = -1;
      if (GVariant *ls = prop(dev_path, kIfWireless, "LastScan")) {
        if (g_variant_is_of_type(ls, G_VARIANT_TYPE_INT64)) {
          const auto last = g_variant_get_int64(ls);
          timespec ts {};
          if (last >= 0 && clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
            scan_age_ms = static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000 - last;
          }
        }
        g_variant_unref(ls);
      }
      std::ostringstream os;
      os << "[VIPLE-VR-HOTSPOT] " << iface << ": scan view (§VR-HOTSPOT-6G-HIDDEN-1214) last_scan=" << scan_age_ms << " ms ago, " << v.total << " BSS, "
         << (int) (band == 0 ? lh::kBand6G : band) << " GHz band: " << v.band_n << " (hidden " << v.band_hidden << ") at " << v.band_freqs << "; ";
      if (target != 0 && channel != 0) {
        os << "hotspot channel " << (int) channel << " (" << target << " MHz): " << v.target_n << " BSS (hidden " << v.target_hidden << ", best " << v.target_best << "%)";
      } else {
        os << "hotspot channel unknown";
      }
      os << "; SSID matches " << v.match_n;
      if (v.match_n == 0) {
        os << (v.target_n > 0 && v.target_hidden > 0 ? " - a hidden BSS is on the hotspot channel but never answered with its name (no active probe on a no-IR channel?)" :
               v.target_n == 0                       ? " - nothing heard on the hotspot channel (range / walls, or the card does not scan it)" :
                                                       "");
      }
      BOOST_LOG(info) << os.str();
    }

    std::string new_uuid() {
      auto s = read_line("/proc/sys/kernel/random/uuid");
      return s.size() == 36 ? s : std::string {};
    }

    std::filesystem::path marker_path() {
      return platf::appdata() / "vr_hotspot.marker";
    }

    // §REVIEW-1215 SV-R009：連線執行緒與看門狗執行緒都會寫／刪標記檔，共用同一個暫存檔名；用一把葉鎖序列化。
    std::mutex &marker_io_mutex() {
      static std::mutex m;
      return m;
    }

    /// 標記檔：我們的暫時連線 UUID＋（借用時）網卡名稱、原連線 UUID、原本的 Device.Autoconnect。不含 SSID、金鑰
    /// §REVIEW-1215 R009：原本沒有檢查寫入／rename 失敗也沒有 fsync，呼叫端無法在改網路狀態前發現標記檔沒寫成功。
    /// 改成暫存檔寫入＋fsync＋rename＋fsync 目錄，任何一步失敗都回 false。
    bool marker_write(const lh::marker_t &m) {
      std::lock_guard marker_lk(marker_io_mutex());
      const auto p = marker_path();
      const std::string tmp = p.string() + ".tmp";
      const std::string data = lh::marker_format(m);
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
      if (fd < 0) {
        return false;
      }
      std::size_t off = 0;
      bool ok = true;
      while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          ok = false;
          break;
        }
        if (n == 0) {
          ok = false;
          break;
        }
        off += static_cast<std::size_t>(n);
      }
      if (ok && ::fsync(fd) != 0) {
        ok = false;
      }
      if (::close(fd) != 0) {
        ok = false;
      }
      std::error_code ec;
      if (!ok) {
        std::filesystem::remove(tmp, ec);
        return false;
      }
      if (::rename(tmp.c_str(), p.c_str()) != 0) {
        std::filesystem::remove(tmp, ec);
        return false;
      }
      const int dfd = ::open(p.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (dfd < 0) {
        return false;
      }
      const int r = ::fsync(dfd);
      const int saved = errno;
      ::close(dfd);
      if (r != 0) {
        errno = saved;
        return false;
      }
      return true;
    }

    std::string read_all(const std::filesystem::path &p) {
      std::ifstream in(p);
      std::string s = stream_read::rest(in);
      if (s.size() > 4096) {
        s.resize(4096);
      }
      return s;
    }

    void marker_remove() {
      std::lock_guard marker_lk(marker_io_mutex());
      std::error_code ec;
      std::filesystem::remove(marker_path(), ec);
    }

    std::string current_user() {
      if (geteuid() == 0) {
        return {};  // root 不受 permissions 限制，也不需要
      }
      if (auto *pw = getpwuid(geteuid()); pw && pw->pw_name) {
        return pw->pw_name;
      }
      return {};
    }

    /// 暫時連線設定（浮動參照）。金鑰會被 GVariant 複製一份，那份由 GLib 釋放（清不到）
    GVariant *build_settings(const std::string &ssid, const std::string &key, std::uint8_t auth, const std::string &iface, const std::string &uuid, const std::string &bssid,
                             const lh::wifi_pin_t &pin) {
      GVariantBuilder con;
      g_variant_builder_init(&con, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&con, "{sv}", "id", g_variant_new_string(lh::kConnId));
      g_variant_builder_add(&con, "{sv}", "uuid", g_variant_new_string(uuid.c_str()));
      g_variant_builder_add(&con, "{sv}", "type", g_variant_new_string("802-11-wireless"));
      g_variant_builder_add(&con, "{sv}", "autoconnect", g_variant_new_boolean(FALSE));
      g_variant_builder_add(&con, "{sv}", "interface-name", g_variant_new_string(iface.c_str()));
      if (const auto user = current_user(); !user.empty()) {
        const std::string perm = "user:" + user + ":";
        const gchar *perms[] = {perm.c_str(), nullptr};
        g_variant_builder_add(&con, "{sv}", "permissions", g_variant_new_strv(perms, 1));
      }

      GVariantBuilder wifi;
      g_variant_builder_init(&wifi, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&wifi, "{sv}", "ssid", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, ssid.data(), ssid.size(), 1));
      g_variant_builder_add(&wifi, "{sv}", "mode", g_variant_new_string("infrastructure"));
      g_variant_builder_add(&wifi, "{sv}", "hidden", g_variant_new_boolean(TRUE));  // 頭盔熱點是隱藏的（softapmanager --hidden）
      g_variant_builder_add(&wifi, "{sv}", "powersave", g_variant_new_uint32(2));  // 關掉省電：串流延遲優先
      // §HOTSPOT-BORROW 調校（比照 Steam 適配器的 VR 模式）：同一個熱點上次連上時記下的 BSSID。目的是讓 NetworkManager
      // 不替這筆連線設 wpa_supplicant 的 bgscan、不漫遊（依 NM 原始碼的行為推定，2026-12-13 還沒實機驗過）。第一次連線還不知道 BSSID，
      // 不能先掃描（那要 wifi.scan 權限）；鎖了連不上時看門狗下一次會拿掉。頻寬（160 MHz）由 AP 決定，用戶端沒有可設的項目。
      if (bssid.size() == 6) {
        g_variant_builder_add(&wifi, "{sv}", "bssid", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bssid.data(), 6, 1));
      }
      // §VR-HOTSPOT-6G-HIDDEN-1214：client 送了熱點頻道時釘頻段＋頻道（NM 交給 wpa_supplicant 的 freq_list，只挑這個頻率上的 BSS）。
      // band 的 "6GHz" 要較新的 NetworkManager（1.58 實測可以）；舊版拒收時 add_and_activate 會拿掉釘頻再送一次。
      if (pin.nm_band && pin.channel != 0) {
        g_variant_builder_add(&wifi, "{sv}", "band", g_variant_new_string(pin.nm_band));
        g_variant_builder_add(&wifi, "{sv}", "channel", g_variant_new_uint32(pin.channel));
      }

      const bool sae = auth == VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE;
      GVariantBuilder sec;
      g_variant_builder_init(&sec, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&sec, "{sv}", "key-mgmt", g_variant_new_string(sae ? "sae" : "wpa-psk"));
      g_variant_builder_add(&sec, "{sv}", "psk", g_variant_new_string(key.c_str()));
      g_variant_builder_add(&sec, "{sv}", "pmf", g_variant_new_int32(sae ? 3 : 2));  // SAE 一定要 PMF（6 GHz 的規定）

      GVariantBuilder ip4;
      g_variant_builder_init(&ip4, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&ip4, "{sv}", "method", g_variant_new_string("auto"));
      g_variant_builder_add(&ip4, "{sv}", "never-default", g_variant_new_boolean(TRUE));  // 熱點不出網（noroute），不搶預設路由
      g_variant_builder_add(&ip4, "{sv}", "ignore-auto-dns", g_variant_new_boolean(TRUE));
      g_variant_builder_add(&ip4, "{sv}", "ignore-auto-routes", g_variant_new_boolean(TRUE));

      GVariantBuilder ip6;
      g_variant_builder_init(&ip6, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&ip6, "{sv}", "method", g_variant_new_string("ignore"));

      GVariantBuilder all;
      g_variant_builder_init(&all, G_VARIANT_TYPE("a{sa{sv}}"));
      g_variant_builder_add(&all, "{s@a{sv}}", "connection", g_variant_builder_end(&con));
      g_variant_builder_add(&all, "{s@a{sv}}", "802-11-wireless", g_variant_builder_end(&wifi));
      g_variant_builder_add(&all, "{s@a{sv}}", "802-11-wireless-security", g_variant_builder_end(&sec));
      g_variant_builder_add(&all, "{s@a{sv}}", "ipv4", g_variant_builder_end(&ip4));
      g_variant_builder_add(&all, "{s@a{sv}}", "ipv6", g_variant_builder_end(&ip6));
      return g_variant_builder_end(&all);
    }

    struct add_result_t {
      bool ok = false;
      bool permission = false;
      std::string conn_path;
      std::string ac_path;
      std::string error;
    };

    add_result_t add_and_activate(const std::string &dev_path, GVariant *settings) {
      add_result_t out;
      // §REVIEW-1215 R009：不成立——g_variant_ref_sink() 之後 settings 已非浮動參照，g_variant_new 的 @ 對它只是再加一份參照；
      // 756 的 unref 釋放的是 709 這一份，計數平衡。
      g_variant_ref_sink(settings);
      GVariantBuilder opt;
      g_variant_builder_init(&opt, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&opt, "{sv}", "persist", g_variant_new_string("volatile"));
      g_variant_builder_add(&opt, "{sv}", "bind-activation", g_variant_new_string("dbus-client"));
      call_err_t err;
      GVariant *r = call(kNmPath, kNm, "AddAndActivateConnection2", g_variant_new("(@a{sa{sv}}oo@a{sv})", settings, dev_path.c_str(), "/", g_variant_builder_end(&opt)),
                         G_VARIANT_TYPE("(ooa{sv})"), &err);
      if (r) {
        const gchar *c = nullptr;
        const gchar *a = nullptr;
        GVariant *extra = nullptr;
        g_variant_get(r, "(&o&o@a{sv})", &c, &a, &extra);
        if (extra) {
          g_variant_unref(extra);
        }
        out.ok = true;
        out.conn_path = c;
        out.ac_path = a;
        g_variant_unref(r);
      } else if (err.unknown_method) {
        // NetworkManager 1.16 以前：只放記憶體、不綁 D-Bus 連線（殘留靠標記檔清）
        call_err_t e2;
        GVariant *r2 = call(kNmSettingsPath, kIfSettings, "AddConnectionUnsaved", g_variant_new("(@a{sa{sv}})", settings), G_VARIANT_TYPE("(o)"), &e2);
        if (r2) {
          const gchar *c = nullptr;
          g_variant_get(r2, "(&o)", &c);
          out.conn_path = c;
          g_variant_unref(r2);
          GVariant *r3 = call(kNmPath, kNm, "ActivateConnection", g_variant_new("(ooo)", out.conn_path.c_str(), dev_path.c_str(), "/"), G_VARIANT_TYPE("(o)"), &e2);
          if (r3) {
            const gchar *a = nullptr;
            g_variant_get(r3, "(&o)", &a);
            out.ac_path = a;
            out.ok = true;
            g_variant_unref(r3);
          } else {
            if (GVariant *d = call(out.conn_path.c_str(), kIfSettingsConn, "Delete", nullptr, nullptr)) {
              g_variant_unref(d);
            }
            out.conn_path.clear();
          }
        }
        if (!out.ok) {
          out.permission = e2.permission;
          out.error = e2.message;
        }
      } else {
        out.permission = err.permission;
        out.error = err.message;
      }
      g_variant_unref(settings);
      return out;
    }

    /// 斷開並刪掉我們建的暫時設定（volatile 斷開時 NM 已經刪了，Delete 找不到物件也算成功）
    void nm_leave(const std::string &ac_path, const std::string &conn_path) {
      if (!ac_path.empty() && ac_path != "/") {
        if (GVariant *r = call(kNmPath, kNm, "DeactivateConnection", g_variant_new("(o)", ac_path.c_str()), nullptr)) {
          g_variant_unref(r);
        }
      }
      if (!conn_path.empty() && conn_path != "/") {
        if (GVariant *r = call(conn_path.c_str(), kIfSettingsConn, "Delete", nullptr, nullptr)) {
          g_variant_unref(r);
        }
      }
    }

    lh::obs_t observe(const std::string &ac_path, const std::string &dev_path, const std::string &iface) {
      lh::obs_t o;
      if (!ac_path.empty() && ac_path != "/") {
        const auto st = prop_u(ac_path, kIfActive, "State");  // 1 activating、2 activated、3 deactivating、4 deactivated
        o.engaged = st && (*st == 1 || *st == 2);
        o.activated = st && *st == 2;
      }
      if (o.activated) {
        o.has_ip = iface_has_ipv4(iface);
      }
      if (!o.engaged && !dev_path.empty()) {
        if (GVariant *v = prop(dev_path, kIfDevice, "StateReason")) {
          std::uint32_t s = 0;
          std::uint32_t r = 0;
          if (g_variant_is_of_type(v, G_VARIANT_TYPE("(uu)"))) {
            g_variant_get(v, "(uu)", &s, &r);
          }
          g_variant_unref(v);
          o.reason = r;
        }
      }
      return o;
    }

    void wipe(std::string &s) {
      if (!s.empty()) {
        explicit_bzero(s.data(), s.size());
      }
      s.clear();
    }

    // ---------------------------------------------------------------------------------------------
    // 狀態
    // ---------------------------------------------------------------------------------------------

    struct round_t {
      std::uint32_t gen = 0;
      std::string ssid;  ///< 不印
      std::string key;  ///< 不印；離開時清掉
      std::uint8_t auth = 0;
      std::uint8_t band = 0;
      std::uint8_t channel = 0;  ///< §VR-HOTSPOT-6G-HIDDEN-1214：client 送的熱點頻道（0＝不知道）
      std::string uuid;
      std::string conn_path;
      std::string ac_path;
      std::string dev_path;
      std::string iface;
      bool foreign = false;  ///< 網卡本來就連著熱點、設定不是我們建的：不斷開、不刪
      bool used_bssid = false;  ///< 這一次的連線鎖了上次記下的 BSSID（連不上時下一次拿掉）
    };

    struct state_t {
      std::mutex mtx;
      std::condition_variable cv;
      lh::round_book_t book;
      lh::join_tracker_t tracker;
      std::optional<round_t> cur;
      /// §HOTSPOT-BORROW：借來的網卡與它原本的連線。跟著「借用」這件事走、不跟著某一次 attempt 或某一輪：
      /// 看門狗重試時那張卡已經是 DISCONNECTED（看起來像原本就閒著），換輪、跨場延續時也不可以丟掉這筆紀錄。
      std::optional<lh::borrow_rec_t> borrow;
      /// 正在離開上一輪、把借來的網卡接回去的執行緒數。不是 0 時不可以開始新的一輪：接回的收尾（刪標記檔、恢復 autoconnect）會蓋掉
      /// 新借用的那一份
      int restoring = 0;
      std::string learned_ssid;  ///< 下面這個 BSSID 是哪一個熱點的（只在記憶體）
      std::uint8_t learned_band = 0;  ///< §HOTSPOT-5G-FALLBACK：在哪個頻段記下的；換頻段不沿用（鎖錯要等一次連線逾時才會放開）
      std::string learned_bssid;  ///< 上次連上熱點時的 BSSID（6 bytes；不進 log、不寫檔）
      std::thread wd;
      bool wd_running = false;
      bool wd_stop = false;
      bool perm_logged = false;
    };

    state_t &S() {
      static state_t *const s = new state_t;  // 不釋放：atexit 與背景執行緒都可能晚於靜態解構
      return *s;
    }

    void log_permission_once() {
      bool first;
      {
        std::lock_guard lk(S().mtx);
        first = !S().perm_logged;
        S().perm_logged = true;
      }
      if (first) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] NetworkManager does not allow this server to add and activate a connection "
                              "(network-control / settings.modify.own not granted - a system service runs outside the desktop session). "
                              "Not joining the headset hotspot; see docs/linux_hotspot.md for the polkit rule"sv;
      }
    }

    /// 挑網卡並建立連線。回傳 false 時 state／reason 是失敗結果
    struct attempt_t {
      bool ok = false;
      std::uint8_t flags = 0;  ///< 失敗時一起回報的 HS_F_*
      bool adopted = false;  ///< 網卡本來就連著熱點
      bool foreign = false;
      std::uint8_t state = 0;
      std::uint32_t reason = 0;
      std::string uuid, conn_path, ac_path, dev_path, iface;
      lh::pick_t pick;
      std::vector<std::string> client_ifaces;  ///< log 用
      std::optional<lh::borrow_rec_t> borrow;  ///< 這一次新借的網卡（呼叫端存進 S().borrow）
      std::optional<lh::borrow_rec_t> released_borrow;  ///< 換借其他網卡前已還原的舊借用紀錄（呼叫端要從 S().borrow 清掉／換掉）
      bool used_bssid = false;
      bool pinned = false;  ///< §VR-HOTSPOT-6G-HIDDEN-1214：這一次的連線釘了頻段＋頻道
    };

    bool restore_borrow(const lh::borrow_rec_t &b, const std::string &our_uuid, bool wait, bool log);

    lh::marker_t marker_of(const std::string &our_uuid, const std::optional<lh::borrow_rec_t> &b) {
      lh::marker_t m;
      m.our_uuid = our_uuid;
      if (b) {
        m.has_borrow = true;
        m.iface = b->iface;
        m.orig_uuid = b->orig_uuid;
        m.dev_autoconnect_was = b->dev_autoconnect_was;
      }
      return m;
    }

    /// existing：已經借著的那張（看門狗重試、跨場延續時）；bssid：要鎖的 BSSID（空＝不鎖）
    /// channel：client 送的熱點頻道（0＝不知道）；pin_channel：要釘的頻道（0＝不釘）
    /// fresh：上一輪的連線不可以沿用（換了熱點、頻段或頻道），網卡上還看得到我們的舊連線時直接用新設定蓋過去
    attempt_t attempt_join(const std::string &ssid, const std::string &key, std::uint8_t auth, std::uint8_t band, std::uint8_t channel, std::uint8_t pin_channel,
                           const std::string &our_uuid, const std::optional<lh::borrow_rec_t> &existing, const std::string &bssid, bool fresh) {
      attempt_t a;
      auto devs = list_devices(ssid, our_uuid);
      if (lh::band_is_6ghz(band)) {
        for (auto &d : devs) {
          d.six_ghz = query_six_ghz(d.iface, lh::channel_freq(band, channel));
        }
      }
      const auto ctx = borrow_ctx();
      a.client_ifaces = ctx.client_ifaces;
      a.pick = lh::pick_device(devs, band, ctx);
      if (a.pick.index < 0) {
        const auto v = lh::no_pick_verdict(a.pick);
        a.state = v.state;
        a.flags = v.flags;
        a.reason = v.reason;
        if (v.flags & lh::HS_F_NEED_5GHZ) {
          const auto mhz = lh::channel_freq(band, channel);
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << a.pick.need_5ghz_iface << " cannot use the 6 GHz headset hotspot ("
                          << (mhz == 0 ? std::string("channel unknown") : "channel " + std::to_string((int) channel) + ", " + std::to_string(mhz) + " MHz")
                          << "): " << lh::nl::six_ghz_name(a.pick.six_ghz_block)
                          << " - not joining; asking the headset to switch its hotspot to 5 GHz (§HOTSPOT-5G-FALLBACK)";
        }
        return a;
      }
      const auto &d = devs[a.pick.index];
      a.dev_path = d.path;
      a.iface = d.iface;
      if (a.pick.already && fresh && d.ours) {
        a.pick.already = false;
      }
      if (a.pick.already) {
        a.ok = true;
        a.adopted = true;
        a.foreign = !d.ours;
        a.ac_path = prop_s(d.path, kIfDevice, "ActiveConnection");
        if (d.ours) {
          a.uuid = prop_s(a.ac_path, kIfActive, "Uuid");
          a.conn_path = prop_s(a.ac_path, kIfActive, "Connection");
        }
        return a;
      }
      std::optional<lh::borrow_rec_t> base = existing;
      if (a.pick.borrowed && !(base && base->dev_path == d.path)) {
        // §HOTSPOT-BORROW：記下這張卡原本的連線（UUID）與 Device.Autoconnect，結束時接回去
        lh::borrow_rec_t b;
        b.dev_path = d.path;
        b.iface = d.iface;
        b.orig_uuid = dev_active_uuid(d.path);
        b.dev_autoconnect_was = dev_autoconnect(d.path).value_or(true);
        if (!lh::uuid_like(b.orig_uuid) || !lh::iface_like(b.iface)) {
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << d.iface << ": could not read its current connection - not borrowing it";
          a.state = lh::HS_NO_ADAPTER;
          return a;
        }
        if (base && base->dev_path != d.path) {
          // §REVIEW-1215 R009：原本 S().borrow 已有舊網卡的紀錄時，新借用紀錄會被兩個呼叫端的 `if (!s.borrow)` 丟掉，
          // 舊網卡拔掉後改借別張，收尾只還原舊的、新借的那張 autoconnect 停在關閉。換借前先把舊紀錄還原，成功才換。
          if (!restore_borrow(*base, our_uuid, false, true)) {
            BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] could not give back " << base->iface
                               << " before borrowing " << d.iface << " - not borrowing it";
            a.state = lh::HS_FAILED;
            a.reason = lh::kReasonAddFailed;
            return a;
          }
          a.released_borrow = base;
          base.reset();
        }
        a.borrow = b;
      }
      const auto &rec = a.borrow ? a.borrow : base;
      a.uuid = new_uuid();
      if (a.uuid.empty()) {
        a.state = lh::HS_FAILED;
        a.reason = lh::kReasonAddFailed;
        return a;
      }
      // 先寫：建立途中被 kill 也有紀錄（含借用前的連線）。寫不進去就不改任何網路狀態
      if (!marker_write(marker_of(a.uuid, rec))) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << d.iface << ": could not write the hotspot marker - not joining";
        a.borrow.reset();
        a.state = lh::HS_FAILED;
        a.reason = lh::kReasonAddFailed;
        return a;
      }
      a.used_bssid = bssid.size() == 6;
      const auto pin = lh::plan_pin(band, pin_channel);
      a.pinned = pin.nm_band != nullptr;
      auto res = add_and_activate(d.path, build_settings(ssid, key, auth, d.iface, a.uuid, bssid, pin));
      if (!res.ok && !res.permission && a.pinned) {
        // §VR-HOTSPOT-6G-HIDDEN-1214：舊版 NetworkManager 不認得 band="6GHz"（或這個頻道）時會拒收整筆設定。拿掉釘頻再送一次，
        // 不讓釘頻把原本能連的路堵掉
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] NetworkManager refused the band/channel pin (" << res.error << ") - retrying without it";
        a.pinned = false;
        res = add_and_activate(d.path, build_settings(ssid, key, auth, d.iface, a.uuid, bssid, lh::wifi_pin_t {}));
      }
      if (!res.ok) {
        if (base) {
          if (!marker_write(marker_of({}, base))) {
            BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << d.iface << ": could not update the hotspot marker after a failed join";
          }
        } else {
          marker_remove();
        }
        a.borrow.reset();  // 沒換掉原連線：不算借用
        a.state = res.permission ? lh::HS_UNSUPPORTED : lh::HS_FAILED;
        a.reason = res.permission ? lh::kReasonPermission : lh::kReasonAddFailed;
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] NetworkManager refused the temporary connection on " << d.iface << ": " << res.error;
        return a;
      }
      if (a.borrow) {
        // 借用期間不讓 NetworkManager 在這張卡上自己接回原連線（不然熱點連不上的空檔會跟我們搶，來回切）
        call_err_t e;
        if (set_dev_autoconnect(d.path, false, &e)) {
          a.borrow->dev_autoconnect_set = true;
        } else {
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << d.iface << ": could not pause autoconnect while borrowed: " << e.message;
        }
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] borrowing " << d.iface << " (it was connected to another network; the client streams over "
                        << join_ifaces(a.client_ifaces) << ") - its original connection will be reconnected when the stream ends";
      }
      a.ok = true;
      a.conn_path = res.conn_path;
      a.ac_path = res.ac_path;
      return a;
    }

    /**
     * @brief §HOTSPOT-BORROW：把借來的網卡接回原本的連線。
     * @param wait 等原連線連上（最多 20 秒，看門狗執行緒用）；false＝發出啟用就回（atexit、啟動時）
     * @return true＝已接回、正在接（wait=false）、或不必接；false＝失敗（標記檔留著，下次啟動再試）
     */
    bool restore_borrow(const lh::borrow_rec_t &b, const std::string &our_uuid, bool wait, bool log) {
      auto dev = dev_path_of_iface(b.iface);
      if (dev.empty()) {
        dev = b.dev_path;
      }
      if (dev.empty()) {
        if (log) {
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b.iface << " is gone - cannot reconnect its original connection";
        }
        return true;  // 網卡拔掉了：沒有東西可以接回
      }
      // Device.Autoconnect 最後才恢復：先恢復的話 NetworkManager 可能自己開始連，就變成賭 autoconnect、量不到秒數
      struct ac_restore_t {
        const std::string &dev;
        const lh::borrow_rec_t &b;
        bool log;
        ~ac_restore_t() {
          if (const auto cur = dev_autoconnect(dev); !cur || *cur != b.dev_autoconnect_was) {
            call_err_t e;
            if (!set_dev_autoconnect(dev, b.dev_autoconnect_was, &e) && log) {
              BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": could not restore autoconnect: " << e.message;
            }
          }
        }
      } ac_restore {dev, b, log};
      const auto st = prop_u(dev, kIfDevice, "State").value_or(0);
      const bool engaged = st >= lh::kNmDevStatePrepare && st <= lh::kNmDevStateActivated;
      const auto plan = lh::restore_plan(b.orig_uuid, dev_active_uuid(dev), engaged, st == lh::kNmDevStateActivated, our_uuid);
      if (plan == lh::restore_e::none) {
        if (log) {
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << b.iface << " is already on another connection - leaving it as it is"sv;
        }
        return true;
      }
      if (plan == lh::restore_e::already) {
        if (log) {
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << b.iface << " is back on its original connection"sv;
        }
        return true;
      }
      call_err_t e;
      std::string conn;
      if (GVariant *r = call(kNmSettingsPath, kIfSettings, "GetConnectionByUuid", g_variant_new("(s)", b.orig_uuid.c_str()), G_VARIANT_TYPE("(o)"), &e)) {
        const gchar *p = nullptr;
        g_variant_get(r, "(&o)", &p);
        conn = p ? p : "";
        g_variant_unref(r);
      }
      if (conn.empty()) {
        if (log) {
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": its original connection no longer exists (" << e.message << ") - left disconnected";
        }
        return true;  // 使用者刪掉了那筆設定：沒有東西可以接回
      }
      const auto t0 = lh::clock::now();
      std::string ac;
      if (GVariant *r = call(kNmPath, kNm, "ActivateConnection", g_variant_new("(ooo)", conn.c_str(), dev.c_str(), "/"), G_VARIANT_TYPE("(o)"), &e)) {
        const gchar *p = nullptr;
        g_variant_get(r, "(&o)", &p);
        ac = p ? p : "";
        g_variant_unref(r);
      }
      if (ac.empty()) {
        if (log) {
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": could not reconnect its original connection: " << e.message;
        }
        return false;
      }
      if (!wait) {
        if (log) {
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": reconnecting its original connection"sv;
        }
        return true;
      }
      for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(500ms);
        const auto s = prop_u(ac, kIfActive, "State");  // 1 activating、2 activated、3 deactivating、4 deactivated
        if (s && *s == 2) {
          const auto secs = std::chrono::duration_cast<std::chrono::milliseconds>(lh::clock::now() - t0).count() / 1000.0;
          if (log) {
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": reconnected its original connection after " << secs << " s";
          }
          return true;
        }
        if (!s || *s >= 3) {
          break;
        }
      }
      if (log) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": the original connection did not come back within 20 s "
                           << "(autoconnect is restored; NetworkManager may still bring it back)";
      }
      return false;
    }

    /// 借用結束：把 S().borrow 拿出來接回原連線。標記檔在接回之前只留借用紀錄、接回之後刪掉
    void finish_borrow(const std::string &our_uuid, bool wait, bool log) {
      std::optional<lh::borrow_rec_t> b;
      {
        std::lock_guard lk(S().mtx);
        b.swap(S().borrow);
        if (!b) {
          return;
        }
        ++S().restoring;
      }
      if (!marker_write(marker_of({}, b)) && log) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b->iface << ": could not update the hotspot marker before restoring it";
      }
      if (restore_borrow(*b, our_uuid, wait, log)) {
        marker_remove();
      }
      std::lock_guard lk(S().mtx);
      --S().restoring;
    }

    /// 這一輪失敗或作廢、沒有任何一輪在用借來的網卡時，接回原連線
    void restore_if_unused(bool wait) {
      bool unused;
      {
        std::lock_guard lk(S().mtx);
        unused = !S().cur && S().borrow;
      }
      if (unused) {
        finish_borrow({}, wait, true);
      }
    }

    enum class restore_mode_e {
      wait,  ///< 接回原連線、等它連上（看門狗）
      nowait,  ///< 接回原連線、不等（atexit）
      keep,  ///< 不接回：馬上會有下一輪用同一張卡（換熱點、同 SSID 換成新的一條）
    };

    void leave_round(round_t &r, restore_mode_e mode, bool log = true) {
      if (!r.foreign) {
        nm_leave(r.ac_path, r.conn_path);
      }
      wipe(r.key);
      if (mode == restore_mode_e::keep) {
        // uuid 是空的＝標記檔已經是下一條的內容，不動
        if (!r.foreign && !r.uuid.empty()) {
          std::optional<lh::borrow_rec_t> b;
          {
            std::lock_guard lk(S().mtx);
            b = S().borrow;
          }
          if (b) {
            if (!marker_write(marker_of({}, b)) && log) {
              BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b->iface << ": could not update the hotspot marker";
            }
          } else {
            marker_remove();
          }
        }
        return;
      }
      bool has_borrow;
      {
        std::lock_guard lk(S().mtx);
        has_borrow = S().borrow.has_value();
      }
      if (has_borrow) {
        finish_borrow(r.uuid, mode == restore_mode_e::wait, log);
      } else if (!r.foreign && !r.uuid.empty()) {
        marker_remove();
      }
    }

    void wd_main();

    void ensure_wd_locked(state_t &s) {
      if (s.wd_running || s.wd_stop) {
        return;
      }
      static std::once_flag once;
      std::call_once(once, [] {
        std::atexit([] {
          auto &s = S();
          std::thread t;
          {
            std::lock_guard lk(s.mtx);
            s.wd_stop = true;
            t = std::move(s.wd);
          }
          s.cv.notify_all();
          if (t.joinable()) {
            t.join();
          }
          // 執行緒停了才收尾（不記 log：logging 可能已經解構）。bind-activation 讓 NM 在連線斷時也會清掉
          std::optional<round_t> r;
          {
            std::lock_guard lk(s.mtx);
            r.swap(s.cur);
          }
          if (r) {
            leave_round(*r, restore_mode_e::nowait, false);
          } else {
            finish_borrow({}, false, false);
          }
        });
      });
      if (s.wd.joinable()) {
        s.wd.join();  // 上一條已經跑完（wd_running 為 false），只收回控制代碼
      }
      s.wd_running = true;
      s.wd = std::thread(wd_main);
    }

    void wd_main() {
      platf::set_thread_name("vr_hotspot_wd");
      auto &s = S();
      for (;;) {
        round_t snap;
        {
          std::unique_lock lk(s.mtx);
          s.cv.wait_for(lk, 500ms, [&s] {
            return s.wd_stop;
          });
          if (s.wd_stop || !s.cur) {
            s.wd_running = false;
            return;
          }
          snap.gen = s.cur->gen;
          snap.ac_path = s.cur->ac_path;
          snap.dev_path = s.cur->dev_path;
          snap.iface = s.cur->iface;
          snap.foreign = s.cur->foreign;
          snap.used_bssid = s.cur->used_bssid;
        }
        const auto o = observe(snap.ac_path, snap.dev_path, snap.iface);
        const auto now = lh::clock::now();
        lh::step_t st;
        std::uint8_t attempts = 0;
        lh::clock::time_point armed_at {};
        std::optional<round_t> to_leave;
        std::optional<lh::borrow_rec_t> borrow;
        std::string ssid, key, uuid, iface, bssid;
        std::uint8_t auth = 0, band = 0, channel = 0;
        bool diag = false;
        std::string diag_ssid;
        std::uint8_t diag_band = 0, diag_channel = 0;
        {
          std::lock_guard lk(s.mtx);
          if (!s.cur || s.cur->gen != snap.gen) {
            continue;  // 這段時間換了一輪
          }
          st = s.tracker.step(now, o);
          attempts = s.tracker.attempts();
          armed_at = s.tracker.armed_at();  // §REVIEW-1215 R009：在鎖內複製，避免解鎖後和 connect 執行緒的 arm() 競爭
          if (s.tracker.ever_joined() && s.book.armed && s.book.armed_gen == snap.gen) {
            s.book.ever_joined = true;
          }
          if (st.publish) {
            s.book.watch_publish(snap.gen, st.state, st.flags, st.reason, attempts, now);
            if (st.state == lh::HS_UNREACHABLE || st.state == lh::HS_FAILED || st.state == lh::HS_GAVE_UP) {
              diag = true;  // §VR-HOTSPOT-6G-HIDDEN-1214
              diag_ssid = s.cur->ssid;
              diag_band = s.cur->band;
              diag_channel = s.cur->channel;
            }
          }
          if (st.act == lh::act_e::leave) {
            to_leave.swap(s.cur);
            ++s.restoring;  // 從這裡算起（finish_borrow 還要一下才會拿走 s.borrow）：這段時間新的 connect 不可以拿它當成還借著
            if (s.book.armed && s.book.armed_gen == snap.gen) {
              s.book.armed = false;
            }
          } else if (st.act == lh::act_e::activate) {
            ssid = s.cur->ssid;
            key = s.cur->key;
            auth = s.cur->auth;
            band = s.cur->band;
            channel = s.cur->channel;
            uuid = s.cur->uuid;
            iface = s.cur->iface;
            if (snap.used_bssid) {
              s.learned_bssid.clear();  // 鎖了 BSSID 卻斷掉或連不上：下一次不鎖
              s.learned_ssid.clear();
            }
            if (s.learned_ssid == ssid && lh::same_band(s.learned_band, band)) {
              bssid = s.learned_bssid;
            }
            borrow = s.borrow;
            s.tracker.note_attempt(now);
          }
        }
        if (st.publish) {
          const auto secs = std::chrono::duration_cast<std::chrono::milliseconds>(now - armed_at).count() / 1000.0;
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << snap.iface << ": state=" << (int) st.state << " flags=0x" << std::hex << (int) st.flags << std::dec
                          << " nm_reason=" << st.reason << " attempts=" << (int) attempts << " after " << secs << " s"
                          << (st.state == lh::HS_JOINED ? " - joined the headset hotspot" : "")
                          << (st.state == lh::HS_JOINED && snap.used_bssid ? " (BSSID locked)" : "");
          if (diag) {
            log_scan_view(snap.dev_path, snap.iface, diag_ssid, diag_band, diag_channel);
            wipe(diag_ssid);
          }
          if (st.state == lh::HS_JOINED) {
            // 記下這個熱點的 BSSID：之後的重連與下一輪鎖定它（不印、不寫檔）
            auto b = active_bssid(snap.dev_path);
            std::lock_guard lk(s.mtx);
            if (s.cur && s.cur->gen == snap.gen && b.size() == 6) {
              s.learned_ssid = s.cur->ssid;
              s.learned_band = s.cur->band;
              s.learned_bssid = std::move(b);
            }
          }
        }
        if (to_leave) {
          const bool foreign = to_leave->foreign;
          const auto lif = to_leave->iface;
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << lif << ": stream ended or the headset closed its hotspot - "
                          << (foreign ? "left the connection as it was (not ours)" : "left the hotspot and removed the temporary connection");
          leave_round(*to_leave, restore_mode_e::wait);
          {
            std::lock_guard lk(s.mtx);
            --s.restoring;
          }
          continue;  // 下一圈看到 cur 空了就收工
        }
        if (st.act == lh::act_e::activate) {
          // 上一個（失敗的）連線先收乾淨，再重新挑網卡（USB 網卡拔插後物件路徑會變）
          if (!snap.foreign) {
            nm_leave(snap.ac_path, {});
          }
          auto a = attempt_join(ssid, key, auth, band, channel, lh::retry_channel(band, channel), uuid, borrow, bssid, false);
          wipe(key);
          bool stale = false;
          {
            std::lock_guard lk(s.mtx);
            if (a.released_borrow && s.borrow && s.borrow->dev_path == a.released_borrow->dev_path) {
              if (a.ok && a.borrow) {
                s.borrow = a.borrow;  // §REVIEW-1215 R009：舊網卡已在 attempt_join 還原，換記新借的那張
              } else {
                s.borrow.reset();
              }
            } else if (a.ok && a.borrow && !s.borrow) {
              s.borrow = a.borrow;  // 先記下：就算這一輪剛好換掉，也要由 restore_if_unused 接回
            }
            stale = !s.cur || s.cur->gen != snap.gen;
          }
          if (stale) {
            if (a.ok && !a.adopted) {
              nm_leave(a.ac_path, a.conn_path);
            }
            restore_if_unused(false);
            continue;
          }
          std::lock_guard lk(s.mtx);
          if (!s.cur || s.cur->gen != snap.gen) {
            continue;
          }
          if (a.ok) {
            s.cur->uuid = a.uuid.empty() ? s.cur->uuid : a.uuid;
            s.cur->conn_path = a.conn_path;
            s.cur->ac_path = a.ac_path;
            s.cur->dev_path = a.dev_path;
            s.cur->iface = a.iface;
            s.cur->foreign = a.foreign;
            s.cur->used_bssid = a.used_bssid;
          } else {
            s.cur->ac_path.clear();
            s.cur->conn_path.clear();
            s.cur->used_bssid = false;
            if ((a.flags & lh::HS_F_NEED_5GHZ) && !s.tracker.ever_joined()) {
              // §HOTSPOT-5G-FALLBACK：一開始沒問到、現在問到用不了：再試也連不上。回報之後收掉這一輪（下一圈離開、還回借來的網卡），
              // armed 一起清掉，keepalive 才不會把它續命。這一輪連上過的不算（法規設定暫時變了），照舊重試
              s.book.watch_publish(snap.gen, a.state, a.flags, a.reason, s.tracker.attempts(), lh::clock::now());
              if (s.book.armed && s.book.armed_gen == snap.gen) {
                s.book.armed = false;
              }
              s.tracker.expire();
            }
          }
        }
      }
    }
  }  // namespace

  namespace linux_hotspot {
    void startup_recover() {
      std::error_code ec;
      if (!std::filesystem::exists(marker_path(), ec)) {
        return;
      }
      const auto m = lh::marker_parse(read_all(marker_path()));
      const auto &uuid = m.our_uuid;
      if (!nm_running()) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] leftover marker found but NetworkManager is not running - keeping the marker"sv;
        return;
      }
      bool removed = false;
      if (uuid.size() == 36) {
        if (GVariant *r = call(kNmSettingsPath, kIfSettings, "GetConnectionByUuid", g_variant_new("(s)", uuid.c_str()), G_VARIANT_TYPE("(o)"))) {
          const gchar *p = nullptr;
          g_variant_get(r, "(&o)", &p);
          const std::string path(p);
          g_variant_unref(r);
          // 只刪名稱對得上的那一筆（UUID 碰巧撞到使用者的設定也不會誤刪）
          bool ours = false;
          if (GVariant *gs = call(path.c_str(), kIfSettingsConn, "GetSettings", nullptr, G_VARIANT_TYPE("(a{sa{sv}})"))) {
            GVariant *all = g_variant_get_child_value(gs, 0);
            GVariant *con = g_variant_lookup_value(all, "connection", G_VARIANT_TYPE("a{sv}"));
            if (con) {
              const gchar *id = nullptr;
              ours = g_variant_lookup(con, "id", "&s", &id) && id && std::string_view(id) == kConnId;
              g_variant_unref(con);
            }
            g_variant_unref(all);
            g_variant_unref(gs);
          }
          if (ours) {
            call_err_t err;
            if (GVariant *d = call(path.c_str(), kIfSettingsConn, "Delete", nullptr, nullptr, &err)) {
              g_variant_unref(d);
              removed = true;
            } else {
              BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] could not remove the leftover temporary connection: " << err.message;
            }
          }
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] leftover marker from the previous run: "
                      << (uuid.empty() ? "no temporary connection recorded" : removed ? "removed the temporary connection" : "the temporary connection was already gone");
      if (!m.has_borrow) {
        marker_remove();
        return;
      }
      // §HOTSPOT-BORROW：上一次（被 kill、當掉）借著網卡沒還：把它接回原本的連線（使用者中途在那張卡上接了別的就不動）
      lh::borrow_rec_t b;
      b.iface = m.iface;
      b.orig_uuid = m.orig_uuid;
      b.dev_autoconnect_was = m.dev_autoconnect_was;
      b.dev_autoconnect_set = true;
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the previous run had borrowed " << b.iface << " - giving it back to its original connection";
      if (restore_borrow(b, uuid, false, true)) {
        marker_remove();
      } else if (!marker_write(marker_of({}, std::optional<lh::borrow_rec_t> {b}))) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b.iface << ": could not update the hotspot marker";
      }
    }

    void note_client(const std::string &local_addr, const std::string &peer_addr) {
      auto &n = client_note();
      std::lock_guard lk(n.m);
      n.local_addr = local_addr;
      n.peer_addr = peer_addr;
    }

    bool available() {
      static std::mutex m;
      static lh::clock::time_point at {};
      static bool cached = false;
      std::lock_guard lk(m);
      const auto now = lh::clock::now();
      if (at != lh::clock::time_point {} && now - at < 30s) {
        return cached;
      }
      at = now;
      cached = false;
      if (nm_running() && nm_permitted()) {
        const auto devs = list_devices({}, {});
        for (const auto &d : devs) {
          if (d.state >= lh::kNmDevStateUnavailable) {
            cached = true;
            break;
          }
        }
      }
      return cached;
    }
  }  // namespace linux_hotspot

  // -----------------------------------------------------------------------------------------------
  // platf::vr_hotspot_*（宣告在 platform/common.h）
  // -----------------------------------------------------------------------------------------------

  void vr_hotspot_connect(uint8_t version, uint8_t auth_type, uint8_t band, uint8_t channel, std::string ssid, std::string key, std::uint32_t req_gen) {
    (void) version;
    auto &s = S();
    const auto gen = req_gen;
    struct key_guard_t {
      std::string &k;
      ~key_guard_t() {
        wipe(k);
      }
    } kg {key};

    auto finish = [&s, gen](std::uint8_t state, std::uint32_t reason, std::uint8_t flags = 0) {
      bool published;
      bool superseded = false;
      {
        std::lock_guard lk(s.mtx);
        published = s.book.publish(gen, false, state, flags, reason, 0, lh::clock::now());
        if (published && s.cur) {
          // 上一輪還在跑的看門狗一併收掉（下一圈就離開熱點），不讓它蓋掉這個結果
          // §REVIEW-1215 SV-R009：不修——這裡沒清 s.book.armed，看門狗下一圈之前進來的 keepalive 可以把這一輪續命。
          // 清 armed 是改 round_book／join_tracker 的狀態轉移，vr_linux_hotspot_logic 沒有測試涵蓋，要補測試並在有頭盔熱點的 Linux 主機上實跑才能改。
          s.tracker.expire();
          superseded = true;
        }
      }
      if (!published) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request (info, query or close) arrived meanwhile - this result is not reported"sv;
      } else if (superseded) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the watchdog of the previous round was still running - stopping it"sv;
      }
    };

    {
      std::lock_guard lk(s.mtx);
      if (s.book.stale(gen)) {
        return;
      }
    }
    if (!nm_running()) {
      BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] NetworkManager is not available on the system bus - not joining the headset hotspot"sv;
      finish(lh::HS_UNSUPPORTED, lh::kReasonNmUnavailable);
      return;
    }
    if (!nm_permitted()) {
      log_permission_once();
      finish(lh::HS_UNSUPPORTED, lh::kReasonPermission);
      return;
    }

    // 上一輪：同一個 SSID、同一個頻段與頻道而且網卡還連著＝沿用（跨場延續）；其他情況先把上一輪的連線收掉
    std::optional<round_t> old;
    std::string prev_uuid;
    {
      std::lock_guard lk(s.mtx);
      if (s.cur) {
        if (s.cur->ssid == ssid && lh::can_reuse_round(s.cur->band, s.cur->channel, band, channel)) {
          prev_uuid = s.cur->uuid;
        } else {
          old.swap(s.cur);
          s.tracker.expire();
        }
      }
    }
    if (old) {
      leave_round(*old, restore_mode_e::keep);  // 借來的網卡先不還：下面馬上要用它連新的熱點
      if (old->ssid == ssid) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the hotspot moved (band " << (int) old->band << " channel " << (int) old->channel << " -> band " << (int) band
                        << " channel " << (int) channel << ") - left the previous connection";
      } else {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a different hotspot arrived - left the previous one"sv;
      }
      if (!old->foreign && !old->ac_path.empty()) {
        // 斷開是非同步的：網卡還在 DEACTIVATING 時挑網卡會把它當成忙碌、誤報 NO_ADAPTER。等它放開（最多 3 秒）
        for (int i = 0; i < 30; ++i) {
          const auto st = prop_u(old->dev_path, kIfDevice, "State").value_or(0);
          if (st < lh::kNmDevStatePrepare || st > lh::kNmDevStateDeactivating) {
            break;
          }
          std::this_thread::sleep_for(100ms);
        }
      }
    }

    // 上一輪還在把借來的網卡接回去、或唯一能借的網卡正在連：等它連好再挑（最多 20 秒；client 從開熱點起等 45 秒）
    attempt_t a;
    bool restoring = false;
    const auto pick_from = lh::clock::now();
    for (bool waited = false;; waited = true) {
      std::optional<lh::borrow_rec_t> existing;
      std::string bssid;
      bool stale;
      {
        std::lock_guard lk(s.mtx);
        stale = s.book.stale(gen);
        restoring = s.restoring > 0;
        existing = s.borrow;
        if (s.learned_ssid == ssid && lh::same_band(s.learned_band, band)) {
          bssid = s.learned_bssid;
        }
      }
      if (stale) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request arrived before joining - dropped this one"sv;
        restore_if_unused(false);
        return;
      }
      if (restoring) {
        a.state = lh::HS_NO_ADAPTER;  // 等到期限都沒接完時的結果
      } else {
        a = attempt_join(ssid, key, auth_type, band, channel, channel, prev_uuid, existing, bssid, old.has_value());
        if (a.ok || !lh::wait_for_pick(a.pick)) {
          if (waited) {
            const auto secs = std::chrono::duration_cast<std::chrono::milliseconds>(lh::clock::now() - pick_from).count() / 1000.0;
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] waited " << secs << " s for a wireless interface to settle";
          }
          break;
        }
      }
      if (lh::clock::now() - pick_from >= 20s) {
        break;
      }
      if (!waited) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << (restoring ? "the previous round is still giving its interface back" : "the only usable wireless interface is still connecting")
                        << " - waiting up to 20 s before joining";
      }
      std::this_thread::sleep_for(500ms);
    }
    if (!a.ok) {
      if (a.state == lh::HS_NO_ADAPTER && (restoring || lh::wait_for_pick(a.pick))) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] no usable wireless interface: it was still connecting after 20 s"sv;
      } else if (a.state == lh::HS_NO_ADAPTER) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] no usable wireless interface (busy=" << a.pick.busy << " unavailable=" << a.pick.unavailable
                           << " band_mismatch=" << a.pick.band_mismatch << ")"
                           << (a.pick.busy > 0 ? std::string(" - not borrowing a connected one: ") + lh::borrow_name(a.pick.borrow_block) +
                                                   " (client path " + join_ifaces(a.client_ifaces) + ")" :
                                                 std::string {});
      } else if (a.state == lh::HS_UNSUPPORTED) {
        log_permission_once();
      }
      if (a.released_borrow) {
        std::lock_guard lk(s.mtx);
        if (s.borrow && s.borrow->dev_path == a.released_borrow->dev_path) {
          s.borrow.reset();
        }
      }
      finish(a.state, a.reason, a.flags);
      restore_if_unused(false);
      return;
    }
    if (a.borrow) {
      std::lock_guard lk(s.mtx);
      if (a.released_borrow && s.borrow && s.borrow->dev_path == a.released_borrow->dev_path) {
        s.borrow = a.borrow;  // §REVIEW-1215 R009：舊網卡已在 attempt_join 還原，換記新借的那張
      } else if (!s.borrow) {
        s.borrow = a.borrow;
      }
    }

    const auto now = lh::clock::now();
    bool armed = false;
    std::optional<round_t> replaced;
    {
      std::lock_guard lk(s.mtx);
      if (s.book.arm(gen)) {
        armed = true;
        if (s.cur && !a.adopted) {
          replaced.swap(s.cur);  // 看門狗在這段時間自己重連出來的那一條（同 SSID）：換成這一次的
        }
        round_t r;
        if (a.adopted && s.cur) {
          r = std::move(*s.cur);
          wipe(r.key);
        }
        r.gen = gen;
        r.ssid = ssid;
        r.key = key;
        r.auth = auth_type;
        r.band = band;
        r.channel = channel;
        r.uuid = a.adopted && a.foreign ? std::string {} : a.uuid;
        r.conn_path = a.conn_path;
        r.ac_path = a.ac_path;
        r.dev_path = a.dev_path;
        r.iface = a.iface;
        r.foreign = a.foreign;
        r.used_bssid = a.used_bssid;
        s.cur = std::move(r);
        // §REVIEW-1215 SV-R009：不修——沿用既有連線（a.adopted）時 ever_joined 仍從 false 起算，看門狗下一圈之前場次結束會把連線拆掉（只多重連一次）。
        // 帶入 already_joined 是改狀態機的初始狀態，要補 vr_linux_hotspot_logic 的測試並在有頭盔熱點的 Linux 主機上實跑才能改。
        s.tracker.arm(now);
        s.book.watch_publish(gen, lh::HS_TRYING, 0, 0, 1, now);
        ensure_wd_locked(s);
      }
    }
    if (replaced) {
      if (replaced->ac_path != a.ac_path) {
        replaced->uuid.clear();  // 標記檔已經是這一次的 UUID
        leave_round(*replaced, restore_mode_e::keep);
      } else {
        wipe(replaced->key);
      }
    }
    if (!armed) {
      // 建好之後才發現過期（更新的 INFO／QUERY／CLOSED 到了）：自己建的收掉
      if (!a.adopted) {
        nm_leave(a.ac_path, a.conn_path);
        std::optional<lh::borrow_rec_t> b;
        {
          std::lock_guard lk(s.mtx);
          b = s.borrow;
        }
        if (b) {
          if (!marker_write(marker_of({}, b))) {
            BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] " << b->iface << ": could not update the hotspot marker";
          }
        } else {
          marker_remove();
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request arrived while connecting - undone"sv;
      restore_if_unused(false);
      return;
    }
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << (a.adopted ? "already connected on " : "joining the headset hotspot on ") << a.iface
                    << (a.pick.already ? "" : " (temporary in-memory connection, no default route, power save off)")
                    << (a.used_bssid ? " with the BSSID from the last join" : "")
                    << (a.pinned ? " pinned to channel " + std::to_string((int) channel) + " (" + std::to_string(lh::channel_freq(band, channel)) + " MHz)" : std::string {})
                    << (!a.pick.already && channel == 0 ? " (the client did not send the hotspot channel - not pinned)" : "")
                    << (a.foreign ? " - the connection is not ours, it will be left as it is" : "");
  }

  void vr_hotspot_keepalive() {
    auto &s = S();
    std::lock_guard lk(s.mtx);
    if (s.book.armed && s.cur) {
      s.tracker.keepalive(lh::clock::now());
    }
  }

  vr_hotspot_status_t vr_hotspot_status() {
    auto &s = S();
    vr_hotspot_status_t out;
    std::lock_guard lk(s.mtx);
    out.seq = s.book.pub_seq;
    out.state = s.book.pub_state;
    out.flags = s.book.pub_flags;
    out.attempts = s.book.pub_attempts;
    out.restarts = 0;  // Linux 不重啟網卡
    // §REVIEW-1215 R009：pub_seq 還是 0 時 pub_at 是 time_point{}，直接相減會飽和成 65535；尚未發佈過要回 0
    if (s.book.pub_seq == 0 || s.book.pub_at == lh::clock::time_point {}) {
      out.elapsed_ds = 0;
    } else {
      const auto ds = std::chrono::duration_cast<std::chrono::milliseconds>(lh::clock::now() - s.book.pub_at).count() / 100;
      out.elapsed_ds = static_cast<std::uint16_t>(std::clamp<std::int64_t>(ds, 0, 65535));
    }
    out.reason = s.book.pub_reason;
    return out;
  }

  vr_hotspot_expect_t vr_hotspot_expect() {
    auto &s = S();
    std::lock_guard lk(s.mtx);
    const auto e = s.book.expect();
    return {e.seq, e.gen};
  }

  void vr_hotspot_stop() {
    auto &s = S();
    bool was;
    {
      std::lock_guard lk(s.mtx);
      was = s.book.stop();
      if (s.cur) {
        s.tracker.expire();  // 看門狗下一圈（最慢 0.5 秒）離開熱點、刪設定
      }
    }
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the client closed its hotspot - " << (was ? "leaving it" : "nothing was running");
  }

  void vr_hotspot_cancel_pending(std::uint32_t gen) {
    auto &s = S();
    lh::round_book_t::cancel_e c;
    {
      std::lock_guard lk(s.mtx);
      c = s.book.cancel_pending(gen);
      if (c == lh::round_book_t::cancel_e::stop_unjoined && s.cur) {
        s.tracker.expire();
      }
    }
    if (c == lh::round_book_t::cancel_e::stop_unjoined) {
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] session ended before the hotspot was joined - giving up this round"sv;
    }
  }

  void vr_hotspot_query(std::uint32_t gen) {
    auto &s = S();
    {
      std::lock_guard lk(s.mtx);
      if (s.book.stale(gen)) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] query: a newer hotspot request arrived meanwhile - answer not reported"sv;
        return;
      }
      s.book.closed_gen = gen;
    }
    std::uint8_t state;
    std::uint32_t reason = 0;
    if (!nm_running()) {
      state = lh::HS_UNSUPPORTED;
      reason = lh::kReasonNmUnavailable;
    } else if (!nm_permitted()) {
      log_permission_once();
      state = lh::HS_UNSUPPORTED;
      reason = lh::kReasonPermission;
    } else {
      const auto pick = lh::pick_device(list_devices({}, {}), 0, borrow_ctx());  // §HOTSPOT-BORROW：查詢也照借用規則回答
      state = lh::query_state(pick);
    }
    bool published;
    bool superseded = false;
    {
      std::lock_guard lk(s.mtx);
      published = s.book.publish(gen, true, state, 0, reason, 0, lh::clock::now());
      if (published && s.cur) {
        s.tracker.expire();  // 頭盔說熱點沒開：上一輪沒有東西可連
        s.book.armed = false;
        superseded = true;
      }
    }
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] query: state=" << (int) state << (superseded ? "; stopped the previous round" : "")
                    << (published ? "" : "; a newer hotspot request arrived meanwhile - answer not reported");
  }
}  // namespace platf
