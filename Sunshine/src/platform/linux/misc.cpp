/**
 * @file src/platform/linux/misc.cpp
 * @brief Miscellaneous definitions for Linux.
 */

// Required for in6_pktinfo with glibc headers
#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif

// standard includes
#include <atomic>
#include <algorithm>
#include <bitset>
#include <cstring>
#include <ctime>  // clock_gettime：§VR vr_clock_ticks()
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>

// platform includes
#include <arpa/inet.h>
#include <dlfcn.h>
#include <gio/gio.h>  // For RTKit
#include <ifaddrs.h>
#include <net/if.h>  // IFF_UP, IFF_LOOPBACK for §MP-ADV enum_net_interfaces
#include <netinet/in.h>
#include <netinet/udp.h>
#include <pwd.h>
#include <sys/resource.h>  // For setpriority
#include <sys/socket.h>

#ifdef __FreeBSD__
  #include <net/if_dl.h>  // For sockaddr_dl, LLADDR, and AF_LINK
  #include <sys/syscall.h>  // For syscall: SYS_thr_self
  #include <sys/thr.h>  // For thr_self
#endif

// lib includes
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <boost/process/v1.hpp>
#include <fcntl.h>
#include <unistd.h>

#ifdef __linux__
  #include <dirent.h>
  #include <sys/capability.h>
  #include <sys/prctl.h>
  #ifndef PR_CAP_AMBIENT
    #define PR_CAP_AMBIENT 47
  #endif
  #ifndef PR_CAP_AMBIENT_RAISE
    #define PR_CAP_AMBIENT_RAISE 2
  #endif
  #ifndef PR_CAP_AMBIENT_CLEAR_ALL
    #define PR_CAP_AMBIENT_CLEAR_ALL 4
  #endif
#endif

// local includes
#include "display_wake.h"
#include "drm_broker.h"
#include "flat_mv_gpu_hint.h"
#include "graphics.h"
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
  #include "kwin_vdisplay.h"
#endif
#include "misc.h"
#include "probe_identity.h"
#include "src/config.h"
#include "src/cursor_visibility.h"
#include "src/entry_handler.h"
#include "src/kwin_cursor_stream.h"  // §CLIENT-CURSOR（Linux／KWin 虛擬螢幕）
#include "src/linux_cursor.h"        // §CLIENT-CURSOR（Linux／KMS）
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/send_deadline.h"
#include "src/video.h"
#include "src/vr/vr_orchestrator.h"
#include "src/vr/vr_platform.h"
#include "vaapi.h"
#if !defined(__FreeBSD__)
  #include "src/platform/linux/display_linux_vr.h"
#endif
#if defined(__linux__)
  #include "src/platform/linux/vr_linux_hotspot.h"
#endif

#ifdef __GNUC__
  #define SUNSHINE_GNUC_EXTENSION __extension__
#else
  #define SUNSHINE_GNUC_EXTENSION
#endif

#ifndef SOL_IP
  #define SOL_IP IPPROTO_IP
#endif
#ifndef SOL_IPV6
  #define SOL_IPV6 IPPROTO_IPV6
#endif
#ifndef SOL_UDP
  #define SOL_UDP IPPROTO_UDP
#endif

using namespace std::literals;
namespace fs = std::filesystem;
namespace bp = boost::process::v1;

window_system_e window_system;

namespace dyn {
  void *handle(const std::vector<const char *> &libs) {
    if (libs.empty()) {
      return nullptr;
    }

    void *handle = nullptr;

    for (auto lib : libs) {
      handle = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
      if (handle) {
        return handle;
      }
    }

    std::stringstream ss;
    ss << "Couldn't find any of the following libraries: ["sv << libs.front();
    std::for_each(std::begin(libs) + 1, std::end(libs), [&](auto lib) {
      ss << ", "sv << lib;
    });

    ss << ']';

    BOOST_LOG(error) << ss.str();

    return nullptr;
  }

  int load(void *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict) {
    if (!handle) {
      return -1;
    }

    int err = 0;
    for (auto &func : funcs) {
      TUPLE_2D_REF(fn, name, func);

      *fn = SUNSHINE_GNUC_EXTENSION(apiproc) dlsym(handle, name);

      if (!*fn && strict) {
        BOOST_LOG(error) << "Couldn't find function: "sv << name;

        err = -1;
      }
    }

    return err;
  }
}  // namespace dyn

namespace platf {

#ifdef __linux__
  namespace {
    std::string cap_status_field(const char *key) {
      std::ifstream in("/proc/self/status");
      std::string line;
      const std::string prefix = std::string(key) + ":";
      while (std::getline(in, line)) {
        if (line.compare(0, prefix.size(), prefix) != 0) {
          continue;
        }
        auto pos = line.find_first_not_of(" \t", prefix.size());
        if (pos == std::string::npos) {
          return "?"s;
        }
        return line.substr(pos);
      }
      return "?"s;
    }

    void log_cap_sets(const char *where) {
      BOOST_LOG(info) << "[VIPLE-CAP] "sv << where
                      << " CapPrm="sv << cap_status_field("CapPrm")
                      << " CapEff="sv << cap_status_field("CapEff")
                      << " CapAmb="sv << cap_status_field("CapAmb")
                      << " CapInh="sv << cap_status_field("CapInh");
    }

    // 依上游 Sunshine ecba5c3c：CAP_SYS_ADMIN 只給 KMS 讀 framebuffer；CAP_SYS_NICE 給 EGL 高優先權 context 與排程優先權。
    constexpr cap_value_t k_full_caps[] = {CAP_SYS_ADMIN, CAP_SYS_NICE};
    constexpr cap_value_t k_admin_caps[] = {CAP_SYS_ADMIN};

    std::span<const cap_value_t> elevated_caps(bool all_caps) {
      if (all_caps) {
        return std::span<const cap_value_t> {k_full_caps};
      }
      return std::span<const cap_value_t> {k_admin_caps};
    }

    /// drop_startup_privileges() 在 logging 起來之前執行，結果先存在這裡
    struct startup_drop_note_t {
      bool ran = false;
      int threads_before = -1;  ///< 降權前行程內的執行緒數（/proc/self/task）；-1＝讀不到
      bool had_admin = false;  ///< 主執行緒原本持有 CAP_SYS_ADMIN
      bool dropped = false;  ///< 主執行緒的 CAP_SYS_ADMIN 已移除
    };

    startup_drop_note_t startup_drop_note;

    int count_process_threads() {
      DIR *dir = opendir("/proc/self/task");
      if (!dir) {
        return -1;
      }
      int n = 0;
      while (const dirent *ent = readdir(dir)) {
        if (ent->d_name[0] != '.') {
          ++n;
        }
      }
      closedir(dir);
      return n;
    }
  }  // namespace

  bool has_elevated_privileges(bool all_caps) {
    // 依上游 Sunshine ecba5c3c；另外每條路徑都 cap_free，也不寫 log（main() 開頭 logging 還沒起來）
    const cap_t caps = cap_get_proc();
    if (!caps) {
      return false;
    }
    bool found = false;
    for (const auto c : elevated_caps(all_caps)) {
      for (const auto set : {CAP_EFFECTIVE, CAP_PERMITTED}) {
        cap_flag_value_t value = CAP_CLEAR;
        if (cap_get_flag(caps, c, set, &value) == 0 && value == CAP_SET) {
          found = true;
        }
      }
    }
    cap_free(caps);
    return found;
  }

  bool drop_elevated_privileges(bool all_caps) {
    // 依上游 Sunshine ecba5c3c。capability 是每條執行緒各自一份，這裡只改呼叫這條執行緒。
    // 上游在這裡另外設 PR_SET_DUMPABLE=1；這裡不設，portal 路徑在 finalize_portal_security() 自己處理。
    const auto to_drop = elevated_caps(all_caps);
    const cap_t caps = cap_get_proc();
    if (!caps) {
      return false;
    }
    bool ok = cap_set_flag(caps, CAP_EFFECTIVE, (int) to_drop.size(), to_drop.data(), CAP_CLEAR) == 0 &&
              cap_set_flag(caps, CAP_PERMITTED, (int) to_drop.size(), to_drop.data(), CAP_CLEAR) == 0 &&
              cap_set_proc(caps) == 0;
    cap_free(caps);
    return ok;
  }

  void drop_startup_privileges() {
    // §DRM-BROKER：DRM 小行程先在主執行緒還持有 CAP_SYS_ADMIN 時 fork（繼承當時的集合），接著主執行緒丟掉 CAP_SYS_ADMIN。
    // CAP_SYS_NICE 保留（EGL 高優先權 context、setpriority）。這之後這個行程建立的執行緒與子程式都不帶 CAP_SYS_ADMIN。
    startup_drop_note.ran = true;
    startup_drop_note.threads_before = count_process_threads();
    startup_drop_note.had_admin = has_elevated_privileges(false);
    if (startup_drop_note.had_admin) {
  #ifdef SUNSHINE_BUILD_DRM
      drm_broker::start();
  #endif
      startup_drop_note.dropped = drop_elevated_privileges(false) && !has_elevated_privileges(false);
    }
  }

  void log_startup_privilege_drop() {
    if (!startup_drop_note.ran) {
      return;
    }
    if (!startup_drop_note.had_admin) {
      BOOST_LOG(info) << "[VIPLE-CAP] main thread started without CAP_SYS_ADMIN (KMS capture needs setcap)"sv;
    }
    else if (startup_drop_note.dropped) {
      BOOST_LOG(info) << "[VIPLE-CAP] main thread dropped CAP_SYS_ADMIN at startup; kept CAP_SYS_NICE. threads before drop="sv
                      << startup_drop_note.threads_before;
    }
    else {
      BOOST_LOG(error) << "[VIPLE-CAP] main thread failed to drop CAP_SYS_ADMIN at startup"sv;
    }
  #ifdef SUNSHINE_BUILD_DRM
    drm_broker::log_startup();
  #endif
    if (startup_drop_note.threads_before > 1) {
      // 降權之前就存在的執行緒會留著 CAP_SYS_ADMIN
      BOOST_LOG(warning) << "[VIPLE-CAP] "sv << startup_drop_note.threads_before
                         << " threads existed before the startup capability drop; they keep their capabilities"sv;
    }
  }

