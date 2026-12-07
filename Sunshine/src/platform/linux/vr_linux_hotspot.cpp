/**
 * @file src/platform/linux/vr_linux_hotspot.cpp
 * @brief §HOTSPOT-LINUX（2026-12-07）：Linux 主機在 VR／平面場次自動讓無線網卡加入頭盔熱點（多連線的第二條專線）。
 *
 * 做法：NetworkManager 的 D-Bus（GIO；server 本來就連結 gio-2.0，不起 nmcli 子行程）。
 *   - 挑網卡：只用「閒著」（DISCONNECTED）的無線網卡，Valve 適配器（USB 28DE:2432）優先；連著別的網路的網卡一律不動
 *     （那多半是使用者上網用的那張）。規則在 vr_linux_hotspot_logic.h 的 pick_device。
 *   - 暫時連線設定：AddAndActivateConnection2，persist=volatile（只在記憶體、斷線就自動刪）、
 *     bind-activation=dbus-client（server 的 D-Bus 連線一斷——包括被 kill、當掉——NetworkManager 就把它斷開並刪掉）。
 *     不自動連線、不設預設路由、不收 DNS。connection.permissions 只給 server 這個使用者。
 *     舊版 NetworkManager 沒有 AddAndActivateConnection2 時退回 AddConnectionUnsaved＋ActivateConnection（一樣不寫硬碟）。
 *   - 標記檔 <appdata>/vr_hotspot.marker 記這一輪的 UUID（不含 SSID、金鑰）；啟動時看到就刪掉那一筆設定（只刪名稱對得上的）。
 *   - 拿到位址之後多連線自己會看到（stream.cpp 的 §VR-MULTILINK-HOTADD 每秒列一次網卡），不必另外通知。
 *   - 權限：NetworkManager 的 polkit 動作 network-control 與 settings.modify.own。server 若是 system unit（例如 KMS 擷取用的
 *     viplestream-server-kms.service，User＝桌面使用者），行程不在任何 logind 工作階段裡，polkit 預設要管理員認證 → 拒絕。
 *     這時回 UNSUPPORTED、記一次 log（附需要的 polkit 規則在 docs/linux_hotspot.md），場次照常單路。
 *
 * 安全：SSID 與金鑰不進 log；金鑰在離開熱點時清掉（GLib 內部的 GVariant 副本無法清，見 docs）。
 */
#include "vr_linux_hotspot.h"

#include "vr_linux_hotspot_logic.h"

// standard includes
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <pwd.h>
#include <string.h>
#include <unistd.h>

// lib includes
#include <gio/gio.h>
#include <moonlight-common-c/src/VipleVr.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"

using namespace std::literals;

namespace platf {
  namespace lh = linux_hotspot;