  void clear_ambient_caps() {
    // 只清 ambient。permitted／inheritable 留著：EGL 在行程內拉 CAP_EFFECTIVE，setpriority／RTKit 也是對自己，
    // 子程式不需要 CAP_SYS_NICE。
    // 沒有 file capability 的 exec 只會繼承 ambient，清掉之後子程式的 CapPrm／CapEff／CapAmb 都是 0。
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
      BOOST_LOG(error) << "[VIPLE-CAP] PR_CAP_AMBIENT_CLEAR_ALL failed: "sv << strerror(errno);
    }
    log_cap_sets("ambient cleared");
  }

  void raise_ambient_for_reexec() {
    // exec 自己（自我更新、restart）之前才做。xdg-open、prep／undo、遊戲不要走這裡。
    // cap_set_proc 改 inheritable 會把 ambient 清掉，所以 RAISE 必須在那之後。
    cap_t caps = cap_get_proc();
    if (!caps) {
      BOOST_LOG(error) << "[VIPLE-CAP] cap_get_proc failed before re-exec: "sv << strerror(errno);
      return;
    }

    cap_value_t keep[2];
    int keep_n = 0;
    const cap_value_t want[2] = {CAP_SYS_ADMIN, CAP_SYS_NICE};
    for (cap_value_t cap : want) {
      cap_flag_value_t permitted = CAP_CLEAR;
      if (cap_get_flag(caps, cap, CAP_PERMITTED, &permitted) != 0 || permitted != CAP_SET) {
        continue;
      }
      keep[keep_n++] = cap;
    }

    if (keep_n == 0) {
      BOOST_LOG(warning) << "[VIPLE-CAP] re-exec: no permitted CAP_SYS_ADMIN/CAP_SYS_NICE to raise"sv;
      cap_free(caps);
      log_cap_sets("re-exec unchanged");
      return;
    }

    if (cap_set_flag(caps, CAP_INHERITABLE, keep_n, keep, CAP_SET) != 0 || cap_set_proc(caps) != 0) {
      BOOST_LOG(error) << "[VIPLE-CAP] failed to set inheritable before re-exec: "sv << strerror(errno);
      cap_free(caps);
      return;
    }
    cap_free(caps);

    for (int i = 0; i < keep_n; ++i) {
      if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, keep[i], 0, 0) != 0) {
        BOOST_LOG(error) << "[VIPLE-CAP] PR_CAP_AMBIENT_RAISE "sv << keep[i] << " failed: "sv << strerror(errno);
      }
    }
    log_cap_sets("ambient raised for re-exec");
  }
#endif
  using ifaddr_t = util::safe_ptr<ifaddrs, freeifaddrs>;

  ifaddr_t get_ifaddrs() {
    ifaddrs *p {nullptr};

    getifaddrs(&p);

    return ifaddr_t {p};
  }

  /**
   * @brief Performs migration if necessary, then returns the appdata directory.
   * @details This is used for the log directory, so it cannot invoke Boost logging!
   * @return The path of the appdata directory that should be used.
   */
  fs::path appdata() {
    static std::once_flag migration_flag;
    static fs::path config_path;

    // Ensure migration is only attempted once
    std::call_once(migration_flag, []() {
      bool found = false;
      bool migrate_config = true;
      const char *dir;
      const char *homedir;
      const char *migrate_envvar;

      // Get the home directory
      if ((homedir = getenv("HOME")) == nullptr || strlen(homedir) == 0) {
        // If HOME is empty or not set, use the current user's home directory
        // §REVIEW-1215 R008：UID 查不到 passwd 項目時 getpwuid() 會回 NULL，不能直接解參考。
        const struct passwd *pw = getpwuid(geteuid());
        if (pw != nullptr && pw->pw_dir != nullptr) {
          homedir = pw->pw_dir;
        } else {
          std::cerr << "Unable to determine home directory; using /tmp" << std::endl;
          homedir = "/tmp";
        }
      }

      // May be set if running under a systemd service with the ConfigurationDirectory= option set.
      if ((dir = getenv("CONFIGURATION_DIRECTORY")) != nullptr && strlen(dir) > 0) {
        found = true;
        config_path = fs::path(dir) / "sunshine"sv;
      }
      // Otherwise, follow the XDG base directory specification:
      // https://specifications.freedesktop.org/basedir-spec/basedir-spec-latest.html
      if (!found && (dir = getenv("XDG_CONFIG_HOME")) != nullptr && strlen(dir) > 0) {
        found = true;
        config_path = fs::path(dir) / "sunshine"sv;
      }
      // As a last resort, use the home directory
      if (!found) {
        migrate_config = false;
        config_path = fs::path(homedir) / ".config/sunshine"sv;
      }

      // migrate from the old config location if necessary
      migrate_envvar = getenv("SUNSHINE_MIGRATE_CONFIG");
      if (migrate_config && found && migrate_envvar && strcmp(migrate_envvar, "1") == 0) {
        std::error_code ec;
        fs::path old_config_path = fs::path(homedir) / ".config/sunshine"sv;
        if (old_config_path != config_path && fs::exists(old_config_path, ec)) {
          if (!fs::exists(config_path, ec)) {
            std::cout << "Migrating config from "sv << old_config_path << " to "sv << config_path << std::endl;
            if (!ec) {
              // Create the new directory tree if it doesn't already exist
              fs::create_directories(config_path, ec);
            }
            if (!ec) {
              // Copy the old directory into the new location
              // NB: We use a copy instead of a move so that cross-volume migrations work
              fs::copy(old_config_path, config_path, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
            }
            if (!ec) {
              // If the copy was successful, delete the original directory
              fs::remove_all(old_config_path, ec);
              if (ec) {
                std::cerr << "Failed to clean up old config directory: " << ec.message() << std::endl;

                // This is not fatal. Next time we start, we'll warn the user to delete the old one.
                ec.clear();
              }
            }
            if (ec) {
              std::cerr << "Migration failed: " << ec.message() << std::endl;
              config_path = old_config_path;
            }
          } else {
            // We cannot use Boost logging because it hasn't been initialized yet!
            std::cerr << "Config exists in both "sv << old_config_path << " and "sv << config_path << ". Using "sv << config_path << " for config" << std::endl;
            std::cerr << "It is recommended to remove "sv << old_config_path << std::endl;
          }
        }
      }
    });

    return config_path;
  }

  std::string from_sockaddr(const sockaddr *const ip_addr) {
    if (!ip_addr) {
      return {};
    }
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
    }

    return std::string {data};
  }

  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const ip_addr) {
    if (!ip_addr) {
      return {0, {}};
    }
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    std::uint16_t port = 0;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
      port = ((sockaddr_in6 *) ip_addr)->sin6_port;
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
      port = ((sockaddr_in *) ip_addr)->sin_port;
    }

    return {port, std::string {data}};
  }

  /**
   * @brief §MP-ADV 列舉本機所有可用網路介面（Linux 實作）。
   * 使用 getifaddrs()，過濾 loopback / 虛擬介面 / link-local。
   */
  std::vector<advertised_interface> enum_net_interfaces() {
    std::vector<advertised_interface> result;
    auto ifa = get_ifaddrs();

    for (auto pos = ifa.get(); pos != nullptr; pos = pos->ifa_next) {
      if (!pos->ifa_addr) continue;
      if (pos->ifa_addr->sa_family != AF_INET) continue;  // 只收 IPv4
      if (!(pos->ifa_flags & IFF_UP)) continue;
      if (pos->ifa_flags & IFF_LOOPBACK) continue;

      if (!pos->ifa_name) continue;
      std::string ifname(pos->ifa_name);

      // 跳過虛擬介面
      if (ifname.find("docker") != std::string::npos ||
          ifname.find("br-") != std::string::npos ||
          ifname.find("veth") != std::string::npos ||
          ifname.find("virbr") != std::string::npos) {
        continue;
      }

      char addrStr[INET_ADDRSTRLEN] = {};
      inet_ntop(AF_INET, &((sockaddr_in *)pos->ifa_addr)->sin_addr, addrStr, sizeof(addrStr));

      // 跳過 link-local
      if (strncmp(addrStr, "169.254.", 8) == 0) continue;

      // 分類介面
      std::string type;
      if (ifname.find("tun") == 0 || ifname.find("tap") == 0 ||
          ifname.find("wg") == 0 || ifname.find("tailscale") == 0) {
        type = "vpn";
      } else if (ifname.find("wl") == 0) {
        type = "wifi";
      } else if (ifname.find("eth") == 0 || ifname.find("en") == 0) {
        type = "ethernet";
      } else {
        type = "other";
      }

      result.push_back({std::string(addrStr), ifname, type});
    }

    log_advertised_interfaces_if_changed(result);  // §PERF-1113-R2（A2）：清單變了才印

    return result;
  }

  std::string get_mac_address(const std::string_view &address) {
    auto ifaddrs = get_ifaddrs();

#ifdef __FreeBSD__
    // On FreeBSD, we need to find the interface name first, then look for its AF_LINK entry
    std::string interface_name;
    for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
      if (pos->ifa_addr && address == from_sockaddr(pos->ifa_addr)) {
        interface_name = pos->ifa_name;
        break;
      }
    }

    if (!interface_name.empty()) {
      // Find the AF_LINK entry for this interface to get MAC address
      for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
        if (pos->ifa_addr && pos->ifa_addr->sa_family == AF_LINK && interface_name == pos->ifa_name) {
          auto sdl = (struct sockaddr_dl *) pos->ifa_addr;
          auto mac = (unsigned char *) LLADDR(sdl);

          // Format MAC address as XX:XX:XX:XX:XX:XX
          std::ostringstream mac_stream;
          mac_stream << std::hex << std::setfill('0');
          for (int i = 0; i < sdl->sdl_alen; i++) {
            if (i > 0) {
              mac_stream << ':';
            }
            mac_stream << std::setw(2) << (int) mac[i];
          }
          return mac_stream.str();
        }
      }
    }
#else
    // On Linux, read MAC address from sysfs
    for (auto pos = ifaddrs.get(); pos != nullptr; pos = pos->ifa_next) {
      if (pos->ifa_addr && address == from_sockaddr(pos->ifa_addr)) {
        if (!pos->ifa_name) continue;
        std::ifstream mac_file("/sys/class/net/"s + pos->ifa_name + "/address");
        if (mac_file.good()) {
          std::string mac_address;
          std::getline(mac_file, mac_address);
          return mac_address;
        }
      }
    }