  static_assert(lh::HS_UNSUPPORTED == VIPLE_VR_HS_UNSUPPORTED && lh::HS_NO_ADAPTER == VIPLE_VR_HS_NO_ADAPTER && lh::HS_READY == VIPLE_VR_HS_READY &&
                lh::HS_TRYING == VIPLE_VR_HS_TRYING && lh::HS_JOINED == VIPLE_VR_HS_JOINED && lh::HS_UNREACHABLE == VIPLE_VR_HS_UNREACHABLE &&
                lh::HS_FAILED == VIPLE_VR_HS_FAILED && lh::HS_LEFT == VIPLE_VR_HS_LEFT && lh::HS_GAVE_UP == VIPLE_VR_HS_GAVE_UP &&
                lh::HS_F_SEEN == VIPLE_VR_HS_F_SEEN,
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
      out->message = err->message ? err->message : "?";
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

    std::string new_uuid() {
      auto s = read_line("/proc/sys/kernel/random/uuid");
      return s.size() == 36 ? s : std::string {};
    }

    std::filesystem::path marker_path() {
      return platf::appdata() / "vr_hotspot.marker";
    }

    void marker_write(const std::string &uuid) {
      std::error_code ec;
      const auto p = marker_path();
      const auto tmp = p.string() + ".tmp";
      {
        std::ofstream out(tmp, std::ios::trunc);
        out << uuid << '\n';
      }
      std::filesystem::rename(tmp, p, ec);
    }

    void marker_remove() {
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
    GVariant *build_settings(const std::string &ssid, const std::string &key, std::uint8_t auth, const std::string &iface, const std::string &uuid) {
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
        g_variant_get(r, "(&o&o@a{sv})", &c, &a, nullptr);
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
      std::string uuid;
      std::string conn_path;
      std::string ac_path;
      std::string dev_path;
      std::string iface;
      bool foreign = false;  ///< 網卡本來就連著熱點、設定不是我們建的：不斷開、不刪
    };

    struct state_t {
      std::mutex mtx;
      std::condition_variable cv;
      lh::round_book_t book;
      lh::join_tracker_t tracker;
      std::optional<round_t> cur;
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
      bool adopted = false;  ///< 網卡本來就連著熱點
      bool foreign = false;
      std::uint8_t state = 0;
      std::uint32_t reason = 0;
      std::string uuid, conn_path, ac_path, dev_path, iface;
      lh::pick_t pick;
    };

    attempt_t attempt_join(const std::string &ssid, const std::string &key, std::uint8_t auth, std::uint8_t band, const std::string &our_uuid) {
      attempt_t a;
      const auto devs = list_devices(ssid, our_uuid);
      a.pick = lh::pick_device(devs, band);
      if (a.pick.index < 0) {
        a.state = lh::HS_NO_ADAPTER;
        return a;
      }
      const auto &d = devs[a.pick.index];
      a.dev_path = d.path;
      a.iface = d.iface;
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
      a.uuid = new_uuid();
      if (a.uuid.empty()) {
        a.state = lh::HS_FAILED;
        a.reason = lh::kReasonAddFailed;
        return a;
      }
      marker_write(a.uuid);  // 先寫：建立途中被 kill 也有紀錄
      auto res = add_and_activate(d.path, build_settings(ssid, key, auth, d.iface, a.uuid));
      if (!res.ok) {
        marker_remove();
        a.state = res.permission ? lh::HS_UNSUPPORTED : lh::HS_FAILED;
        a.reason = res.permission ? lh::kReasonPermission : lh::kReasonAddFailed;
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] NetworkManager refused the temporary connection on " << d.iface << ": " << res.error;
        return a;
      }
      a.ok = true;
      a.conn_path = res.conn_path;
      a.ac_path = res.ac_path;
      return a;
    }

    void leave_round(round_t &r) {
      if (!r.foreign) {
        nm_leave(r.ac_path, r.conn_path);
        if (!r.uuid.empty()) {
          marker_remove();
        }
      }
      wipe(r.key);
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
            leave_round(*r);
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
        }
        const auto o = observe(snap.ac_path, snap.dev_path, snap.iface);
        const auto now = lh::clock::now();
        lh::step_t st;
        std::uint8_t attempts = 0;
        std::optional<round_t> to_leave;
        std::string ssid, key, uuid, iface;
        std::uint8_t auth = 0, band = 0;
        {
          std::lock_guard lk(s.mtx);
          if (!s.cur || s.cur->gen != snap.gen) {
            continue;  // 這段時間換了一輪
          }
          st = s.tracker.step(now, o);
          attempts = s.tracker.attempts();
          if (s.tracker.ever_joined() && s.book.armed && s.book.armed_gen == snap.gen) {
            s.book.ever_joined = true;
          }
          if (st.publish) {
            s.book.watch_publish(snap.gen, st.state, st.flags, st.reason, attempts, now);
          }
          if (st.act == lh::act_e::leave) {
            to_leave.swap(s.cur);
            if (s.book.armed && s.book.armed_gen == snap.gen) {
              s.book.armed = false;
            }
          } else if (st.act == lh::act_e::activate) {
            ssid = s.cur->ssid;
            key = s.cur->key;
            auth = s.cur->auth;
            band = s.cur->band;
            uuid = s.cur->uuid;
            iface = s.cur->iface;
            s.tracker.note_attempt(now);
          }
        }
        if (st.publish) {
          const auto secs = std::chrono::duration_cast<std::chrono::milliseconds>(now - s.tracker.armed_at()).count() / 1000.0;
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << snap.iface << ": state=" << (int) st.state << " flags=0x" << std::hex << (int) st.flags << std::dec
                          << " nm_reason=" << st.reason << " attempts=" << (int) attempts << " after " << secs << " s"
                          << (st.state == lh::HS_JOINED ? " - joined the headset hotspot" : "");
        }
        if (to_leave) {
          const bool foreign = to_leave->foreign;
          const auto lif = to_leave->iface;
          leave_round(*to_leave);
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << lif << ": stream ended or the headset closed its hotspot - "
                          << (foreign ? "left the connection as it was (not ours)" : "left the hotspot and removed the temporary connection");
          continue;  // 下一圈看到 cur 空了就收工
        }
        if (st.act == lh::act_e::activate) {
          // 上一個（失敗的）連線先收乾淨，再重新挑網卡（USB 網卡拔插後物件路徑會變）
          if (!snap.foreign) {
            nm_leave(snap.ac_path, {});
          }
          auto a = attempt_join(ssid, key, auth, band, uuid);
          wipe(key);
          std::lock_guard lk(s.mtx);
          if (!s.cur || s.cur->gen != snap.gen) {
            if (a.ok && !a.adopted) {
              nm_leave(a.ac_path, a.conn_path);
            }
            continue;
          }
          if (a.ok) {
            s.cur->uuid = a.uuid.empty() ? s.cur->uuid : a.uuid;
            s.cur->conn_path = a.conn_path;
            s.cur->ac_path = a.ac_path;
            s.cur->dev_path = a.dev_path;
            s.cur->iface = a.iface;
            s.cur->foreign = a.foreign;
          } else {
            s.cur->ac_path.clear();
            s.cur->conn_path.clear();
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
      const auto uuid = read_line(marker_path());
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
      marker_remove();
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] leftover marker from the previous run: "
                      << (removed ? "removed the temporary connection" : "the temporary connection was already gone");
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
    (void) channel;
    auto &s = S();
    const auto gen = req_gen;
    struct key_guard_t {
      std::string &k;
      ~key_guard_t() {
        wipe(k);
      }
    } kg {key};

    auto finish = [&s, gen](std::uint8_t state, std::uint32_t reason) {
      bool published;
      bool superseded = false;
      {
        std::lock_guard lk(s.mtx);
        published = s.book.publish(gen, false, state, 0, reason, 0, lh::clock::now());
        if (published && s.cur) {
          // 上一輪還在跑的看門狗一併收掉（下一圈就離開熱點），不讓它蓋掉這個結果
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

    // 上一輪：同一個 SSID 而且網卡還連著＝沿用（跨場延續）；其他情況先把上一輪的連線收掉
    std::optional<round_t> old;
    std::string prev_uuid;
    {
      std::lock_guard lk(s.mtx);
      if (s.cur) {
        if (s.cur->ssid == ssid) {
          prev_uuid = s.cur->uuid;
        } else {
          old.swap(s.cur);
          s.tracker.expire();
        }
      }
    }
    if (old) {
      leave_round(*old);
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a different hotspot arrived - left the previous one"sv;
    }

    auto a = attempt_join(ssid, key, auth_type, band, prev_uuid);
    if (!a.ok) {
      if (a.state == lh::HS_NO_ADAPTER) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] no free wireless interface (busy=" << a.pick.busy << " unavailable=" << a.pick.unavailable
                           << " band_mismatch=" << a.pick.band_mismatch << ") - interfaces already connected to another network are left alone";
      } else if (a.state == lh::HS_UNSUPPORTED) {
        log_permission_once();
      }
      finish(a.state, a.reason);
      return;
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
        r.uuid = a.adopted && a.foreign ? std::string {} : a.uuid;
        r.conn_path = a.conn_path;
        r.ac_path = a.ac_path;
        r.dev_path = a.dev_path;
        r.iface = a.iface;
        r.foreign = a.foreign;
        s.cur = std::move(r);
        s.tracker.arm(now);
        s.book.watch_publish(gen, lh::HS_TRYING, 0, 0, 1, now);
        ensure_wd_locked(s);
      }
    }
    if (replaced) {
      if (replaced->ac_path != a.ac_path) {
        replaced->uuid.clear();  // 標記檔已經是這一次的 UUID
        leave_round(*replaced);
      } else {
        wipe(replaced->key);
      }
    }
    if (!armed) {
      // 建好之後才發現過期（更新的 INFO／QUERY／CLOSED 到了）：自己建的收掉
      if (!a.adopted) {
        nm_leave(a.ac_path, a.conn_path);
        marker_remove();
      }
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request arrived while connecting - undone"sv;
      return;
    }
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] " << (a.adopted ? "already connected on " : "joining the headset hotspot on ") << a.iface
                    << (a.pick.already ? "" : " (temporary in-memory connection, no default route)")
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
    const auto ds = std::chrono::duration_cast<std::chrono::milliseconds>(lh::clock::now() - s.book.pub_at).count() / 100;
    out.elapsed_ds = static_cast<std::uint16_t>(std::clamp<std::int64_t>(ds, 0, 65535));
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
      const auto pick = lh::pick_device(list_devices({}, {}), 0);
      state = pick.index >= 0 ? lh::HS_READY : lh::HS_NO_ADAPTER;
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