#endif

    // §PERF-1113-R2（A2）：每個位址只警告一次（VPN 介面沒有實體位址，原本每次 /serverinfo 都印）
    if (mac_miss_first_time(address)) {
      BOOST_LOG(warning) << "Unable to find MAC address for "sv << address << " (logged once per address)"sv;
    }
    return "00:00:00:00:00:00"s;
  }

  bp::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, bp::group *group) {
    // clang-format off
    if (!group) {
      if (!file) {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > bp::null, bp::std_err > bp::null, bp::limit_handles, ec);
      }
      else {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > file, bp::std_err > file, bp::limit_handles, ec);
      }
    }
    else {
      if (!file) {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > bp::null, bp::std_err > bp::null, bp::limit_handles, ec, *group);
      }
      else {
        return bp::child(cmd, env, bp::start_dir(working_dir), bp::std_in < bp::null, bp::std_out > file, bp::std_err > file, bp::limit_handles, ec, *group);
      }
    }
    // clang-format on
  }

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url) {
    // set working dir to user home directory
    const char *home = std::getenv("HOME");
    auto working_dir = boost::filesystem::path(home ? home : "/tmp");
    // Sanitize url to avoid command injection with quotes or newlines
    // §REVIEW-1215 R008：雙引號內仍會展開 $、反引號與反斜線，一併拒絕以免未來接外部字串時被注入。
    if (url.find('"') != std::string::npos || url.find('\n') != std::string::npos || url.find('\r') != std::string::npos ||
        url.find('$') != std::string::npos || url.find('`') != std::string::npos || url.find('\\') != std::string::npos) {
      BOOST_LOG(warning) << "Invalid characters in URL: "sv << url;
      return;
    }
    std::string cmd = R"(xdg-open ")" + url + R"(")";

    boost::process::v1::environment _env = boost::this_process::environment();
    std::error_code ec;
    auto child = run_command(false, false, cmd, working_dir, _env, nullptr, ec, nullptr);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't open url ["sv << url << "]: System: "sv << ec.message();
    } else {
      BOOST_LOG(info) << "Opened url ["sv << url << "]"sv;
      child.detach();
    }
  }

  namespace {
    /**
     * @brief 直接設這條執行緒的 nice 值。
     *
     * 用 setcap 裝起來的主機（KMS 擷取）有 CAP_SYS_NICE，但只在 permitted：要先拉成 effective，核心才看得到，設完放掉。
     * RTKit 在這種裝法上不可用——系統服務不在使用者的登入工作階段裡，polkit 不給。
     * @return 0＝設好了，否則是 errno。
     */
    int set_thread_nice(int nice) {
      if (setpriority(PRIO_PROCESS, 0, nice) == 0) {
        return 0;
      }
      int err = errno;
#ifdef __linux__
      const cap_t caps = cap_get_proc();
      if (!caps) {
        return err;
      }
      const cap_value_t cap = CAP_SYS_NICE;
      cap_flag_value_t permitted = CAP_CLEAR;
      cap_flag_value_t effective = CAP_CLEAR;
      if (cap_get_flag(caps, cap, CAP_PERMITTED, &permitted) == 0 && permitted == CAP_SET &&
          cap_get_flag(caps, cap, CAP_EFFECTIVE, &effective) == 0 && effective == CAP_CLEAR &&
          cap_set_flag(caps, CAP_EFFECTIVE, 1, &cap, CAP_SET) == 0 && cap_set_proc(caps) == 0) {
        err = setpriority(PRIO_PROCESS, 0, nice) == 0 ? 0 : errno;
        if (cap_set_flag(caps, CAP_EFFECTIVE, 1, &cap, CAP_CLEAR) != 0 || cap_set_proc(caps) != 0) {
          BOOST_LOG(warning) << "[VIPLE-CAP] CAP_SYS_NICE stayed effective after setting the thread priority"sv;
        }
      }
      cap_free(caps);
#endif
      return err;
    }
  }  // namespace

  void adjust_thread_priority(thread_priority_e priority) {
#if defined(__FreeBSD__)
    pid_t tid = syscall(SYS_thr_self);
#else
    pid_t tid = syscall(SYS_gettid);
#endif
    bool success = false;
    int32_t linux_nice;

    using enum thread_priority_e;
    switch (priority) {
      case low:
        linux_nice = 10;
        break;
      case normal:
        linux_nice = 0;
        break;
      case high:
        linux_nice = -10;
        break;
      case critical:
        linux_nice = -15;
        break;
      default:
        BOOST_LOG(debug) << "Unknown thread priority: "sv << std::to_underlying(priority);
        return;
    }

    const int direct = set_thread_nice(linux_nice);
    if (direct == 0) {
      BOOST_LOG(debug) << "setpriority success for nice "sv << linux_nice;
      return;
    }

    g_autoptr(GError) err = nullptr;
    // §REVIEW-1215 R008：g_bus_get_sync() 與 call_sync() 的回傳都要釋放，否則每次呼叫漏一個參考與 variant。
    g_autoptr(GDBusConnection) conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);

    if (conn) {
      g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        conn,
        "org.freedesktop.RealtimeKit1",
        "/org/freedesktop/RealtimeKit1",
        "org.freedesktop.RealtimeKit1",
        "MakeThreadHighPriority",
        g_variant_new("(ti)", (guint64) tid, linux_nice),
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        nullptr,
        &err
      );

      if (!err && reply != nullptr) {
        success = true;
        BOOST_LOG(debug) << "RTKit: Successfully set priority to "sv << linux_nice;
      } else {
        BOOST_LOG(debug) << "RTKit: Could not set priority: "sv << (err ? err->message : "no reply");
        g_clear_error(&err);
      }
    }

    if (!success) {
      // 每條重要執行緒每一場都會走到這裡，同一個原因印一次就好
      static std::atomic_flag warned = ATOMIC_FLAG_INIT;
      if (!warned.test_and_set()) {
        BOOST_LOG(warning) << "setpriority failed for nice "sv << linux_nice << ": "sv << strerror(direct)
                           << " (no CAP_SYS_NICE and RTKit refused; logged once)"sv;
      }
    }
  }

  void set_thread_name(const std::string &name) {
    pthread_setname_np(pthread_self(), name.c_str());
  }

  void enable_mouse_keys() {
    // Unimplemented
  }

  cursor_visibility::sample_e cursor_visibility_sample() {
    return cursor_visibility::g_captured.load(cursor_visibility::clock_ms());
  }

  namespace {
    // §CLIENT-CURSOR（Linux／KMS）：kmsgrab 發布的最新游標快照（擷取執行緒寫、取樣執行緒讀）。
    struct kms_cursor_store_t {
      std::mutex mtx;
      std::optional<kms_cursor_snapshot_t> snap;
    };
    kms_cursor_store_t &kms_cursor_store() {
      static kms_cursor_store_t store;
      return store;
    }
  }  // namespace

  void publish_kms_cursor_snapshot(kms_cursor_snapshot_t snapshot) {
    auto &store = kms_cursor_store();
    std::lock_guard lk {store.mtx};
    store.snap = std::move(snapshot);
  }

  std::optional<kms_cursor_snapshot_t> read_kms_cursor_snapshot() {
    auto &store = kms_cursor_store();
    std::lock_guard lk {store.mtx};
    return store.snap;
  }

  namespace {
    // §CLIENT-CURSOR（Linux／KWin）：portalgrab 的 B 回呼發布的最新快照（PipeWire 執行緒寫、取樣執行緒讀）。
    struct kwin_cursor_store_t {
      std::mutex mtx;
      std::optional<kwin_cursor_snapshot_t> snap;
    };
    kwin_cursor_store_t &kwin_cursor_store() {
      static kwin_cursor_store_t store;
      return store;
    }
  }  // namespace

  void publish_kwin_cursor_snapshot(kwin_cursor_snapshot_t snapshot) {
    auto &store = kwin_cursor_store();
    std::lock_guard lk {store.mtx};
    store.snap = std::move(snapshot);
  }

  std::optional<kwin_cursor_snapshot_t> read_kwin_cursor_snapshot() {
    auto &store = kwin_cursor_store();
    std::lock_guard lk {store.mtx};
    return store.snap;
  }

  /**
   * @brief §CLIENT-CURSOR（Linux）：KWin 虛擬螢幕有 metadata 快照就用它，否則讀 kmsgrab 發布的最新快照經量測判斷。
   * @details KWin 快照活著時直接回（熱點是 meta 給的，不走量測、不注入座標）；KMS 只有擷取才有快照
   *          （portal、wlroots、X11 擷取不發布，一律 unknown），協商在 nvhttp 只在確定會用 KMS 或 KWin 虛擬螢幕時成立。
   *          座標換算：平面在所屬螢幕內的位移是 plane － img_offset（照 blend_cursor 的既有算法），
   *          再加這台螢幕在桌面裡的位移 screen_offset，就是「從整個桌面左上角算起的像素」，
   *          與 host_point_to_stream_position／abs_mouse 的主機座標同一系。
   *          縮放（env_logical_*／logical_* 與物理尺寸不同）時，物理 CRTC 像素與邏輯座標的比例不是平面像素
   *          能直接推出來的，回 unknown（影像照畫、觀看端送相對移動）；旋轉過的螢幕也回 unknown。
   *          多螢幕可以：位移由合成器的螢幕配置而來。配置不對時量測會落在範圍外，自然不成立。
   *          游標被縮放顯示（dst≠src）時熱點像素也跟著縮，同樣回 unknown。
   *          快照超過 500 ms 沒更新視為擷取已停，回 unknown（measurer 在量測中收到 invalid 樣本會放棄這次）。
   *          是否在畫面靜止時仍被更新：kmsgrab 的擷取迴圈是節拍輪詢，每一圈都走 refresh() → update_cursor()，
   *          與畫面內容無關，所以靜止時 snapshot 的 at_ms 也會一直新（見 kmsgrab.cpp）。
   */
  client_cursor_sample_t client_cursor_sample() {
    client_cursor_sample_t out;

    // §CLIENT-CURSOR（KWin 虛擬螢幕）：B 有 live 快照就直接用它（見上面的 @brief）。座標換算：
    // meta 的 position 是熱點在這個輸出裡的像素位置，加上這台輸出在桌面裡的位移 screen_offset
    // （portalgrab 發布快照時從 display 的 offset_x／offset_y、env_width／env_height 填）就是桌面像素，
    // 與 host_point_to_stream_position／abs_mouse 用的是同一個 display 的 offset（portal 的 touch_port
    // scalar_tpcoords 恆 1：logical 未設定），所以兩邊同一系、可以互相反算。
    // 游標不動就沒有新 buffer、快照的時間不會更新，所以絕對不可以用「多久沒更新」判過期，只看 alive（B 還活著）。
    // 持有上一份圖的 shared_ptr 比照 KMS：舊的那份還活著，新圖就不會拿到同一個位址，比對位址才可靠。
    thread_local std::shared_ptr<const std::vector<std::uint8_t>> kwin_pixels;
    thread_local kwin_cursor_stream::shape_result_t kwin_shape;
    thread_local bool kwin_shape_ready = false;
    thread_local bool kwin_had_pixels = false;
    if (const auto snap = read_kwin_cursor_snapshot(); snap && snap->alive) {
      out.pos_lag_ms = 60;  // 照 KMS：擷取一張才讀一次位置
      out.screen_width = snap->display_width;
      out.screen_height = snap->display_height;
      if (!snap->has) {
        // B 活著但第一個游標 buffer 還沒到：回 unknown，不落到下面的 KMS（上一場的 KMS 快照可能還在 500 ms 內新鮮）。
        out.shape_unknown = true;
        return out;
      }
      if (!snap->visible) {
        // id==0：游標藏起來或不在這個輸出。只有這台是唯一啟用的輸出時才是真的藏起來，
        // 還有別台在開就是不知道在不在場（觀看端按影像裡的游標走，不誤判 hidden 去鎖滑鼠）。
        out.visibility = snap->sole_output ? cursor_visibility::sample_e::hidden : cursor_visibility::sample_e::unknown;
        out.shape_unknown = true;  // watch 端清掉上一支形狀（再出現時沒有新圖也會沿用同一份像素、重新採用回來）
        return out;
      }
      // 看得見：位置是輸出像素＋位移（上面座標換算的說明）；圖還沒來過就先回 unknown（不回 shown 沒形狀，
      // 否則 tracker 會判 FREE，串流端可能拿上一支游標的形狀編號陪這個位置送出）。
      out.ok = true;
      out.x = snap->pos_x + snap->screen_offset_x;
      out.y = snap->pos_y + snap->screen_offset_y;
      if (!snap->pixels) {
        out.ok = false;
        out.shape_unknown = true;
        return out;
      }
      bool shape_fresh = false;
      if (kwin_pixels.get() != snap->pixels.get() || !kwin_shape_ready) {
        shape_fresh = kwin_had_pixels;  // 第一份沒有「上一支」可比（watch 端沒有 shape 時會自己採用）
        kwin_pixels = snap->pixels;
        kwin_had_pixels = true;
        kwin_shape_ready = true;
        kwin_shape = {};
        if (snap->src_w > 0 && snap->src_h > 0 &&
            snap->pixels->size() == static_cast<std::size_t>(snap->src_w) * snap->src_h * 4) {
          kwin_shape = kwin_cursor_stream::shape_from_premult_rgba(
            snap->pixels->data(), snap->src_w, snap->src_h, snap->hot_x, snap->hot_y);
        }
      }
      if (kwin_shape.status == kwin_cursor_stream::shape_status_e::ok) {
        out.visibility = cursor_visibility::sample_e::shown;
        out.has_shape = true;
        out.shape_fresh = shape_fresh;
        out.shape = kwin_shape.shape;
      } else if (kwin_shape.status == kwin_cursor_stream::shape_status_e::blank) {
        // 圖全透明就是藏起來（和 id==0 的 hidden 同一處理，只是這次游標在這個輸出）。
        out.visibility = cursor_visibility::sample_e::hidden;
        out.ok = false;
        out.shape_unknown = true;
      } else {
        // 太大（裁完或含熱點展開超過 128）或熱點／圖不合法：回 unknown，不回 shown、不送形狀。
        out.ok = false;
        out.shape_unknown = true;
      }
      return out;
    }

    // 每條取樣執行緒自己一份（與 Windows 取樣相同）：多場同時取樣互不干擾，熱點快取與退避都是這一場的。
    thread_local linux_cursor::measurer_t measurer;
    thread_local linux_cursor::prepared_t prepared;
    // 持有上一份點陣的 shared_ptr（不只是比指標）：舊的那份還活著，新的一份就不會拿到同一個位址，
    // 比對位址才不會把「剛好重用同一個位址的新點陣」誤判成沒變。
    thread_local std::shared_ptr<const std::vector<std::uint8_t>> prepared_pixels;
    thread_local unsigned long last_serial = 0;
    thread_local bool have_serial = false;
    thread_local std::uint64_t last_measured_log_ms = 0;
    thread_local std::uint64_t last_failed_log_ms = 0;
    thread_local std::uint64_t last_waiting_log_ms = 0;

    const auto now_ms = cursor_visibility::clock_ms();
    linux_cursor::sample_in_t in;
    in.now_ms = now_ms;
    in.mouse_enabled = config::input.mouse;

    bool shape_fresh = false;
    const char *idle_reason = "no cursor data";
    int offset_x = 0;
    int offset_y = 0;
    if (const auto snap = read_kms_cursor_snapshot(); snap && snap->has) {
      if (!have_serial || snap->serial != last_serial) {
        shape_fresh = have_serial;  // 第一份沒有「上一支」可比，不算新鮮（快照端沒有 shape 時 watch 會自己採用）
        last_serial = snap->serial;
        have_serial = true;
      }
      const bool fresh = now_ms >= snap->at_ms && now_ms - snap->at_ms <= 500;
      const bool coords_supported = snap->screen_offset_x >= 0 && snap->screen_offset_y >= 0 &&
                                    snap->img_offset_x == 0 && snap->img_offset_y == 0 &&
                                    snap->display_width > 0 && snap->display_height > 0 &&
                                    snap->screen_offset_x + snap->display_width <= snap->env_width &&
                                    snap->screen_offset_y + snap->display_height <= snap->env_height &&
                                    (snap->env_logical_width == 0 || snap->env_logical_width == snap->env_width) &&
                                    (snap->env_logical_height == 0 || snap->env_logical_height == snap->env_height) &&
                                    (snap->logical_width == 0 || snap->logical_width == snap->display_width) &&
                                    (snap->logical_height == 0 || snap->logical_height == snap->display_height);
      const bool dims_supported = snap->fb_present && !snap->rotated &&
                                  snap->src_w > 0 && snap->src_h > 0 &&
                                  snap->dst_w == snap->src_w && snap->dst_h == snap->src_h &&
                                  snap->pixels && snap->pixels->size() == static_cast<std::size_t>(snap->src_w) * snap->src_h * 4;
      idle_reason = !fresh ? "capture stopped" : !snap->fb_present ? "no cursor on this screen" :
                    !coords_supported ? "screen layout or scaling" : "cursor size or rotation";
      if (fresh && coords_supported && dims_supported) {
        // 點陣只在 serial 變時才換新一份（shared_ptr 換了），內容轉換跟著在這裡做，沒變就沿用上一格。
        if (prepared_pixels.get() != snap->pixels.get() || prepared.src_w != snap->src_w || prepared.src_h != snap->src_h) {
          prepared = linux_cursor::prepare(snap->pixels->data(), snap->src_w, snap->src_h);
          prepared_pixels = snap->pixels;
        }
        if (prepared.valid) {
          in.valid = true;
          in.fb_present = true;
          in.blank = prepared.blank;
          in.too_big = prepared.too_big;
          // 量測在這台螢幕自己的座標裡做（靠邊判斷看的是這台的邊），進出再加減它在桌面裡的位移
          in.plane_x = snap->plane_x;
          in.plane_y = snap->plane_y;
          in.screen_width = snap->display_width;
          in.screen_height = snap->display_height;
          offset_x = snap->screen_offset_x;
          offset_y = snap->screen_offset_y;
          in.src_w = prepared.src_w;
          in.src_h = prepared.src_h;
          in.crop_x = prepared.crop_x;
          in.crop_y = prepared.crop_y;
          in.crop_w = prepared.crop_w;
          in.crop_h = prepared.crop_h;
          in.hash = prepared.hash;
          in.cropped_shape = prepared.blank ? nullptr : &prepared.shape;
        }
      }
    }

    in.any_button_down = linux_cursor_probe_any_button_down();
    std::uint64_t last_mouse_ms = 0;
    in.have_last_mouse = linux_cursor_probe_last_mouse_ms(last_mouse_ms);
    in.last_mouse_input_ms = last_mouse_ms;

    const auto result = measurer.step(in, [offset_x, offset_y](int x, int y) {
      return linux_cursor_probe_send_abs(x + offset_x, y + offset_y);
    });

    if (result.event) {
      const auto &ev = *result.event;
      if (ev.measured) {
        if (last_measured_log_ms == 0 || (now_ms >= last_measured_log_ms && now_ms - last_measured_log_ms >= 10000)) {
          last_measured_log_ms = now_ms == 0 ? 1 : now_ms;
          BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] hotspot measured " << ev.width << 'x' << ev.height
                          << " hot=(" << ev.hot_x << ',' << ev.hot_y << ") in " << ev.elapsed_ms << " ms";
        }
      } else if (last_failed_log_ms == 0 || (now_ms >= last_failed_log_ms && now_ms - last_failed_log_ms >= 10000)) {
        last_failed_log_ms = now_ms == 0 ? 1 : now_ms;
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] hotspot failed " << linux_cursor::fail_name(ev.reason) << ' ' << ev.width << 'x' << ev.height;
      }
    }

    // 還沒能用觀看端的指標時，每 10 秒最多一行說明原因（沒有座標）。
    if (const char *why = result.vis != linux_cursor::result_t::vis_e::unknown ? nullptr : !in.valid ? idle_reason : result.waiting) {
      if (last_waiting_log_ms == 0 || (now_ms >= last_waiting_log_ms && now_ms - last_waiting_log_ms >= 10000)) {
        last_waiting_log_ms = now_ms == 0 ? 1 : now_ms;
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] host draws the pointer: "sv << why;
      }
    }

    out.visibility = result.vis == linux_cursor::result_t::vis_e::shown ? cursor_visibility::sample_e::shown
                       : result.vis == linux_cursor::result_t::vis_e::hidden ? cursor_visibility::sample_e::hidden
                                                                             : cursor_visibility::sample_e::unknown;
    out.ok = result.pos_valid;
    out.pos_lag_ms = 60;  // 擷取一張才讀一次平面位置，合成器也要到下一次更新才搬：60 張時約兩三張
    out.x = result.x + offset_x;
    out.y = result.y + offset_y;
    out.screen_width = in.screen_width;
    out.screen_height = in.screen_height;
    out.has_shape = result.has_shape;
    out.shape_fresh = shape_fresh && result.has_shape;
    out.shape_unknown = result.shape_unknown;
    if (result.has_shape) {
      out.shape = result.shape;
    }
    return out;
  }

  void streaming_will_start() {
    // Nothing to do
  }

  void streaming_will_stop() {
    // Nothing to do
  }

  namespace {
    // 固定大小、平凡解構：atexit 處理函式執行時，後來才建構的靜態 std::string 可能已經解構
    char g_restart_executable[PATH_MAX] = {};
  }  // namespace

  void set_restart_executable(const std::string &path) {
    if (path.size() < sizeof(g_restart_executable)) {
      std::memcpy(g_restart_executable, path.c_str(), path.size() + 1);
    }
  }

  void restart_on_exit() {
#if defined(__linux__) && defined(SUNSHINE_BUILD_DRM)
    // §DRM-BROKER：execv 不換 pid，舊的小行程還是這個行程的子行程；先收掉，新的映像會自己再 fork 一個
    drm_broker::shutdown("server restart");
#endif
#ifdef __linux__
    // main 的區域物件（含虛擬輸入）在 std::exit 跑 atexit 之前就拆掉了。
    // 這裡只把 ambient 補回去，讓下一個行程啟動時還有 KMS 要用的 permitted；
    // 那個行程一進 main 會再清掉 ambient。
    raise_ambient_for_reexec();
#endif

    char executable[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", executable, PATH_MAX - 1);
    if (len == -1) {
      BOOST_LOG(fatal) << "readlink() failed: "sv << errno;
      return;
    }
    executable[len] = '\0';

    // VipleStream §SELF-UPDATE：dpkg 換掉執行檔後 /proc/self/exe 會變成
    // ".../viplestream-server (deleted)"，execv 必 ENOENT。去掉尾綴（新檔已在同路徑）。
    {
      static const char kDeleted[] = " (deleted)";
      const size_t dl = sizeof(kDeleted) - 1;
      if ((size_t) len > dl && std::strcmp(executable + len - dl, kDeleted) == 0) {
        executable[len - dl] = '\0';
      }
    }

    // ASIO doesn't use O_CLOEXEC, so we have to close all fds ourselves
    int openmax = (int) sysconf(_SC_OPEN_MAX);
    for (int fd = STDERR_FILENO + 1; fd < openmax; fd++) {
      close(fd);
    }

    // 更新後指定的新版入口。執行不了才往下用原本的檔案
    if (g_restart_executable[0] != '\0') {
      execv(g_restart_executable, lifetime::get_argv());
      BOOST_LOG(warning) << "cannot execute the updated server ("sv << errno << "); starting the current file again"sv;
    }

    // Re-exec ourselves with the same arguments
    if (execv(executable, lifetime::get_argv()) < 0) {
      BOOST_LOG(fatal) << "execv() failed: "sv << errno;
      return;
    }
  }

  void restart() {
    // Gracefully clean up and restart ourselves instead of exiting
    atexit(restart_on_exit);
    lifetime::exit_sunshine(0, true);
  }

  int set_env(const std::string &name, const std::string &value) {
    return setenv(name.c_str(), value.c_str(), 1);
  }

  int unset_env(const std::string &name) {
    return unsetenv(name.c_str());
  }

  bool request_process_group_exit(std::uintptr_t native_handle) {
    if (kill(-((pid_t) native_handle), SIGTERM) == 0 || errno == ESRCH) {
      BOOST_LOG(debug) << "Successfully sent SIGTERM to process group: "sv << native_handle;
      return true;
    } else {
      BOOST_LOG(warning) << "Unable to send SIGTERM to process group ["sv << native_handle << "]: "sv << errno;
      return false;
    }
  }

  bool process_group_running(std::uintptr_t native_handle) {
    return waitpid(-((pid_t) native_handle), nullptr, WNOHANG) >= 0;
  }

  struct sockaddr_in to_sockaddr(boost::asio::ip::address_v4 address, uint16_t port) {
    struct sockaddr_in saddr_v4 = {};

    saddr_v4.sin_family = AF_INET;
    saddr_v4.sin_port = htons(port);

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v4.sin_addr, addr_bytes.data(), sizeof(saddr_v4.sin_addr));

    return saddr_v4;
  }

  struct sockaddr_in6 to_sockaddr(boost::asio::ip::address_v6 address, uint16_t port) {
    struct sockaddr_in6 saddr_v6 = {};

    saddr_v6.sin6_family = AF_INET6;
    saddr_v6.sin6_port = htons(port);
    saddr_v6.sin6_scope_id = address.scope_id();

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v6.sin6_addr, addr_bytes.data(), sizeof(saddr_v6.sin6_addr));

    return saddr_v6;
  }

  bool send_batch(batched_send_info_t &send_info) {
    return send_batch_until(send_info, send_deadline::k_forever) == send_wait_e::sent;
  }

  /**
   * @brief §VIDEO-SEND-DEADLINE：送出緩衝滿（EAGAIN）之後等到可寫或期限到。
   * @return 1＝再送一次、0＝期限已到、−1＝poll 失敗（已記 log）
   */
  static int wait_writable(int sockfd, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
      const auto w = send_deadline::wait_for(deadline, std::chrono::steady_clock::now(), -1);
      if (w.expired) {
        return 0;
      }
      struct pollfd pfd;
      pfd.fd = sockfd;
      pfd.events = POLLOUT;
      pfd.revents = 0;
      const int pr = poll(&pfd, 1, w.timeout_ms);
      if (pr >= 0) {
        return 1;  // 可寫、或這一段等完了：回頭再送一次（仍是 EAGAIN 時下一輪 wait_for 會判定期限到）
      }
      if (errno == EINTR) {
        continue;
      }
      BOOST_LOG(warning) << "poll() failed: "sv << errno;
      return -1;
    }
  }

  send_wait_e send_batch_until(batched_send_info_t &send_info, std::chrono::steady_clock::time_point deadline) {
    auto sockfd = (int) send_info.native_socket;
    // 有期限時逐次不等（MSG_DONTWAIT），由 wait_writable 控制等多久；沒有期限時照原本的旗標
    const int send_flags = deadline == send_deadline::k_forever ? 0 : MSG_DONTWAIT;
    struct msghdr msg = {};

    // Convert the target address into a sockaddr
    struct sockaddr_in taddr_v4 = {};
    struct sockaddr_in6 taddr_v6 = {};
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v6;
      msg.msg_namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v4;
      msg.msg_namelen = sizeof(taddr_v4);
    }

    union {
#ifdef IP_PKTINFO
      char buf[CMSG_SPACE(sizeof(uint16_t)) + std::max(CMSG_SPACE(sizeof(struct in_pktinfo)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO with struct in_pktinfo
      char buf[CMSG_SPACE(sizeof(uint16_t)) + std::max(CMSG_SPACE(sizeof(struct in_addr)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#endif
      struct cmsghdr alignment;
    } cmbuf = {};  // Must be zeroed for CMSG_NXTHDR()

    socklen_t cmbuflen = 0;

    msg.msg_control = cmbuf.buf;
    msg.msg_controllen = sizeof(cmbuf.buf);

    // The PKTINFO option will always be first, then we will conditionally
    // append the UDP_SEGMENT option next if applicable.
    auto pktinfo_cm = CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      struct in6_pktinfo pktInfo;

      struct sockaddr_in6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IPV6;
      pktinfo_cm->cmsg_type = IPV6_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
    } else {
#ifdef IP_PKTINFO
      struct in_pktinfo pktInfo;

      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_spec_dst = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO
      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      struct in_addr src_addr = saddr_v4.sin_addr;

      cmbuflen += CMSG_SPACE(sizeof(src_addr));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_SENDSRCADDR;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(src_addr));
      memcpy(CMSG_DATA(pktinfo_cm), &src_addr, sizeof(src_addr));
#endif
    }

    auto const max_iovs_per_msg = send_info.payload_buffers.size() + (send_info.headers ? 1 : 0);

#ifdef UDP_SEGMENT
    {
      // UDP GSO on Linux currently only supports sending 64K or 64 segments at a time
      size_t seg_index = 0;
      const size_t seg_max = 65536 / 1500;
      struct iovec iovs[(send_info.headers ? std::min(seg_max, send_info.block_count) : 1) * max_iovs_per_msg];
      auto msg_size = send_info.header_size + send_info.payload_size;
      while (seg_index < send_info.block_count) {
        int iovlen = 0;
        auto segs_in_batch = std::min(send_info.block_count - seg_index, seg_max);
        if (send_info.headers) {
          // Interleave iovs for headers and payloads
          for (auto i = 0; i < segs_in_batch; i++) {
            iovs[iovlen].iov_base = (void *) &send_info.headers[(send_info.block_offset + seg_index + i) * send_info.header_size];
            iovs[iovlen].iov_len = send_info.header_size;
            iovlen++;
            auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + seg_index + i) * send_info.payload_size);
            iovs[iovlen].iov_base = (void *) payload_desc.buffer;
            iovs[iovlen].iov_len = send_info.payload_size;
            iovlen++;
          }
        } else {
          // Translate buffer descriptors into iovs
          auto payload_offset = (send_info.block_offset + seg_index) * send_info.payload_size;
          auto payload_length = payload_offset + (segs_in_batch * send_info.payload_size);
          while (payload_offset < payload_length) {
            auto payload_desc = send_info.buffer_for_payload_offset(payload_offset);
            iovs[iovlen].iov_base = (void *) payload_desc.buffer;
            iovs[iovlen].iov_len = std::min(payload_desc.size, payload_length - payload_offset);
            payload_offset += iovs[iovlen].iov_len;
            iovlen++;
          }
        }

        msg.msg_iov = iovs;
        msg.msg_iovlen = iovlen;

        // We should not use GSO if the data is <= one full block size
        if (segs_in_batch > 1) {
          msg.msg_controllen = cmbuflen + CMSG_SPACE(sizeof(uint16_t));

          // Enable GSO to perform segmentation of our buffer for us
          auto cm = CMSG_NXTHDR(&msg, pktinfo_cm);
          cm->cmsg_level = SOL_UDP;
          cm->cmsg_type = UDP_SEGMENT;
          cm->cmsg_len = CMSG_LEN(sizeof(uint16_t));
          *((uint16_t *) CMSG_DATA(cm)) = msg_size;
        } else {
          msg.msg_controllen = cmbuflen;
        }

        // This will fail if GSO is not available, so we will fall back to non-GSO if
        // it's the first sendmsg() call. On subsequent calls, we will treat errors as
        // actual failures and return to the caller.
        auto bytes_sent = sendmsg(sockfd, &msg, send_flags);
        if (bytes_sent < 0) {
          // If there's no send buffer space, wait for some to be available
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const int wr = wait_writable(sockfd, deadline);
            if (wr == 0) {
              return send_wait_e::timed_out;  // §VIDEO-SEND-DEADLINE：剩下的不送（不退回 sendmmsg：那邊也一樣送不出去）
            }
            if (wr < 0) {
              break;
            }

            // Try to send again
            continue;
          }

          BOOST_LOG(verbose) << "sendmsg() failed: "sv << errno;
          break;
        }

        seg_index += bytes_sent / msg_size;
      }

      // If we sent something, return the status and don't fall back to the non-GSO path.
      if (seg_index != 0) {
        return seg_index >= send_info.block_count ? send_wait_e::sent : send_wait_e::failed;
      }
    }
#endif

    {
      // If GSO is not supported, use sendmmsg() instead.
      // [VIPLE-PERF] thread_local buffers retain capacity across batches —
      // send_batch is called once per ~64-packet batch at 30-100 Hz.
      static thread_local std::vector<struct mmsghdr> msgs;
      static thread_local std::vector<struct iovec> iovs;
      msgs.resize(send_info.block_count);
      iovs.resize(send_info.block_count * (send_info.headers ? 2 : 1));
      int iov_idx = 0;
      for (size_t i = 0; i < send_info.block_count; i++) {
        msgs[i].msg_len = 0;
        msgs[i].msg_hdr.msg_iov = &iovs[iov_idx];
        msgs[i].msg_hdr.msg_iovlen = send_info.headers ? 2 : 1;

        if (send_info.headers) {
          iovs[iov_idx].iov_base = (void *) &send_info.headers[(send_info.block_offset + i) * send_info.header_size];
          iovs[iov_idx].iov_len = send_info.header_size;
          iov_idx++;
        }
        auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + i) * send_info.payload_size);
        iovs[iov_idx].iov_base = (void *) payload_desc.buffer;
        iovs[iov_idx].iov_len = send_info.payload_size;
        iov_idx++;

        msgs[i].msg_hdr.msg_name = msg.msg_name;
        msgs[i].msg_hdr.msg_namelen = msg.msg_namelen;
        msgs[i].msg_hdr.msg_control = cmbuf.buf;
        msgs[i].msg_hdr.msg_controllen = cmbuflen;
        msgs[i].msg_hdr.msg_flags = 0;
      }

      // Call sendmmsg() until all messages are sent
      size_t blocks_sent = 0;
      while (blocks_sent < send_info.block_count) {
        int msgs_sent = sendmmsg(sockfd, &msgs[blocks_sent], send_info.block_count - blocks_sent, send_flags);
        if (msgs_sent < 0) {
          // If there's no send buffer space, wait for some to be available
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const int wr = wait_writable(sockfd, deadline);
            if (wr == 0) {
              return send_wait_e::timed_out;  // §VIDEO-SEND-DEADLINE
            }
            if (wr < 0) {
              return send_wait_e::failed;  // §REVIEW-1103：原本 break 後仍回 true，把沒送出的批次當成功
            }

            // Try to send again
            continue;
          }

          BOOST_LOG(warning) << "sendmmsg() failed: "sv << errno;
          return send_wait_e::failed;
        }

        blocks_sent += msgs_sent;
      }

      return send_wait_e::sent;
    }
  }

  // §PERF-1113-R2（A13）：送出失敗 log 的彙總狀態。每條送出執行緒各一份，不共用——
  // 影像與音訊的錯誤碼混在一起就看不出是哪一條在失敗
  static thread_local send_fail_log_t send_fail_log;

  static send_wait_e send_msg(send_info_t &send_info, std::chrono::steady_clock::time_point deadline);

  bool send(send_info_t &send_info) {
    return send_msg(send_info, send_deadline::k_forever) == send_wait_e::sent;
  }

  bool send_nowait(send_info_t &send_info) {
    return send_msg(send_info, send_deadline::k_no_wait) == send_wait_e::sent;  // §AUDIO-NOWAIT
  }

  send_wait_e send_until(send_info_t &send_info, std::chrono::steady_clock::time_point deadline) {
    return send_msg(send_info, deadline);  // §VIDEO-SEND-DEADLINE
  }

  /// @param deadline k_forever＝等到送得出去（原本的 send）；k_no_wait＝不等，緩衝滿照失敗記 log（send_nowait）；
  ///        其他＝等到可寫或期限到，逾時回 timed_out、不記 log（send_until）
  static send_wait_e send_msg(send_info_t &send_info, std::chrono::steady_clock::time_point deadline) {
    auto sockfd = (int) send_info.native_socket;
    const int send_flags = deadline == send_deadline::k_forever ? 0 : MSG_DONTWAIT;
    struct msghdr msg = {};

    // Convert the target address into a sockaddr
    struct sockaddr_in taddr_v4 = {};
    struct sockaddr_in6 taddr_v6 = {};
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v6;
      msg.msg_namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.msg_name = (struct sockaddr *) &taddr_v4;
      msg.msg_namelen = sizeof(taddr_v4);
    }

    union {
#ifdef IP_PKTINFO
      char buf[std::max(CMSG_SPACE(sizeof(struct in_pktinfo)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO with struct in_pktinfo
      char buf[std::max(CMSG_SPACE(sizeof(struct in_addr)), CMSG_SPACE(sizeof(struct in6_pktinfo)))];
#endif
      struct cmsghdr alignment;
    } cmbuf = {};

    socklen_t cmbuflen = 0;

    msg.msg_control = cmbuf.buf;
    msg.msg_controllen = sizeof(cmbuf.buf);

    auto pktinfo_cm = CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      struct in6_pktinfo pktInfo;

      struct sockaddr_in6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IPV6;
      pktinfo_cm->cmsg_type = IPV6_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
    } else {
#ifdef IP_PKTINFO
      struct in_pktinfo pktInfo;

      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_spec_dst = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += CMSG_SPACE(sizeof(pktInfo));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_PKTINFO;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(pktInfo));
      memcpy(CMSG_DATA(pktinfo_cm), &pktInfo, sizeof(pktInfo));
#elif defined(IP_SENDSRCADDR)
      // FreeBSD uses IP_SENDSRCADDR with struct in_addr instead of IP_PKTINFO
      struct sockaddr_in saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      struct in_addr src_addr = saddr_v4.sin_addr;

      cmbuflen += CMSG_SPACE(sizeof(src_addr));

      pktinfo_cm->cmsg_level = IPPROTO_IP;
      pktinfo_cm->cmsg_type = IP_SENDSRCADDR;
      pktinfo_cm->cmsg_len = CMSG_LEN(sizeof(src_addr));
      memcpy(CMSG_DATA(pktinfo_cm), &src_addr, sizeof(src_addr));
#endif
    }

    struct iovec iovs[2];
    int iovlen = 0;
    if (send_info.header) {
      iovs[iovlen].iov_base = (void *) send_info.header;
      iovs[iovlen].iov_len = send_info.header_size;
      iovlen++;
    }
    iovs[iovlen].iov_base = (void *) send_info.payload;
    iovs[iovlen].iov_len = send_info.payload_size;
    iovlen++;

    msg.msg_iov = iovs;
    msg.msg_iovlen = iovlen;

    msg.msg_controllen = cmbuflen;

    auto bytes_sent = sendmsg(sockfd, &msg, send_flags);

    // If there's no send buffer space, wait for some to be available（send_nowait：不等，照失敗處理）
    while (deadline != send_deadline::k_no_wait && bytes_sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int wr = wait_writable(sockfd, deadline);
      if (wr == 0) {
        return send_wait_e::timed_out;  // §VIDEO-SEND-DEADLINE：呼叫端自己記
      }
      if (wr < 0) {
        break;
      }

      // Try to send again
      bytes_sent = sendmsg(sockfd, &msg, send_flags);
    }

    if (bytes_sent < 0) {
      const int err = errno;  // 失敗後第一件事就存：下面取時間、動 thread_local 都可能改掉它
      // §PERF-1113-R2（A13）：路徑斷掉時每一包都會走到這裡，改成每個錯誤碼每秒最多一行
      std::uint32_t repeated = 0;
      switch (send_fail_log.on_fail(err, repeated)) {
        case send_fail_log_t::action_e::first:
          BOOST_LOG(warning) << "sendmsg() failed: "sv << err;
          break;
        case send_fail_log_t::action_e::repeated:
          BOOST_LOG(warning) << "sendmsg() failed: "sv << err << " (repeated "sv << repeated << " times since the last line)"sv;
          break;
        case send_fail_log_t::action_e::none:
          break;
      }
      return send_wait_e::failed;
    }

    if (std::uint32_t unlogged = 0; send_fail_log.on_ok(unlogged)) {
      BOOST_LOG(info) << "sendmsg() is working again on this thread ("sv << unlogged << " more failures since the last line)"sv;
    }

    return send_wait_e::sent;
  }

  // We can't track QoS state separately for each destination on this OS,
  // so we keep a ref count to only disable QoS options when all clients
  // are disconnected.
  static std::atomic<int> qos_ref_count = 0;

  class qos_t: public deinit_t {
  public:
    qos_t(int sockfd, std::vector<std::tuple<int, int, int>> options):
        sockfd(sockfd),
        options(std::move(options)) {
      qos_ref_count++;
    }

    virtual ~qos_t() {
      if (--qos_ref_count == 0) {
        for (const auto &tuple : options) {
          auto reset_val = std::get<2>(tuple);
          if (setsockopt(sockfd, std::get<0>(tuple), std::get<1>(tuple), &reset_val, sizeof(reset_val)) < 0) {
            BOOST_LOG(warning) << "Failed to reset option: "sv << errno;
          }
        }
      }
    }

  private:
    int sockfd;
    std::vector<std::tuple<int, int, int>> options;
  };

  /**
   * @brief Enables QoS on the given socket for traffic to the specified destination.
   * @param native_socket The native socket handle.
   * @param address The destination address for traffic sent on this socket.
   * @param port The destination port for traffic sent on this socket.
   * @param data_type The type of traffic sent on this socket.
   * @param dscp_tagging Specifies whether to enable DSCP tagging on outgoing traffic.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging) {
    int sockfd = (int) native_socket;
    std::vector<std::tuple<int, int, int>> reset_options;

    if (dscp_tagging) {
      int level;
      int option;

      // With dual-stack sockets, Linux uses IPV6_TCLASS for IPv6 traffic
      // and IP_TOS for IPv4 traffic.
      if (address.is_v6() && !address.to_v6().is_v4_mapped()) {
        level = SOL_IPV6;
        option = IPV6_TCLASS;
      } else {
        level = SOL_IP;
        option = IP_TOS;
      }

      // The specific DSCP values here are chosen to be consistent with Windows,
      // except that we use CS6 instead of CS7 for audio traffic.
      int dscp = 0;
      switch (data_type) {
        case qos_data_type_e::video:
          dscp = 40;
          break;
        case qos_data_type_e::audio:
          dscp = 48;
          break;
        default:
          BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
          break;
      }

      if (dscp) {
        // Shift to put the DSCP value in the correct position in the TOS field
        dscp <<= 2;

        if (setsockopt(sockfd, level, option, &dscp, sizeof(dscp)) == 0) {
          // Reset TOS to -1 when QoS is disabled
          reset_options.emplace_back(std::make_tuple(level, option, -1));
        } else {
          BOOST_LOG(error) << "Failed to set TOS/TCLASS: "sv << errno;
        }
      }
    }

    // We can use SO_PRIORITY to set outgoing traffic priority without DSCP tagging.
    //
    // NB: We set this after IP_TOS/IPV6_TCLASS since setting TOS value seems to
    // reset SO_PRIORITY back to 0.
    //
    // 6 is the highest priority that can be used without SYS_CAP_ADMIN.
#ifndef SO_PRIORITY
    // FreeBSD doesn't support SO_PRIORITY, so we skip this
    BOOST_LOG(debug) << "SO_PRIORITY not supported on this platform, skipping traffic priority setting";
#else
    int priority = data_type == qos_data_type_e::audio ? 6 : 5;
    if (setsockopt(sockfd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority)) == 0) {
      // Reset SO_PRIORITY to 0 when QoS is disabled
      reset_options.emplace_back(std::make_tuple(SOL_SOCKET, SO_PRIORITY, 0));
    } else {
      BOOST_LOG(error) << "Failed to set SO_PRIORITY: "sv << errno;
    }
#endif

    return std::make_unique<qos_t>(sockfd, reset_options);
  }

  std::string get_host_name() {
    try {
      return boost::asio::ip::host_name();
    } catch (boost::system::system_error &err) {
      BOOST_LOG(error) << "Failed to get hostname: "sv << err.what();
      return "Sunshine"s;
    }
  }

  namespace source {
    enum source_e : std::size_t {
#ifdef SUNSHINE_BUILD_CUDA
      NVFBC,  ///< NvFBC
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
      WAYLAND,  ///< Wayland
#endif
#ifdef SUNSHINE_BUILD_DRM
      KMS,  ///< KMS
#endif
#ifdef SUNSHINE_BUILD_X11
      X11,  ///< X11
#endif
#ifdef SUNSHINE_BUILD_PORTAL
      PORTAL,  ///< XDG PORTAL
#endif
      MAX_FLAGS  ///< The maximum number of flags
    };
  }  // namespace source

  using sources_t = std::bitset<source::MAX_FLAGS>;
  // §REVIEW-1203：連線時（encode／HTTP 執行緒）可能重新偵測擷取來源，讀寫都經過這把鎖；讀取端拿快照。
  static sources_t sources;
  static std::mutex sources_mtx;

  static sources_t sources_snapshot() {
    std::lock_guard lk {sources_mtx};
    return sources;
  }

#ifdef SUNSHINE_BUILD_DRM
  /**
   * @brief §DRM-BROKER：這個行程不會再用 KMS 擷取時結束小行程（不可逆）。
   *
   * sources 只會增加（detect_capture_sources() 只在全空時執行、結果以 |= 併入），所以「非空且沒有 KMS」之後不會再變。
   * 全空時（例如啟動時螢幕休眠，之後叫醒才偵測得到 KMS）留著。NvFBC 搭配 CUDA 時照上游 Sunshine c553565b 留著。
   */
  static void stop_unused_drm_broker(const sources_t &src, [[maybe_unused]] bool cuda) {
    bool nvfbc_with_cuda = false;
  #ifdef SUNSHINE_BUILD_CUDA
    nvfbc_with_cuda = src[source::NVFBC] && cuda;
  #endif
    if (!drm_broker::still_needed(src.any(), src[source::KMS], nvfbc_with_cuda)) {
      drm_broker::shutdown("no KMS capture source");
    }
  }
#endif

  // §VIPLE-WAKE：定義在 init() 之後
  static bool detect_capture_sources();
  static sources_t ensure_capture_sources(std::string_view why);

#ifdef SUNSHINE_BUILD_CUDA
  std::vector<std::string> nvfbc_display_names();
  std::shared_ptr<display_t> nvfbc_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_nvfbc() {
    return !nvfbc_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_WAYLAND
  std::vector<std::string> wl_display_names();
  std::shared_ptr<display_t> wl_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_wl() {
    return window_system == window_system_e::WAYLAND && !wl_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_DRM
  std::vector<std::string> kms_display_names(mem_type_e hwdevice_type);
  std::shared_ptr<display_t> kms_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_kms() {
    return drm_broker::available() && !kms_display_names(mem_type_e::unknown).empty();
  }
#endif

#ifdef SUNSHINE_BUILD_X11
  std::vector<std::string> x11_display_names();
  std::shared_ptr<display_t> x11_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);

  bool verify_x11() {
    return window_system == window_system_e::X11 && !x11_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_PORTAL
  std::vector<std::string> portal_display_names();
  std::shared_ptr<display_t> portal_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config);
  bool portal_has_saved_permission();

  bool verify_portal() {
    return !portal_display_names().empty();
  }
#endif

#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
  std::shared_ptr<display_t> kwin_virtual_display(mem_type_e hwdevice_type, const video::config_t &config, bool allow_create);
  std::optional<bool> pipewire_cuda_dmabuf();
#endif

  std::vector<std::string> display_names(mem_type_e hwdevice_type) {
    const auto src = ensure_capture_sources("enumerate");
#ifdef SUNSHINE_BUILD_CUDA
    // display using NvFBC only supports mem_type_e::cuda
    if (src[source::NVFBC] && hwdevice_type == mem_type_e::cuda) {
      return nvfbc_display_names();
    }
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
    if (src[source::WAYLAND]) {
      return wl_display_names();
    }
#endif
#ifdef SUNSHINE_BUILD_DRM
    if (src[source::KMS]) {
      // §DRM-BROKER：小行程不在了就列不出來，也不必叫醒螢幕；呼叫端沿用上一次的清單，display() 會改用別的來源或結束這一場
      auto names = drm_broker::available() ? kms_display_names(hwdevice_type) : std::vector<std::string> {};
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
      // §LINUX-VDISP：虛擬螢幕存在時實體螢幕是我們關掉的，不要當成休眠去叫醒；擷取走虛擬螢幕，名稱只是佔位
      if (names.empty() && kwin_vdisplay::active()) {
        return {kwin_vdisplay::logic::virtual_output_name()};
      }
#endif
      // 重新問一次：可能就是在剛才列舉的途中不見的，那就不必花時間叫醒螢幕
      if (names.empty() && drm_broker::available()) {
        // §VIPLE-WAKE：串流中途螢幕被電源管理關掉時，擷取重建會走到這裡。
        // §REVIEW-1203 #25：「醒了沒」不依裝置類型過濾（混合 GPU 時螢幕可能接在另一張卡上）；醒了之後再依類型重列。
        if (display_wake::wake_and_wait("enumerate", []() {
              return !kms_display_names(mem_type_e::unknown).empty();
            })) {
          names = kms_display_names(hwdevice_type);
        }
      }
      return names;
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    if (src[source::X11]) {
      return x11_display_names();
    }
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if (src[source::PORTAL]) {
      return portal_display_names();
    }
#endif
    return {};
  }

  std::string probe_identity::report(const result_t &r) {
    if (r.id.empty()) {
      BOOST_LOG(info) << "[VIPLE-PROBE-CACHE-2D] linux adapter identity unavailable ("sv << r.why
                      << "); this probe result will not be cached"sv;
    } else {
      BOOST_LOG(debug) << "[VIPLE-PROBE-CACHE-2D] linux adapter identity: "sv << r.id;
    }
    return r.id;
  }

  /**
   * @brief Returns if GPUs/drivers have changed since the last call to this function.
   * @return `true` if a change has occurred or if it is unknown whether a change occurred.
   */
  bool needs_encoder_reenumeration() {
    // We don't track GPU state, so we will always reenumerate. Fortunately, it is fast on Linux.
    return true;
  }

#if !defined(__FreeBSD__)
  bool stream_capture_allows_cuda_yuv444() {
  #ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    if (kwin_vdisplay::may_use_for_stream()) {
      // 問不到（Wayland 連不上）時虛擬螢幕也建不起來，串流會退回探測驗過的那個來源
      return pipewire_cuda_dmabuf().value_or(true);
    }
  #endif
    return true;
  }

  bool stream_capture_is_nvfbc(mem_type_e hwdevice_type) {
  #ifdef SUNSHINE_BUILD_CUDA
    if (hwdevice_type != mem_type_e::cuda || !sources_snapshot()[source::NVFBC]) {
      return false;
    }
    #ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    return !kwin_vdisplay::may_use_for_stream();  // 虛擬螢幕排在 NvFBC 前面
    #else
    return true;
    #endif
  #else
    (void) hwdevice_type;
    return false;
  #endif
  }

  /**
   * @brief §CLIENT-CURSOR（Linux／KMS）：協商當下能不能確定這場會用 KMS 擷取（與 display() 同一套優先序，只回「確定」）。
   * @details display() 的順序是 KWin 虛擬螢幕（若可用）→ NvFBC（限 CUDA）→ Wayland → KMS → X11 → portal，
   *          sources_snapshot() 是 detect_capture_sources() 在啟動時探測到的來源（自動挑選時依序只留第一個成立的）。
   *          - 明確指定 capture=kms：設定本身就是決定，之後的實際擷取也只試 KMS（小行程死亡才退回別的來源，
   *            那時快照不會再更新，取樣回 unknown，觀看端保持相對模式，不會誤抑制）。
   *          - 自動（沒設或 kwin_virtual）：KMS 已被探測到、且排在它前面的 NvFBC／Wayland 都沒被探測到、
   *            KWin 虛擬螢幕這場（串流時）也不會用，才算確定。X11／portal 排在 KMS 之後，不影響。
   *          協商時（nvhttp 解析參數）編碼器還沒探測，NvFBC 存在與否會影響 CUDA 那場的選擇，所以一律保守當不確定。
   */
  bool stream_capture_is_kms() {
  #ifdef SUNSHINE_BUILD_DRM
    #ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    if (kwin_vdisplay::may_use_for_stream()) {
      return false;  // 虛擬螢幕排在所有實體來源前面
    }
    #endif
    if (config::video.capture == "kms") {
      return true;
    }
    const auto src = sources_snapshot();
    bool kms = src[source::KMS];
  #ifdef SUNSHINE_BUILD_WAYLAND
    const bool wayland_ahead = src[source::WAYLAND];
  #else
    const bool wayland_ahead = false;
  #endif
  #ifdef SUNSHINE_BUILD_CUDA
    const bool nvfbc_ahead = src[source::NVFBC];
  #else
    const bool nvfbc_ahead = false;
  #endif
    return kms && !wayland_ahead && !nvfbc_ahead;
  #else
    return false;
  #endif
  }

  /**
   * @brief §CLIENT-CURSOR（Linux）：協商當下這場有沒有可能拿到游標資料。
   * @details 確定用 KMS（stream_capture_is_kms）就成立；KWin 虛擬螢幕排在所有實體來源前面，
   *          may_use_for_stream()（設定允許、KWin 支援 zkde_screencast）成立時這場會先試虛擬螢幕，
   *          建不起來退到別的來源時沒有快照、樣本 unknown，觀看端維持影像裡的游標，不會誤抑制。
   */
  bool stream_capture_can_supply_client_cursor() {
    if (stream_capture_is_kms()) {
      return true;
    }
  #ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    return kwin_vdisplay::may_use_for_stream();
  #else
    return false;
  #endif
  }
#endif

#ifdef SUNSHINE_BUILD_DRM
  /**
   * @brief §DRM-BROKER：沒有畫面可以擷取、也不會再有時給場次用的 display，一開始擷取就回 capture_e::interrupted 結束這一場。
   *
   * display() 回空的話，擷取執行緒會一直重試：場次還在、畫面停在最後一張。
   */
  class ended_display_t: public display_t {
  public:
    explicit ended_display_t(const video::config_t &config) {
      // 編碼執行緒可能搶先一步讀到它
      env_width = env_logical_width = width = logical_width = config.width;
      env_height = env_logical_height = height = logical_height = config.height;
    }

    capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, bool *) override {
      return capture_e::interrupted;
    }

    std::shared_ptr<img_t> alloc_img() override {
      return nullptr;
    }

    int dummy_img(img_t *) override {
      return -1;
    }
  };

  /// §DRM-BROKER：挑到的來源是 KMS，但小行程不在了：改用偵測時一起找到的別的來源，沒有就結束這一場（探測時回空）
  static std::shared_ptr<display_t> display_without_kms([[maybe_unused]] const sources_t &src, [[maybe_unused]] mem_type_e hwdevice_type, [[maybe_unused]] const std::string &display_name, const video::config_t &config) {
  #ifdef SUNSHINE_BUILD_X11
    if (src[source::X11]) {
      if (auto disp = x11_display(hwdevice_type, display_name, config)) {
        BOOST_LOG(warning) << "[VIPLE-CAP] KMS capture is unavailable; screencasting with X11 instead"sv;
        return disp;
      }
    }
  #endif
  #ifdef SUNSHINE_BUILD_PORTAL
    // 沒有存下來的授權時不試：等人回答的期間畫面一樣停在最後一張，client 斷線也停不下來
    if (src[source::PORTAL] && portal_has_saved_permission()) {
      if (auto disp = portal_display(hwdevice_type, display_name, config)) {
        BOOST_LOG(warning) << "[VIPLE-CAP] KMS capture is unavailable; screencasting with XDG portal instead"sv;
        return disp;
      }
    }
  #endif
    if (!config.streamCapture) {
      return nullptr;
    }
    BOOST_LOG(error) << "[VIPLE-CAP] KMS capture is unavailable and there is no other capture source; ending the stream"sv;
    return std::make_shared<ended_display_t>(config);
  }
#endif

  std::shared_ptr<display_t> display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
#if !defined(__FreeBSD__)
    // captureSource=1 且不是預錄片段：VXR1 + NvencCuda。片段播放這輪沒有。
    // 沒宣告 PCVR 的 server 不會收到 captureSource=1；這裡仍擋一次，避免選項關著還去建擷取。
    if (config.captureSource == 1 && !config.vrClip) {
      if (!config::vr.linux_capture) {
        BOOST_LOG(error) << "[VIPLE-VR-LINUX] captureSource=1 refused: vr_linux_capture disabled"sv;
        return nullptr;
      }
      return linux_vr::make_display(hwdevice_type, display_name, config);
    }
#endif
    if (config.captureSource != 0) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] captureSource="sv << config.captureSource << " is not supported on this platform"sv;
      return nullptr;
    }
    // §FLAT-MV-GPU-ALIGN：行程共用的 DRM 節點記錄（只給還沒有場次時的第一次選卡用，場次看編碼裝置自己的欄位）
    // 先清掉上一次（探測、上一場、另一種擷取來源）留下的，之後由這一次實際建起來的擷取與編碼裝置寫入。
    // 放在 VR 的分支之後：VR 場次不用這些提示，也不該清掉平面場次剛寫好的。
    flat_mv_hint::reset_for_new_display();
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    {
      // §LINUX-VDISP：KDE Plasma（KWin Wayland）上平面串流擷取虛擬螢幕；任何一步失敗都退回下面原本的來源。
      // 編碼器探測不建立（只接上已存在的），除非除了 portal 之外沒有其他來源（portal 會跳權限對話框）。
      auto other = sources_snapshot();
  #ifdef SUNSHINE_BUILD_PORTAL
      other[source::PORTAL] = false;
  #endif
      const auto use = kwin_vdisplay::decide(config.streamCapture, other.none());
      if (use != kwin_vdisplay::use_e::none) {
        if (auto disp = kwin_virtual_display(hwdevice_type, config, use == kwin_vdisplay::use_e::create)) {
          BOOST_LOG(info) << "Screencasting with KWin virtual display"sv;
          return disp;
        }
        if (use == kwin_vdisplay::use_e::create) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual display unavailable; falling back to the regular capture"sv;
        }
      }
    }
#endif
    const auto src = ensure_capture_sources("capture");
#ifdef SUNSHINE_BUILD_DRM
    // 偵測完（detect_capture_sources）就判斷過一次；那時還不知道 NvFBC 會不會搭配 CUDA，這裡才知道
    stop_unused_drm_broker(src, hwdevice_type == mem_type_e::cuda);
#endif
#ifdef SUNSHINE_BUILD_CUDA
    if (src[source::NVFBC] && hwdevice_type == mem_type_e::cuda) {
      BOOST_LOG(info) << "Screencasting with NvFBC"sv;
      return nvfbc_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
    if (src[source::WAYLAND]) {
      BOOST_LOG(info) << "Screencasting with Wayland's protocol"sv;
      return wl_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_DRM
    if (src[source::KMS]) {
      std::shared_ptr<display_t> disp;
      if (drm_broker::available()) {
        BOOST_LOG(info) << "Screencasting with KMS"sv;
        disp = kms_display(hwdevice_type, display_name, config);
      }
      if (disp) {
        return disp;
      }
      if (!drm_broker::available()) {
        return display_without_kms(src, hwdevice_type, display_name, config);
      }
      // §VIPLE-WAKE：螢幕休眠（沒有點亮的 CRTC）→ 叫醒後重列、重試。
      // 已經有點亮的螢幕時 wake_and_wait 一開始的 ready() 就成立，不會送喚醒。
      // §REVIEW-1203 #25：「醒了沒」不依裝置類型過濾；醒了之後再依類型重列。
      if (!display_wake::wake_and_wait("capture", []() {
            return !kms_display_names(mem_type_e::unknown).empty();
          })) {
        return nullptr;
      }
      const auto names = kms_display_names(hwdevice_type);
      if (names.empty()) {
        return nullptr;
      }
      disp = kms_display(hwdevice_type, display_name, config);
      if (!disp && std::find(names.begin(), names.end(), display_name) == names.end()) {
        // output_name 是 KMS 平面順序。實體關掉的螢幕不在清單裡時，原本的索引可能已經不存在；
        // 改擷取目前第一台點亮的螢幕，總比整場開不起來好。
        BOOST_LOG(warning) << "[VIPLE-WAKE] KMS monitor ["sv << display_name << "] not found after wake ("sv << names.size()
                           << " lit); capturing monitor ["sv << names.front() << "] instead"sv;
        disp = kms_display(hwdevice_type, names.front(), config);
      }
      return disp;
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    if (src[source::X11]) {
      BOOST_LOG(info) << "Screencasting with X11"sv;
      return x11_display(hwdevice_type, display_name, config);
    }
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if (src[source::PORTAL]) {
      BOOST_LOG(info) << "Screencasting with XDG portal"sv;
      return portal_display(hwdevice_type, display_name, config);
    }
#endif

    return nullptr;
  }

  std::unique_ptr<deinit_t> init() {
    // enable low latency mode for AMD
    // https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/30039
    set_env("AMD_DEBUG", "lowlatencyenc");

    // enable Vulkan video extensions for AMD RADV
    set_env("RADV_PERFTEST", "video_encode");

    // These are allowed to fail.
    gbm::init();

    window_system = window_system_e::NONE;
#ifdef SUNSHINE_BUILD_WAYLAND
    if (std::getenv("WAYLAND_DISPLAY")) {
      window_system = window_system_e::WAYLAND;
    }
#endif
#if defined(SUNSHINE_BUILD_X11) || defined(SUNSHINE_BUILD_CUDA)
    if (std::getenv("DISPLAY") && window_system != window_system_e::WAYLAND) {
      if (std::getenv("WAYLAND_DISPLAY")) {
        BOOST_LOG(warning) << "Wayland detected, yet sunshine will use X11 for screencasting, screencasting will only work on XWayland applications"sv;
      }

      window_system = window_system_e::X11;
    }
#endif

#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    // §LINUX-VDISP：上次 server 被 kill／當掉時實體螢幕可能還關著（看門狗或 KWin 通常已恢復）；
    // 要在偵測擷取來源之前恢復，否則 KMS 會以為沒有螢幕
    if (window_system == window_system_e::WAYLAND) {
      kwin_vdisplay::startup_recover();
    }
#endif

#if defined(__linux__)
    // §HOTSPOT-LINUX：上次被 kill／當掉時留下的熱點暫時連線設定刪掉（NetworkManager 不在就跳過）
    linux_hotspot::startup_recover();
#endif

    detect_capture_sources();

    // §VIPLE-WAKE：螢幕休眠時 KMS 沒有任何點亮的 CRTC，列舉是空的。先叫醒再列一次。
    // §REVIEW-1203：啟動時這次喚醒要保留。main() 接著跑的 video::probe_encoders() 也要擷取得到螢幕，
    // 探測失敗時 /serverinfo 的 ServerCodecModeSupport 只剩 H.264（HEVC／AV1 模式沒有設），要等 /launch 重新探測；
    // 而且就算這裡不叫，probe_encoders() 經過 display_names()／display() 的 ensure_capture_sources() 一樣會叫。
    if (sources_snapshot().none()) {
      display_wake::wake_and_wait("startup", []() {
        return detect_capture_sources();
      });
    }

    if (sources_snapshot().none()) {
      BOOST_LOG(error) << "Unable to initialize capture method"sv;
      // 不再當成永久失敗：EGL、VR 編排器照常初始化，client 連線時 display()／display_names() 會再叫醒、再探測。
      BOOST_LOG(warning) << "[VIPLE-WAKE] no capture source at startup; will wake displays and probe again when a client connects"sv;
    }

    if (!gladLoaderLoadEGL(NULL)) {
      BOOST_LOG(error) << "Failed to load EGL library symbols"sv;
      return nullptr;
    }

    // vr_linux_capture 預設開（依環境自動）：這台真的能做 PCVR（NVIDIA、PTX）才啟動編排器，沒有的 Linux server 不進 VR 路徑。
    if (::vr::platform_supported() && config::vr.pcvr == config::vr_t::pcvr_e::enabled && config::vr.linux_capture &&
        ::vr::platform::pcvr_available(nullptr)) {
      ::vr::orchestrator::init();
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] orchestrator init"sv;

      // 編排器有自己的執行緒：行程結束時還沒 join，整個 server 會以 SIGABRT 結束
      struct vr_deinit_t: public deinit_t {
        ~vr_deinit_t() override {
          ::vr::orchestrator::shutdown();
#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
          kwin_vdisplay::shutdown();  // §LINUX-VDISP：正常停止時收掉虛擬螢幕、恢復實體螢幕
#endif
        }
      };

      return std::make_unique<vr_deinit_t>();
    }

#ifdef SUNSHINE_BUILD_KWIN_VDISPLAY
    struct vdisp_deinit_t: public deinit_t {
      ~vdisp_deinit_t() override {
        kwin_vdisplay::shutdown();  // §LINUX-VDISP：正常停止時收掉虛擬螢幕、恢復實體螢幕
      }
    };

    return std::make_unique<vdisp_deinit_t>();
#else
    return std::make_unique<deinit_t>();
#endif
  }

  /// §VIPLE-WAKE：啟動時沒有任何擷取來源（例如螢幕休眠中），連線時再叫醒一次並重新挑來源。回傳之後的來源快照。
  static sources_t ensure_capture_sources(std::string_view why) {
#ifdef SUNSHINE_BUILD_DRM
    // §DRM-BROKER：指定用 KMS 而它不能用了，叫醒螢幕也不會有來源
    if (config::video.capture == "kms" && !drm_broker::available()) {
      return sources_snapshot();
    }
#endif
    if (sources_snapshot().none()) {
      display_wake::wake_and_wait(why, []() {
        return sources_snapshot().any() || detect_capture_sources();
      });
    }
    return sources_snapshot();
  }

  /// 依 config::video.capture 挑擷取來源（原本寫在 init() 裡）。只在 sources 全空時呼叫。
  /// §REVIEW-1203：探測（verify_*）在鎖外做，在本地的副本上決定，最後在鎖內併回去。
  /// §LINUX-VDISP：capture = kwin_virtual 時虛擬螢幕不在這個清單裡（display() 另外處理），這裡照「沒設」挑退回用的來源。
  static bool detect_capture_sources() {
    const bool auto_pick = config::video.capture.empty() || config::video.capture == "kwin_virtual";
    sources_t found = sources_snapshot();
#ifdef SUNSHINE_BUILD_CUDA
    if (((auto_pick && found.none()) || config::video.capture == "nvfbc") && verify_nvfbc()) {
      found[source::NVFBC] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_WAYLAND
    if (((auto_pick && found.none()) || config::video.capture == "wlr") && verify_wl()) {
      found[source::WAYLAND] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_DRM
    if (((auto_pick && found.none()) || config::video.capture == "kms") && verify_kms()) {
      found[source::KMS] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_X11
    // We enumerate this capture backend regardless of other suitable sources,
    // since it may be needed as a NvFBC fallback for software encoding on X11.
    if ((auto_pick || config::video.capture == "x11") && verify_x11()) {
      found[source::X11] = true;
    }
#endif
#ifdef SUNSHINE_BUILD_PORTAL
    if ((auto_pick || config::video.capture == "portal") && verify_portal()) {
      found[source::PORTAL] = true;
    }
#endif
    {
      std::lock_guard lk {sources_mtx};
      sources |= found;
      found = sources;
    }
#ifdef SUNSHINE_BUILD_DRM
    // VR 與 KWin 虛擬螢幕在 display() 裡提早返回，所以在這裡就決定，不等到第一次擷取
    stop_unused_drm_broker(found, true);
#endif
    return found.any();
  }

  class linux_high_precision_timer: public high_precision_timer {
  public:
    void sleep_for(const std::chrono::nanoseconds &duration) override {
      std::this_thread::sleep_for(duration);
    }

    operator bool() override {
      return true;
    }
  };

  void short_sleep(std::chrono::milliseconds duration) {
    std::this_thread::sleep_for(duration);
  }

  std::unique_ptr<high_precision_timer> create_high_precision_timer() {
    return std::make_unique<linux_high_precision_timer>();
  }

  int64_t vr_clock_ticks() {
    // VipleStream 2.0 §VR（M1b S1-01）：非 Windows 的 VR 時鐘是 CLOCK_MONOTONIC，單位 ns。
    // Linux PCVR 不在 2.0 範圍（不變式 10），這裡只是讓平台無關的 VR 程式碼能編譯、連結。
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
      return 0;
    }
    return (int64_t) ts.tv_sec * 1'000'000'000 + (int64_t) ts.tv_nsec;
  }

  int64_t vr_clock_frequency() {
    return 1'000'000'000;
  }

#if !defined(__linux__)
  // §HOTSPOT-LINUX（2026-12-07）：Linux 的實作在 vr_linux_hotspot.cpp（NetworkManager D-Bus）。FreeBSD 仍是空的。
  void vr_hotspot_connect(uint8_t version, uint8_t auth_type, uint8_t band, uint8_t channel, std::string ssid, std::string key, std::uint32_t req_gen) {
    (void) version;
    (void) auth_type;
    (void) band;
    (void) channel;
    (void) ssid;
    (void) req_gen;
    explicit_bzero(key.data(), key.size());
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] not supported"sv;
  }

  void vr_hotspot_keepalive() {}
#endif
}  // namespace platf
