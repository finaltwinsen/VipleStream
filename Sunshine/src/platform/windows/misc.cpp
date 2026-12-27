/**
 * @file src/platform/windows/misc.cpp
 * @brief Miscellaneous definitions for Windows.
 */
// standard includes
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <exception>
#include <filesystem>
#include <future>
#include <iomanip>
#include <iterator>
#include <chrono>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <set>
#include <sstream>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/process/v1.hpp>
#include <boost/program_options/parsers.hpp>

// prevent clang format from "optimizing" the header include order
// clang-format off
#include <avrt.h>
#include <dwmapi.h>
#include <iphlpapi.h>
#include <iterator>
#include <timeapi.h>
#include <UserEnv.h>
#include <WinSock2.h>
#include <Windows.h>
#include <WinUser.h>
#include <wlanapi.h>
#include <WS2tcpip.h>
#include <WtsApi32.h>
#include <sddl.h>
#include <setupapi.h>
// clang-format on

// Boost overrides NTDDI_VERSION, so we re-override it here
#undef NTDDI_VERSION
#define NTDDI_VERSION NTDDI_WIN10
#include <Shlwapi.h>

// local includes
#include "misc.h"
#include "nvprefs/nvprefs_interface.h"
#include "src/config.h"
#include "src/entry_handler.h"
#include "src/globals.h"
#include "src/loggable_command.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/windows/vr_hotspot_rival_logic.h"  // §VR-HOTSPOT-OTHER-SSID：不同名稱退讓的純邏輯
#include "src/send_deadline.h"
#include "src/thread_scratch.h"
#include "src/utf_utils.h"
#include "src/utility.h"
#include "stream_menu.h"
#include "utf_utils.h"

// UDP_SEND_MSG_SIZE was added in the Windows 10 20H1 SDK
#ifndef UDP_SEND_MSG_SIZE
  #define UDP_SEND_MSG_SIZE 2
#endif

// PROC_THREAD_ATTRIBUTE_JOB_LIST is currently missing from MinGW headers
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
  #define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif

#include <qos2.h>

#ifndef WLAN_API_MAKE_VERSION
  #define WLAN_API_MAKE_VERSION(_major, _minor) (((DWORD) (_minor)) << 16 | (_major))
#endif

#include <winternl.h>
extern "C" {
  NTSTATUS NTAPI NtSetTimerResolution(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
}

namespace {

  std::atomic<bool> used_nt_set_timer_resolution = false;

  // §REVIEW-1215 R013：Mouse Keys 的原始狀態與啟用旗標由 video 執行緒週期呼叫與 start/stop 共用，必須序列化
  std::mutex mouse_keys_mtx;

  bool nt_set_timer_resolution_max() {
    ULONG maximum;
    ULONG minimum;
    if (ULONG current; !NT_SUCCESS(NtQueryTimerResolution(&minimum, &maximum, &current)) ||
                       !NT_SUCCESS(NtSetTimerResolution(maximum, TRUE, &current))) {
      return false;
    }
    return true;
  }

  bool nt_set_timer_resolution_min() {
    ULONG maximum;
    ULONG minimum;
    if (ULONG current; !NT_SUCCESS(NtQueryTimerResolution(&minimum, &maximum, &current)) ||
                       !NT_SUCCESS(NtSetTimerResolution(minimum, TRUE, &current))) {
      return false;
    }
    return true;
  }

}  // namespace

namespace bp = boost::process::v1;

using namespace std::literals;

namespace platf {
  using adapteraddrs_t = util::c_ptr<IP_ADAPTER_ADDRESSES>;

  bool enabled_mouse_keys = false;
  MOUSEKEYS previous_mouse_keys_state;

  HANDLE qos_handle = nullptr;

  decltype(QOSCreateHandle) *fn_QOSCreateHandle = nullptr;
  decltype(QOSAddSocketToFlow) *fn_QOSAddSocketToFlow = nullptr;
  decltype(QOSRemoveSocketFromFlow) *fn_QOSRemoveSocketFromFlow = nullptr;

  HANDLE wlan_handle = nullptr;

  decltype(WlanOpenHandle) *fn_WlanOpenHandle = nullptr;
  decltype(WlanCloseHandle) *fn_WlanCloseHandle = nullptr;
  decltype(WlanFreeMemory) *fn_WlanFreeMemory = nullptr;
  decltype(WlanEnumInterfaces) *fn_WlanEnumInterfaces = nullptr;
  decltype(WlanSetInterface) *fn_WlanSetInterface = nullptr;
  decltype(WlanQueryInterface) *fn_WlanQueryInterface = nullptr;
  decltype(WlanGetAvailableNetworkList) *fn_WlanGetAvailableNetworkList = nullptr;
  decltype(WlanGetProfile) *fn_WlanGetProfile = nullptr;  // §REVIEW-1215 R013：覆寫前確認既有設定檔不是別人的
  decltype(WlanSetProfile) *fn_WlanSetProfile = nullptr;
  decltype(WlanConnect) *fn_WlanConnect = nullptr;
  decltype(WlanRegisterNotification) *fn_WlanRegisterNotification = nullptr;  // §VR-HOTSPOT-YIELD（沒有也能跑）
  decltype(WlanDeleteProfile) *fn_WlanDeleteProfile = nullptr;  // §VR-HOTSPOT-PROFILE（沒有也能跑）

  std::filesystem::path appdata() {
    WCHAR sunshine_path[MAX_PATH];
    GetModuleFileNameW(nullptr, sunshine_path, _countof(sunshine_path));
    return std::filesystem::path {sunshine_path}.remove_filename() / L"config"sv;
  }

  std::string from_sockaddr(const sockaddr *const socket_address) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = socket_address->sa_family;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) socket_address)->sin6_addr, data, INET6_ADDRSTRLEN);
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) socket_address)->sin_addr, data, INET_ADDRSTRLEN);
    }

    return std::string {data};
  }

  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const ip_addr) {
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

  adapteraddrs_t get_adapteraddrs() {
    // §PERF-1113-R2（A2）：先給 16 KB，一般一次就成功（原本每次都先用 0 大小問一遍，等於列舉兩次）；
    // 沒有呼叫端用的 anycast／multicast／DNS 伺服器清單不收。family 要維持 AF_UNSPEC（查 MAC 要比對 IPv6 位址），
    // 也不可以加 GAA_FLAG_SKIP_FRIENDLY_NAME（廣告清單要介面名稱）。
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024;
    adapteraddrs_t info {nullptr};
    info.reset((PIP_ADAPTER_ADDRESSES) calloc(1, size));

    // §REVIEW-1111：配置失敗時原本會一直繞（緩衝區是空的，API 一直回「太小」）；最後一次呼叫不是成功時
    // 交出去的是沒有填過的緩衝區，呼叫端沿著 Next 走會讀到垃圾指標。
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; info && tries < 8; ++tries) {
      rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, info.get(), &size);
      if (rc != ERROR_BUFFER_OVERFLOW) {
        break;
      }
      // 不夠大：size 已經被改成需要的大小
      info.reset((PIP_ADAPTER_ADDRESSES) calloc(1, size));
    }
    if (rc != ERROR_SUCCESS) {
      info.reset();
    }

    return info;
  }

  // 從原始列舉（沒過濾：全部網卡、含 IPv6 與虛擬網卡）找 address 所在網卡的 MAC；找不到回空字串
  static std::string mac_from_adapters(const IP_ADAPTER_ADDRESSES *info, const std::string_view &address) {
    for (auto adapter_pos = info; adapter_pos != nullptr; adapter_pos = adapter_pos->Next) {
      for (auto addr_pos = adapter_pos->FirstUnicastAddress; addr_pos != nullptr; addr_pos = addr_pos->Next) {
        if (adapter_pos->PhysicalAddressLength != 0 && address == from_sockaddr(addr_pos->Address.lpSockaddr)) {
          std::stringstream mac_addr;
          mac_addr << std::hex;
          for (int i = 0; i < adapter_pos->PhysicalAddressLength; i++) {
            if (i > 0) {
              mac_addr << ':';
            }
            mac_addr << std::setw(2) << std::setfill('0') << (int) adapter_pos->PhysicalAddress[i];
          }
          return mac_addr.str();
        }
      }
    }
    return {};
  }

  // 查不到 MAC 時回佔位值；警告每個位址只印一次（§PERF-1113-R2 A2）
  static std::string mac_or_placeholder(std::string mac, const std::string_view &address) {
    if (!mac.empty()) {
      return mac;
    }
    if (mac_miss_first_time(address)) {
      BOOST_LOG(warning) << "Unable to find MAC address for "sv << address << " (logged once per address)"sv;
    }
    return "00:00:00:00:00:00"s;
  }

  namespace {
    /**
     * §PERF-R3-NETIF（2026-11-26）：/serverinfo 每個請求都要列舉一次網卡（GetAdaptersAddresses 約 15 ms），HTTPS 伺服器只有一條
     * 處理執行緒，client 輪詢時整條排隊。改成快取一份列舉結果：網卡或位址有變（Windows 的變更通知）就作廢，另外最多用 30 秒
     * （萬一漏收通知也會自己更新）。快取刻意配置在 heap、永不釋放：通知回呼是系統執行緒叫的，可能在行程結束、靜態物件解構之後才來。
     */
    struct adapter_cache_t {
      std::mutex m;
      std::shared_ptr<const IP_ADAPTER_ADDRESSES> snap;
      std::chrono::steady_clock::time_point at {};
      uint64_t snap_gen = ~0ull;
      std::atomic<uint64_t> gen {0};
      bool registered = false;
      HANDLE h_if = nullptr;
      HANDLE h_uaddr = nullptr;
    };

    adapter_cache_t &adapter_cache() {
      static adapter_cache_t *c = new adapter_cache_t;
      return *c;
    }

    VOID NETIOAPI_API_ on_netif_change(PVOID, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
      adapter_cache().gen.fetch_add(1, std::memory_order_relaxed);
    }

    VOID NETIOAPI_API_ on_addr_change(PVOID, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE) {
      adapter_cache().gen.fetch_add(1, std::memory_order_relaxed);
    }

    std::shared_ptr<const IP_ADAPTER_ADDRESSES> cached_adapteraddrs() {
      auto &c = adapter_cache();
      std::lock_guard lk(c.m);
      if (!c.registered) {
        c.registered = true;
        // 註冊失敗就只靠 30 秒上限（行為等於舊版每 30 秒列舉一次以上）
        if (NotifyIpInterfaceChange(AF_UNSPEC, on_netif_change, nullptr, FALSE, &c.h_if) != NO_ERROR) {
          c.h_if = nullptr;
        }
        if (NotifyUnicastIpAddressChange(AF_UNSPEC, on_addr_change, nullptr, FALSE, &c.h_uaddr) != NO_ERROR) {
          c.h_uaddr = nullptr;
        }
      }
      const auto now = std::chrono::steady_clock::now();
      // 先讀代號再列舉：列舉期間又有變更的話，下一次呼叫會再列舉
      const uint64_t g = c.gen.load(std::memory_order_relaxed);
      const bool notified = c.h_if != nullptr && c.h_uaddr != nullptr;
      if (!c.snap || g != c.snap_gen || now - c.at > std::chrono::seconds(notified ? 30 : 5)) {
        auto fresh = get_adapteraddrs();
        c.snap_gen = g;
        c.at = now;
        if (fresh) {
          c.snap = std::shared_ptr<const IP_ADAPTER_ADDRESSES>(fresh.release(), [](const IP_ADAPTER_ADDRESSES *p) {
            free(const_cast<IP_ADAPTER_ADDRESSES *>(p));
          });
        } else {
          c.snap.reset();  // 失敗不快取：下一次再試
        }
      }
      return c.snap;
    }
  }  // namespace

  std::string get_mac_address(const std::string_view &address) {
    const auto adapters = cached_adapteraddrs();
    return mac_or_placeholder(mac_from_adapters(adapters.get(), address), address);
  }

  /**
   * @brief §MP-ADV 列舉本機所有可用網路介面（Windows 實作）。
   * 複用 get_adapteraddrs() helper，遍歷 UnicastAddress 收集 IPv4。
   * 過濾規則對齊客戶端 PlatformNetIf.c 的 classifyWindowsAdapter()。
   */
  static std::vector<advertised_interface> advertised_from_adapters(const IP_ADAPTER_ADDRESSES *adapters) {
    std::vector<advertised_interface> result;

    for (auto adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
      // 跳過非 UP 介面
      if (!(adapter->OperStatus == IfOperStatusUp))
        continue;

      // 跳過 loopback
      if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
        continue;

      // 分類介面 — 參考 PlatformNetIf.c classifyWindowsAdapter()
      std::wstring desc(adapter->Description ? adapter->Description : L"");  // §REVIEW-1103
      std::string name;
      std::string type;

      // 虛擬介面過濾（跳過）
      bool isVirtual = false;
      if (desc.find(L"Hyper-V") != std::wstring::npos ||
          desc.find(L"vEthernet") != std::wstring::npos ||
          desc.find(L"VMware") != std::wstring::npos ||
          desc.find(L"VirtualBox") != std::wstring::npos ||
          desc.find(L"Docker") != std::wstring::npos ||
          desc.find(L"WSL") != std::wstring::npos ||
          desc.find(L"Virtual Adapter") != std::wstring::npos) {
        isVirtual = true;
      }
      if (isVirtual) continue;

      // 取得介面友善名稱
      if (adapter->FriendlyName) {
        std::wstring wname(adapter->FriendlyName);
        // UTF-16 → UTF-8 正確轉換：中文 Windows 的介面名（如「乙太網路」）
        // 逐 code unit 窄化會變成非法 UTF-8（"Y*��"）並汙染 serverinfo XML
        name = utf_utils::to_utf8(wname);
      } else {
        name = "Unknown";
      }

      // VPN 偵測
      if (desc.find(L"Tailscale") != std::wstring::npos ||
          desc.find(L"WireGuard") != std::wstring::npos ||
          desc.find(L"Cloudflare") != std::wstring::npos ||
          desc.find(L"ZeroTier") != std::wstring::npos ||
          adapter->IfType == IF_TYPE_TUNNEL) {
        type = "vpn";
      } else if (adapter->IfType == IF_TYPE_IEEE80211) {
        type = "wifi";
      } else if (adapter->IfType == IF_TYPE_ETHERNET_CSMACD) {
        type = "ethernet";
      } else {
        type = "other";
      }

      // 遍歷 unicast 位址，只收 IPv4
      for (auto addr = adapter->FirstUnicastAddress; addr != nullptr; addr = addr->Next) {
        auto sa = addr->Address.lpSockaddr;
        if (sa->sa_family != AF_INET) continue;

        char addrStr[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &((sockaddr_in *)sa)->sin_addr, addrStr, sizeof(addrStr));

        // 跳過 link-local (169.254.x.x)
        if (strncmp(addrStr, "169.254.", 8) == 0) continue;
        // 跳過 loopback
        if (strncmp(addrStr, "127.", 4) == 0) continue;

        result.push_back({std::string(addrStr), name, type});
      }
    }

    return result;
  }

  std::vector<advertised_interface> enum_net_interfaces() {
    const auto adapters = cached_adapteraddrs();
    auto result = advertised_from_adapters(adapters.get());
    log_advertised_interfaces_if_changed(result);  // §PERF-1113-R2（A2）：清單變了才印
    return result;
  }

  // §PERF-1113-R2（A2）：/serverinfo 用——一次 GetAdaptersAddresses 同時給 MAC 與廣告清單
  std::vector<advertised_interface> enum_net_interfaces(const std::string_view &mac_for, std::string &mac_out) {
    const auto adapters = cached_adapteraddrs();
    if (mac_for.empty()) {
      mac_out = "00:00:00:00:00:00"s;
    } else {
      // MAC 從沒過濾的列舉找，不可以從下面的 result 找（見 common.h 的說明）
      mac_out = mac_or_placeholder(mac_from_adapters(adapters.get(), mac_for), mac_for);
    }
    auto result = advertised_from_adapters(adapters.get());
    log_advertised_interfaces_if_changed(result);
    return result;
  }

  HDESK syncThreadDesktop(std::wstring *name_out) {
    if (name_out) {
      name_out->clear();
    }
    auto hDesk = OpenInputDesktop(DF_ALLOWOTHERACCOUNTHOOK, FALSE, GENERIC_ALL);
    if (!hDesk) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to Open Input Desktop [0x"sv << util::hex(err).to_string_view() << ']';

      return nullptr;
    }

    if (!SetThreadDesktop(hDesk)) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to sync desktop to thread [0x"sv << util::hex(err).to_string_view() << ']';
    }

    // §REVIEW-1103：handle 關掉之後數值會被重用，呼叫端拿它比對「桌面有沒有換」不可靠；
    // 關閉前先取名稱給呼叫端比。
    if (name_out) {
      wchar_t name[256] {};
      DWORD needed = 0;
      if (GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &needed)) {
        *name_out = name;
      }
    }

    CloseDesktop(hDesk);

    return hDesk;
  }

  void print_status(const std::string_view &prefix, HRESULT status) {
    // §LOGDROP-1127：FormatMessageA 的系統訊息是 ANSI（例如 cp950），寫進 UTF-8 日誌會變亂碼。
    // 改用寬字元版本再轉 UTF-8；沒有訊息時只印錯誤碼。
    wchar_t err_string[1024] {};
    DWORD bytes = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, status, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), err_string, ARRAYSIZE(err_string), nullptr);
    while (bytes > 0 && (err_string[bytes - 1] == L'\r' || err_string[bytes - 1] == L'\n' || err_string[bytes - 1] == L' ')) {
      --bytes;
    }
    if (bytes > 0) {
      BOOST_LOG(error) << prefix << ": "sv << utf_utils::to_utf8(std::wstring {err_string, bytes});
    } else {
      BOOST_LOG(error) << prefix << ": "sv << "0x"sv << util::hex(static_cast<uint32_t>(status)).to_string_view();
    }
  }

  bool IsUserAdmin(HANDLE user_token) {
    BOOL ret;
    SID_IDENTIFIER_AUTHORITY NtAuthority = SECURITY_NT_AUTHORITY;
    PSID AdministratorsGroup;
    ret = AllocateAndInitializeSid(
      &NtAuthority,
      2,
      SECURITY_BUILTIN_DOMAIN_RID,
      DOMAIN_ALIAS_RID_ADMINS,
      0,
      0,
      0,
      0,
      0,
      0,
      &AdministratorsGroup
    );
    if (ret) {
      // §REVIEW-1103：CheckTokenMembership 只收 impersonation token，WTSQueryUserToken 給的是 primary token，
      // 直接傳一定失敗（ERROR_NO_IMPERSONATION_TOKEN）；先複製成 impersonation token。
      HANDLE imp_token = nullptr;
      if (!DuplicateToken(user_token, SecurityIdentification, &imp_token)) {
        ret = false;
        BOOST_LOG(error) << "Failed to duplicate token for administrative access check: " << GetLastError();
      } else {
        if (!CheckTokenMembership(imp_token, AdministratorsGroup, &ret)) {
          ret = false;
          BOOST_LOG(error) << "Failed to verify token membership for administrative access: " << GetLastError();
        }
        CloseHandle(imp_token);
      }
      FreeSid(AdministratorsGroup);
    } else {
      BOOST_LOG(error) << "Unable to allocate SID to check administrative access: " << GetLastError();
    }

    return ret;
  }

  /**
   * @brief Obtain the current sessions user's primary token with elevated privileges.
   * @return The user's token. If user has admin capability it will be elevated, otherwise it will be a limited token. On error, `nullptr`.
   */
  HANDLE retrieve_users_token(bool elevated) {
    DWORD consoleSessionId;
    HANDLE userToken;
    TOKEN_ELEVATION_TYPE elevationType;
    DWORD dwSize;

    // Get the session ID of the active console session
    consoleSessionId = WTSGetActiveConsoleSessionId();
    if (0xFFFFFFFF == consoleSessionId) {
      // If there is no active console session, log a warning and return null
      BOOST_LOG(warning) << "There isn't an active user session, therefore it is not possible to execute commands under the users profile.";
      return nullptr;
    }

    // Get the user token for the active console session
    if (!WTSQueryUserToken(consoleSessionId, &userToken)) {
      BOOST_LOG(debug) << "QueryUserToken failed, this would prevent commands from launching under the users profile.";
      return nullptr;
    }

    // We need to know if this is an elevated token or not.
    // Get the elevation type of the user token
    // Elevation - Default: User is not an admin, UAC enabled/disabled does not matter.
    // Elevation - Limited: User is an admin, has UAC enabled.
    // Elevation - Full:    User is an admin, has UAC disabled.
    if (!GetTokenInformation(userToken, TokenElevationType, &elevationType, sizeof(TOKEN_ELEVATION_TYPE), &dwSize)) {
      BOOST_LOG(debug) << "Retrieving token information failed: " << GetLastError();
      CloseHandle(userToken);
      return nullptr;
    }

    // User is currently not an administrator
    // The documentation for this scenario is conflicting, so we'll double check to see if user is actually an admin.
    if (elevated && (elevationType == TokenElevationTypeDefault && !IsUserAdmin(userToken))) {
      // We don't have to strip the token or do anything here, but let's give the user a warning so they're aware what is happening.
      BOOST_LOG(warning) << "This command requires elevation and the current user account logged in does not have administrator rights. "
                         << "For security reasons Sunshine will retain the same access level as the current user and will not elevate it.";
    }

    // User has a limited token, this means they have UAC enabled and is an Administrator
    if (elevated && elevationType == TokenElevationTypeLimited) {
      TOKEN_LINKED_TOKEN linkedToken;
      // Retrieve the administrator token that is linked to the limited token
      if (!GetTokenInformation(userToken, TokenLinkedToken, reinterpret_cast<void *>(&linkedToken), sizeof(TOKEN_LINKED_TOKEN), &dwSize)) {
        // If the retrieval failed, log an error message and return null
        BOOST_LOG(error) << "Retrieving linked token information failed: " << GetLastError();
        CloseHandle(userToken);

        // There is no scenario where this should be hit, except for an actual error.
        return nullptr;
      }

      // Since we need the elevated token, we'll replace it with their administrative token.
      CloseHandle(userToken);
      userToken = linkedToken.LinkedToken;
    }

    // We don't need to do anything for TokenElevationTypeFull users here, because they're already elevated.
    return userToken;
  }

  bool merge_user_environment_block(bp::environment &env, HANDLE shell_token) {
    // Get the target user's environment block
    PVOID env_block;
    if (!CreateEnvironmentBlock(&env_block, shell_token, FALSE)) {
      return false;
    }

    // Parse the environment block and populate env
    for (auto c = (PWCHAR) env_block; *c != UNICODE_NULL; c += wcslen(c) + 1) {
      // Environment variable entries end with a null-terminator, so std::wstring() will get an entire entry.
      std::string env_tuple = utf_utils::to_utf8(std::wstring {c});
      std::string env_name = env_tuple.substr(0, env_tuple.find('='));
      std::string env_val = env_tuple.substr(env_tuple.find('=') + 1);

      // Perform a case-insensitive search to see if this variable name already exists
      if (auto itr = std::find_if(env.begin(), env.end(), [&](const auto &e) {
            return boost::iequals(e.get_name(), env_name);
          });
          itr != env.end()) {
        // Use this existing name if it is already present to ensure we merge properly
        env_name = itr->get_name();
      }

      // For the PATH variable, we will merge the values together
      if (boost::iequals(env_name, "PATH")) {
        env[env_name] = env_val + ";" + env[env_name].to_string();
      } else {
        // Other variables will be superseded by those in the user's environment block
        env[env_name] = env_val;
      }
    }

    DestroyEnvironmentBlock(env_block);
    return true;
  }

  /**
   * @brief Check if the current process is running with system-level privileges.
   * @return `true` if the current process has system-level privileges, `false` otherwise.
   */
  bool is_running_as_system() {
    BOOL ret;
    PSID SystemSid;
    DWORD dwSize = SECURITY_MAX_SID_SIZE;

    // Allocate memory for the SID structure
    SystemSid = LocalAlloc(LMEM_FIXED, dwSize);
    if (SystemSid == nullptr) {
      BOOST_LOG(error) << "Failed to allocate memory for the SID structure: " << GetLastError();
      return false;
    }

    // Create a SID for the local system account
    ret = CreateWellKnownSid(WinLocalSystemSid, nullptr, SystemSid, &dwSize);
    if (ret) {
      // Check if the current process token contains this SID
      if (!CheckTokenMembership(nullptr, SystemSid, &ret)) {
        BOOST_LOG(error) << "Failed to check token membership: " << GetLastError();
        ret = false;
      }
    } else {
      BOOST_LOG(error) << "Failed to create a SID for the local system account. This may happen if the system is out of memory or if the SID buffer is too small: " << GetLastError();
    }

    // Free the memory allocated for the SID structure
    LocalFree(SystemSid);
    return ret;
  }

  // Note: This does NOT append a null terminator
  void append_string_to_environment_block(wchar_t *env_block, int &offset, const std::wstring &wstr) {
    std::memcpy(&env_block[offset], wstr.data(), wstr.length() * sizeof(wchar_t));
    offset += wstr.length();
  }

  std::wstring create_environment_block(const bp::environment &env) {
    int size = 0;
    for (const auto &entry : env) {
      auto name = entry.get_name();
      auto value = entry.to_string();
      size += utf_utils::from_utf8(name).length() + 1 /* L'=' */ + utf_utils::from_utf8(value).length() + 1 /* L'\0' */;
    }

    size += 1 /* L'\0' */;

    std::vector<wchar_t> env_block(size);
    int offset = 0;
    for (const auto &entry : env) {
      auto name = entry.get_name();
      auto value = entry.to_string();

      // Construct the NAME=VAL\0 string
      append_string_to_environment_block(env_block.data(), offset, utf_utils::from_utf8(name));
      env_block[offset] = L'=';
      offset++;
      append_string_to_environment_block(env_block.data(), offset, utf_utils::from_utf8(value));
      env_block[offset] = L'\0';
      offset++;
    }

    // Append a final null terminator
    env_block[offset] = L'\0';
    offset++;

    return std::wstring(env_block.data(), offset);
  }

  LPPROC_THREAD_ATTRIBUTE_LIST allocate_proc_thread_attr_list(DWORD attribute_count) {
    SIZE_T size;
    InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &size);

    auto list = (LPPROC_THREAD_ATTRIBUTE_LIST) HeapAlloc(GetProcessHeap(), 0, size);
    if (list == nullptr) {
      return nullptr;
    }

    if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &size)) {
      HeapFree(GetProcessHeap(), 0, list);
      return nullptr;
    }

    return list;
  }

  void free_proc_thread_attr_list(LPPROC_THREAD_ATTRIBUTE_LIST list) {
    DeleteProcThreadAttributeList(list);
    HeapFree(GetProcessHeap(), 0, list);
  }

  /**
   * @brief Create a `bp::child` object from the results of launching a process.
   * @param process_launched A boolean indicating if the launch was successful.
   * @param cmd The command that was used to launch the process.
   * @param ec A reference to an `std::error_code` object that will store any error that occurred during the launch.
   * @param process_info A reference to a `PROCESS_INFORMATION` structure that contains information about the new process.
   * @return A `bp::child` object representing the new process, or an empty `bp::child` object if the launch failed.
   */
  bp::child create_boost_child_from_results(bool process_launched, const std::string &cmd, std::error_code &ec, PROCESS_INFORMATION &process_info) {
    // Use RAII to ensure the process is closed when we're done with it, even if there was an error.
    auto close_process_handles = util::fail_guard([process_launched, process_info]() {
      if (process_launched) {
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
      }
    });

    if (process_launched) {
      // §REVIEW-1215 R013：只要行程真的啟動就必須回傳 child，不能因呼叫端殘留的 ec 把已啟動行程當成失敗而關掉 handle
      // If the launch was successful, create a new bp::child object representing the new process
      auto child = bp::child((bp::pid_t) process_info.dwProcessId);
      // §REVIEW-1224 S4v-2：指令是使用者的內容，info 只留程式名稱與其餘長度
      BOOST_LOG(info) << loggable::command(cmd) << " running with PID "sv << child.id();
      BOOST_LOG(debug) << "PID "sv << child.id() << " command ["sv << cmd << ']';
      return child;
    }

    if (ec) {
      // If there was an error, return an empty bp::child object
      return bp::child();
    }

    auto winerror = GetLastError();
    BOOST_LOG(error) << "Failed to launch process: "sv << winerror;
    ec = std::make_error_code(std::errc::invalid_argument);
    // We must NOT attach the failed process here, since this case can potentially be induced by ACL
    // manipulation (denying yourself execute permission) to cause an escalation of privilege.
    // So to protect ourselves against that, we'll return an empty child process instead.
    return bp::child();
  }

  /**
   * @brief Impersonate the current user and invoke the callback function.
   * @param user_token A handle to the user's token that was obtained from the shell.
   * @param callback A function that will be executed while impersonating the user.
   * @return Object that will store any error that occurred during the impersonation
   */
  std::error_code impersonate_current_user(HANDLE user_token, std::function<void()> callback) {
    std::error_code ec;
    // Impersonate the user when launching the process. This will ensure that appropriate access
    // checks are done against the user token, not our SYSTEM token. It will also allow network
    // shares and mapped network drives to be used as launch targets, since those credentials
    // are stored per-user.
    //
    // VipleStream M1b sec-M11：改用 impersonation_guard。行為與舊版相同（失敗回 permission_denied、
    // RevertToSelf 失敗就結束行程），多了例外安全：callback 丟出的例外在守衛的範圍內被攔下，
    // 守衛解構（RevertToSelf）之後才回到呼叫端，執行緒不會帶著使用者身分離開。
    impersonation_guard guard {user_token};
    if (!guard.valid()) {
      // Log the failure of impersonating the user and its error code
      BOOST_LOG(error) << "Failed to impersonate user: "sv << guard.error();
      ec = std::make_error_code(std::errc::permission_denied);
      return ec;
    }

    // Execute the callback function while impersonating the user
    try {
      callback();
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Exception while impersonating user: "sv << utf_utils::acp_to_utf8(e.what());
      ec = std::make_error_code(std::errc::interrupted);
    } catch (...) {
      BOOST_LOG(error) << "Unknown exception while impersonating user"sv;
      ec = std::make_error_code(std::errc::interrupted);
    }

    // guard 在這裡解構：End impersonation of the logged on user. If this fails (which is extremely
    // unlikely), we will be running with an unknown user token. The only safe thing to do in that
    // case is terminate ourselves.
    return ec;
  }

  impersonation_guard::impersonation_guard(HANDLE user_token) {
    if (ImpersonateLoggedOnUser(user_token)) {
      active_ = true;
    } else {
      error_ = GetLastError();
    }
  }

  impersonation_guard::impersonation_guard(named_pipe_client_t, HANDLE pipe) {
    // 必須先從 pipe 讀過一則訊息，模擬的才是對方的身分（MSDN：impersonates the client of the last message read）
    if (ImpersonateNamedPipeClient(pipe)) {
      active_ = true;
    } else {
      error_ = GetLastError();
    }
  }

  impersonation_guard::~impersonation_guard() {
    if (!active_) {
      return;
    }
    if (!RevertToSelf()) {
      const auto winerror = GetLastError();
      // 還原失敗＝這條執行緒之後以未知身分執行；唯一安全的做法是結束行程（先把 fatal 寫進 log）
      BOOST_LOG(fatal) << "Failed to revert to self after impersonation: "sv << winerror;
      logging::log_flush();
      std::terminate();
    }
  }

  /**
   * @brief Create a `STARTUPINFOEXW` structure for launching a process.
   * @param file A pointer to a `FILE` object that will be used as the standard output and error for the new process, or null if not needed.
   * @param job A job object handle to insert the new process into. This pointer must remain valid for the life of this startup info!
   * @param ec A reference to a `std::error_code` object that will store any error that occurred during the creation of the structure.
   * @return A structure that contains information about how to launch the new process.
   */
  STARTUPINFOEXW create_startup_info(FILE *file, HANDLE *job, std::error_code &ec) {
    // Initialize a zeroed-out STARTUPINFOEXW structure and set its size
    STARTUPINFOEXW startup_info = {};
    startup_info.StartupInfo.cb = sizeof(startup_info);

    // Allocate a process attribute list with space for 2 elements
    startup_info.lpAttributeList = allocate_proc_thread_attr_list(2);
    if (startup_info.lpAttributeList == nullptr) {
      // If the allocation failed, set ec to an appropriate error code and return the structure
      ec = std::make_error_code(std::errc::not_enough_memory);
      return startup_info;
    }

    if (file) {
      // If a file was provided, get its handle and use it as the standard output and error for the new process
      HANDLE log_file_handle = (HANDLE) _get_osfhandle(_fileno(file));

      // Populate std handles if the caller gave us a log file to use
      startup_info.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
      startup_info.StartupInfo.hStdInput = nullptr;
      startup_info.StartupInfo.hStdOutput = log_file_handle;
      startup_info.StartupInfo.hStdError = log_file_handle;

      // Allow the log file handle to be inherited by the child process (without inheriting all of
      // our inheritable handles, such as our own log file handle created by SunshineSvc).
      //
      // Note: The value we point to here must be valid for the lifetime of the attribute list,
      // so we need to point into the STARTUPINFO instead of our log_file_variable on the stack.
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &startup_info.StartupInfo.hStdOutput, sizeof(startup_info.StartupInfo.hStdOutput), nullptr, nullptr);
    }

    if (job) {
      // Atomically insert the new process into the specified job.
      //
      // Note: The value we point to here must be valid for the lifetime of the attribute list,
      // so we take a HANDLE* instead of just a HANDLE to use the caller's stack storage.
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, job, sizeof(*job), nullptr, nullptr);
    }

    return startup_info;
  }

  /**
   * @brief This function overrides HKEY_CURRENT_USER and HKEY_CLASSES_ROOT using the provided token.
   * @param token The primary token identifying the user to use, or `nullptr` to restore original keys.
   * @return `true` if the override or restore operation was successful.
   */
  bool override_per_user_predefined_keys(HANDLE token) {
    HKEY user_classes_root = nullptr;
    if (token) {
      auto err = RegOpenUserClassesRoot(token, 0, GENERIC_ALL, &user_classes_root);
      if (err != ERROR_SUCCESS) {
        BOOST_LOG(error) << "Failed to open classes root for target user: "sv << err;
        return false;
      }
    }
    auto close_classes_root = util::fail_guard([user_classes_root]() {
      if (user_classes_root) {
        RegCloseKey(user_classes_root);
      }
    });

    HKEY user_key = nullptr;
    if (token) {
      // §REVIEW-1215 R013：呼叫端（resolve_command_string）必須已在 impersonate_current_user() 的模擬範圍內。
      // 這裡不再建第二層 impersonation_guard——內層 RevertToSelf 會把整個執行緒還原成行程的 SYSTEM 身分，
      // 讓外層 callback 後續的 AssocQueryStringW／PathFindOnPathW／CreateProcessAsUserW 失去使用者模擬。
      // RegOpenCurrentUser() doesn't take a token. It assumes we're impersonating the desired user.
      auto err = RegOpenCurrentUser(GENERIC_ALL, &user_key);
      if (err != ERROR_SUCCESS) {
        BOOST_LOG(error) << "Failed to open user key for target user: "sv << err;
        user_key = nullptr;
      }
      if (!user_key) {
        return false;
      }
    }
    auto close_user = util::fail_guard([user_key]() {
      if (user_key) {
        RegCloseKey(user_key);
      }
    });

    auto err = RegOverridePredefKey(HKEY_CLASSES_ROOT, user_classes_root);
    if (err != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Failed to override HKEY_CLASSES_ROOT: "sv << err;
      return false;
    }

    err = RegOverridePredefKey(HKEY_CURRENT_USER, user_key);
    if (err != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Failed to override HKEY_CURRENT_USER: "sv << err;
      RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
      return false;
    }

    return true;
  }

  /**
   * @brief Quote/escape an argument according to the Windows parsing convention.
   * @param argument The raw argument to process.
   * @return An argument string suitable for use by CreateProcess().
   */
  std::wstring escape_argument(const std::wstring &argument) {
    // If there are no characters requiring quoting/escaping, we're done
    if (argument.find_first_of(L" \t\n\v\"") == argument.npos) {
      return argument;
    }

    // The algorithm implemented here comes from a MSDN blog post:
    // https://web.archive.org/web/20120201194949/http://blogs.msdn.com/b/twistylittlepassagesallalike/archive/2011/04/23/everyone-quotes-arguments-the-wrong-way.aspx
    std::wstring escaped_arg;
    escaped_arg.push_back(L'"');
    for (auto it = argument.begin();; it++) {
      auto backslash_count = 0U;
      while (it != argument.end() && *it == L'\\') {
        it++;
        backslash_count++;
      }

      if (it == argument.end()) {
        escaped_arg.append(backslash_count * 2, L'\\');
        break;
      } else if (*it == L'"') {
        escaped_arg.append(backslash_count * 2 + 1, L'\\');
      } else {
        escaped_arg.append(backslash_count, L'\\');
      }

      escaped_arg.push_back(*it);
    }
    escaped_arg.push_back(L'"');
    return escaped_arg;
  }

  /**
   * @brief Escape an argument according to cmd's parsing convention.
   * @param argument An argument already escaped by `escape_argument()`.
   * @return An argument string suitable for use by cmd.exe.
   */
  std::wstring escape_argument_for_cmd(const std::wstring &argument) {
    // Start with the original string and modify from there
    std::wstring escaped_arg = argument;

    // Look for the next cmd metacharacter
    size_t match_pos = 0;
    while ((match_pos = escaped_arg.find_first_of(L"()%!^\"<>&|", match_pos)) != std::wstring::npos) {
      // Insert an escape character and skip past the match
      escaped_arg.insert(match_pos, 1, L'^');
      match_pos += 2;
    }

    return escaped_arg;
  }

  /**
   * @brief Resolve the given raw command into a proper command string for CreateProcess().
   * @details This converts URLs and non-executable file paths into a runnable command like ShellExecute().
   * @param raw_cmd The raw command provided by the user.
   * @param working_dir The working directory for the new process.
   * @param token The user token currently being impersonated or `nullptr` if running as ourselves.
   * @param creation_flags The creation flags for CreateProcess(), which may be modified by this function.
   * @return A command string suitable for use by CreateProcess().
   */
  std::wstring resolve_command_string(const std::string &raw_cmd, const std::wstring &working_dir, HANDLE token, DWORD &creation_flags) {
    std::wstring raw_cmd_w = utf_utils::from_utf8(raw_cmd);

    // First, convert the given command into parts so we can get the executable/file/URL without parameters
    auto raw_cmd_parts = boost::program_options::split_winmain(raw_cmd_w);
    if (raw_cmd_parts.empty()) {
      // This is highly unexpected, but we'll just return the raw string and hope for the best.
      BOOST_LOG(warning) << "Failed to split command string: "sv << loggable::command(raw_cmd);
      return utf_utils::from_utf8(raw_cmd);
    }

    auto raw_target = raw_cmd_parts.at(0);
    std::wstring lookup_string;
    HRESULT res;

    if (PathIsURLW(raw_target.c_str())) {
      std::array<WCHAR, 128> scheme;

      DWORD out_len = scheme.size();
      res = UrlGetPartW(raw_target.c_str(), scheme.data(), &out_len, URL_PART_SCHEME, 0);
      if (res != S_OK) {
        BOOST_LOG(warning) << "Failed to extract URL scheme from URL: "sv << loggable::command(raw_cmd) << " ["sv << util::hex(res).to_string_view() << ']';
        return utf_utils::from_utf8(raw_cmd);
      }

      // If the target is a URL, the class is found using the URL scheme (prior to and not including the ':')
      lookup_string = scheme.data();
    } else {
      // If the target is not a URL, assume it's a regular file path
      auto extension = PathFindExtensionW(raw_target.c_str());
      if (extension == nullptr || *extension == 0) {
        // If the file has no extension, assume it's a command and allow CreateProcess()
        // to try to find it via PATH
        return utf_utils::from_utf8(raw_cmd);
      } else if (boost::iequals(extension, L".exe")) {
        // If the file has an .exe extension, we will bypass the resolution here and
        // directly pass the unmodified command string to CreateProcess(). The argument
        // escaping rules are subtly different between CreateProcess() and ShellExecute(),
        // and we want to preserve backwards compatibility with older configs.
        return utf_utils::from_utf8(raw_cmd);
      }

      // For regular files, the class is found using the file extension (including the dot)
      lookup_string = extension;
    }

    std::array<WCHAR, MAX_PATH> shell_command_string;
    bool needs_cmd_escaping = false;
    {
      // Overriding these predefined keys affects process-wide state, so serialize all calls
      // to ensure the handle state is consistent while we perform the command query.
      // §REVIEW-1215 R013：已知 RegOverridePredefKey 會改全行程 HKCU/HKCR，這裡的 mutex 只涵蓋本函式呼叫端；
      // 其他執行緒或系統 shell／COM API 的並行存取無法由此確認與排除。不修原因：改用 per-call 登錄 API 或獨立行程
      // 屬高風險大改且需實機驗證，列未決。
      static std::mutex per_user_key_mutex;
      auto lg = std::lock_guard(per_user_key_mutex);

      // Override HKEY_CLASSES_ROOT and HKEY_CURRENT_USER to ensure we query the correct class info
      if (!override_per_user_predefined_keys(token)) {
        return utf_utils::from_utf8(raw_cmd);
      }

      // Find the command string for the specified class
      DWORD out_len = shell_command_string.size();
      res = AssocQueryStringW(ASSOCF_NOTRUNCATE, ASSOCSTR_COMMAND, lookup_string.c_str(), L"open", shell_command_string.data(), &out_len);

      // In some cases (UWP apps), we might not have a command for this target. If that happens,
      // we'll have to launch via cmd.exe. This prevents proper job tracking, but that was already
      // broken for UWP apps anyway due to how they are started by Windows. Even 'start /wait'
      // doesn't work properly for UWP, so really no termination tracking seems to work at all.
      //
      // FIXME: Maybe we can improve this in the future.
      if (res == HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION)) {
        BOOST_LOG(warning) << "Using trampoline to handle target: "sv << loggable::command(raw_cmd);
        std::wcscpy(shell_command_string.data(), L"cmd.exe /c start \"\" /wait \"%1\" %*");
        needs_cmd_escaping = true;

        // We must suppress the console window that would otherwise appear when starting cmd.exe.
        creation_flags &= ~CREATE_NEW_CONSOLE;
        creation_flags |= CREATE_NO_WINDOW;

        res = S_OK;
      }

      // Reset per-user keys back to the original value
      override_per_user_predefined_keys(nullptr);
    }

    if (res != S_OK) {
      BOOST_LOG(warning) << "Failed to query command string for raw command: "sv << loggable::command(raw_cmd) << " ["sv << util::hex(res).to_string_view() << ']';
      return utf_utils::from_utf8(raw_cmd);
    }

    // Finally, construct the real command string that will be passed into CreateProcess().
    // We support common substitutions (%*, %1, %2, %L, %W, %V, etc), but there are other
    // uncommon ones that are unsupported here.
    //
    // https://web.archive.org/web/20111002101214/http://msdn.microsoft.com/en-us/library/windows/desktop/cc144101(v=vs.85).aspx
    std::wstring cmd_string {shell_command_string.data()};
    size_t match_pos = 0;
    while ((match_pos = cmd_string.find_first_of(L'%', match_pos)) != std::wstring::npos) {
      std::wstring match_replacement;

      // If no additional character exists after the match, the dangling '%' is stripped
      if (match_pos + 1 == cmd_string.size()) {
        cmd_string.erase(match_pos, 1);
        break;
      }

      // Shell command replacements are strictly '%' followed by a single non-'%' character
      auto next_char = std::tolower(cmd_string.at(match_pos + 1));
      switch (next_char) {
        // Escape character
        case L'%':
          match_replacement = L'%';
          break;

        // Argument replacements
        case L'0':
        case L'1':
        case L'2':
        case L'3':
        case L'4':
        case L'5':
        case L'6':
        case L'7':
        case L'8':
        case L'9':
          {
            // Arguments numbers are 1-based, except for %0 which is equivalent to %1
            int index = next_char - L'0';
            if (next_char != L'0') {
              index--;
            }

            // Replace with the matching argument, or nothing if the index is invalid
            if (index < raw_cmd_parts.size()) {
              match_replacement = raw_cmd_parts.at(index);
            }
            break;
          }

        // All arguments following the target
        case L'*':
          for (int i = 1; i < raw_cmd_parts.size(); i++) {
            // Insert a space before arguments after the first one
            if (i > 1) {
              match_replacement += L' ';
            }

            // Argument escaping applies only to %*, not the single substitutions like %2
            auto escaped_argument = escape_argument(raw_cmd_parts.at(i));
            if (needs_cmd_escaping) {
              // If we're using the cmd.exe trampoline, we'll need to add additional escaping
              escaped_argument = escape_argument_for_cmd(escaped_argument);
            }
            match_replacement += escaped_argument;
          }
          break;

        // Long file path of target
        case L'l':
        case L'd':
        case L'v':
          {
            std::array<WCHAR, MAX_PATH> path;
            std::array<PCWCHAR, 2> other_dirs {working_dir.c_str(), nullptr};

            // PathFindOnPath() is a little gross because it uses the same
            // buffer for input and output, so we need to copy our input
            // into the path array.
            std::wcsncpy(path.data(), raw_target.c_str(), path.size());
            if (path[path.size() - 1] != 0) {
              // The path was so long it was truncated by this copy. We'll
              // assume it was an absolute path (likely) and use it unmodified.
              match_replacement = raw_target;
            }
            // See if we can find the path on our search path or working directory
            else if (PathFindOnPathW(path.data(), other_dirs.data())) {
              match_replacement = std::wstring {path.data()};
            } else {
              // We couldn't find the target, so we'll just hope for the best
              match_replacement = raw_target;
            }
            break;
          }

        // Working directory
        case L'w':
          match_replacement = working_dir;
          break;

        default:
          BOOST_LOG(warning) << "Unsupported argument replacement: %%" << next_char;
          break;
      }

      // Replace the % and following character with the match replacement
      cmd_string.replace(match_pos, 2, match_replacement);

      // Skip beyond the match replacement itself to prevent recursive replacement
      match_pos += match_replacement.size();
    }

    BOOST_LOG(info) << "Resolved user-provided command '"sv << loggable::command(raw_cmd) << "' to '"sv << loggable::command(utf_utils::to_utf8(cmd_string)) << '\'';
    BOOST_LOG(debug) << "Resolved user-provided command '"sv << raw_cmd << "' to '"sv << cmd_string << '\'';
    return cmd_string;
  }

  /**
   * @brief Run a command on the users profile.
   *
   * Launches a child process as the user, using the current user's environment and a specific working directory.
   *
   * @param elevated Specify whether to elevate the process.
   * @param interactive Specify whether this will run in a window or hidden.
   * @param cmd The command to run.
   * @param working_dir The working directory for the new process.
   * @param env The environment variables to use for the new process.
   * @param file A file object to redirect the child process's output to (may be `nullptr`).
   * @param ec An error code, set to indicate any errors that occur during the launch process.
   * @param group A pointer to a `bp::group` object to which the new process should belong (may be `nullptr`).
   * @return A `bp::child` object representing the new process, or an empty `bp::child` object if the launch fails.
   */
  bp::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, bp::group *group) {
    // §REVIEW-1215 R013：呼叫端可能重用同一個 error_code；成功路徑沒清掉舊錯誤會讓已啟動的子行程被當成失敗
    ec.clear();
    std::wstring start_dir = utf_utils::from_utf8(working_dir.string());
    HANDLE job = group ? group->native_handle() : nullptr;
    STARTUPINFOEXW startup_info = create_startup_info(file, job ? &job : nullptr, ec);
    PROCESS_INFORMATION process_info {};

    // Clone the environment to create a local copy. Boost.Process (bp) shares the environment with all spawned processes.
    // Since we're going to modify the 'env' variable by merging user-specific environment variables into it,
    // we make a clone to prevent side effects to the shared environment.
    bp::environment cloned_env = env;

    if (ec) {
      // In the event that startup_info failed, return a blank child process.
      return bp::child();
    }

    // Use RAII to ensure the attribute list is freed when we're done with it
    auto attr_list_free = util::fail_guard([list = startup_info.lpAttributeList]() {
      free_proc_thread_attr_list(list);
    });

    DWORD creation_flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;

    // Create a new console for interactive processes and use no console for non-interactive processes
    creation_flags |= interactive ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW;

    // §REVIEW-1103：下面會暫改「整個行程」的 PATH 再還原；VR 平台執行緒、檔案選取、app 啟動、
    // steam-switch 都可能同時呼叫，交錯時 B 會把 A 暫加的目錄當成原值存起來、還原後永久留在 PATH。
    // 從讀 PATH 到函式結束（還原）整段序列化；這段只有 CreateProcess，很快。
    static std::mutex path_env_mutex;
    std::lock_guard<std::mutex> path_env_lock(path_env_mutex);

    // Find the PATH variable in our environment block using a case-insensitive search
    auto sunshine_wenv = boost::this_process::wenvironment();
    std::wstring path_var_name {L"PATH"};
    std::wstring old_path_val;
    auto itr = std::find_if(sunshine_wenv.cbegin(), sunshine_wenv.cend(), [&](const auto &e) {
      return boost::iequals(e.get_name(), path_var_name);
    });
    if (itr != sunshine_wenv.cend()) {
      // Use the existing variable if it exists, since Boost treats these as case-sensitive.
      path_var_name = itr->get_name();
      old_path_val = sunshine_wenv[path_var_name].to_string();
    }

    // Temporarily prepend the specified working directory to PATH to ensure CreateProcess()
    // will (preferentially) find binaries that reside in the working directory.
    sunshine_wenv[path_var_name].assign(start_dir + L";" + old_path_val);

    // Restore the old PATH value for our process when we're done here
    auto restore_path = util::fail_guard([&]() {
      if (old_path_val.empty()) {
        sunshine_wenv[path_var_name].clear();
      } else {
        sunshine_wenv[path_var_name].assign(old_path_val);
      }
    });

    // VipleStream M1b sec-M11：impersonate_current_user 現在會攔下 callback 的例外（例如
    // resolve_command_string 丟出），這時 CreateProcessAsUserW 沒被呼叫；先給 FALSE，
    // 後面 create_boost_child_from_results 才不會讀到未初始化的值。
    BOOL ret = FALSE;
    if (is_running_as_system()) {
      // Duplicate the current user's token
      HANDLE user_token = retrieve_users_token(elevated);
      if (!user_token) {
        // Fail the launch rather than risking launching with Sunshine's permissions unmodified.
        ec = std::make_error_code(std::errc::permission_denied);
        return bp::child();
      }

      // Use RAII to ensure the shell token is closed when we're done with it
      auto token_close = util::fail_guard([user_token]() {
        CloseHandle(user_token);
      });

      // Populate env with user-specific environment variables
      if (!merge_user_environment_block(cloned_env, user_token)) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return bp::child();
      }

      // Open the process as the current user account, elevation is handled in the token itself.
      ec = impersonate_current_user(user_token, [&]() {
        std::wstring env_block = create_environment_block(cloned_env);
        std::wstring wcmd = resolve_command_string(cmd, start_dir, user_token, creation_flags);
        ret = CreateProcessAsUserW(user_token, nullptr, (LPWSTR) wcmd.c_str(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), (LPSTARTUPINFOW) &startup_info, &process_info);
      });
    }
    // Otherwise, launch the process using CreateProcessW()
    // This will inherit the elevation of whatever the user launched Sunshine with.
    else {
      // Open our current token to resolve environment variables
      HANDLE process_token;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &process_token)) {
        ec = std::make_error_code(std::errc::permission_denied);
        return bp::child();
      }
      auto token_close = util::fail_guard([process_token]() {
        CloseHandle(process_token);
      });

      // Populate env with user-specific environment variables
      if (!merge_user_environment_block(cloned_env, process_token)) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return bp::child();
      }

      std::wstring env_block = create_environment_block(cloned_env);
      std::wstring wcmd = resolve_command_string(cmd, start_dir, nullptr, creation_flags);
      ret = CreateProcessW(nullptr, (LPWSTR) wcmd.c_str(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), (LPSTARTUPINFOW) &startup_info, &process_info);
    }

    // Use the results of the launch to create a bp::child object
    return create_boost_child_from_results(ret, cmd, ec, process_info);
  }

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url) {
    boost::process::v1::environment _env = boost::this_process::environment();
    auto working_dir = boost::filesystem::path();
    std::error_code ec;

    auto child = run_command(false, false, url, working_dir, _env, nullptr, ec, nullptr);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't open url ["sv << url << "]: System: "sv << utf_utils::errmsg(ec);
    } else {
      BOOST_LOG(info) << "Opened url ["sv << url << "]"sv;
      child.detach();
    }
  }

  void adjust_thread_priority(thread_priority_e priority) {
    int win32_priority;
    const char *mmcss_task = nullptr;

    switch (priority) {
      case thread_priority_e::low:
        win32_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
      case thread_priority_e::normal:
        win32_priority = THREAD_PRIORITY_NORMAL;
        break;
      case thread_priority_e::high:
        win32_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        mmcss_task = "Capture";
        break;
      case thread_priority_e::critical:
        win32_priority = THREAD_PRIORITY_HIGHEST;
        mmcss_task = "Games";
        break;
      default:
        BOOST_LOG(error) << "Unknown thread priority: "sv << (int) priority;
        return;
    }

    if (!SetThreadPriority(GetCurrentThread(), win32_priority)) {
      auto winerr = GetLastError();
      BOOST_LOG(warning) << "Unable to set thread priority to "sv << win32_priority << ": "sv << winerr;
    }

    // Register with MMCSS to protect CPU time budget against interrupt storms and other high-priority tasks.
    // "Games" for critical threads (video capture/encode, stream control),
    // "Capture" for high-priority threads (packet send, video dispatch).
    if (mmcss_task) {
      // §K2：每條執行緒只持有一組 MMCSS handle 並在離開時 RAII 歸還；先取 GetLastError() 避免被 BOOST_LOG 覆寫，
      // err=1552（同執行緒已加入例如 mic_wasapi_t 的 "Pro Audio" 任務）屬於預期共存，不印偽失敗警告。
      // §TLS-EXIT（2026-12-09）：handle 改用平凡解構的 thread_local（不註冊執行緒結束解構子）。原本的 RAII
      // guard 在 MinGW 上於儲存區被 emutls 釋放之後才解構（use-after-free，見 stream.cpp fec::encoder_t）。
      // 執行緒結束時不再主動 AvRevertMmThreadCharacteristics：與 §K2 之前（上游 Sunshine）相同，
      // 同一條執行緒重新設定優先權時仍先歸還舊的 handle。
      static thread_local HANDLE tl_mmcss_h = nullptr;
      if (tl_mmcss_h) {
        AvRevertMmThreadCharacteristics(tl_mmcss_h);
        tl_mmcss_h = nullptr;
      }
      DWORD task_index = 0;
      HANDLE handle = AvSetMmThreadCharacteristics(mmcss_task, &task_index);
      const DWORD mmerr = handle ? 0 : GetLastError();
      if (handle) {
        tl_mmcss_h = handle;
      } else if (mmerr == 1552) {
        BOOST_LOG(debug) << "AvSetMmThreadCharacteristics(\""sv << mmcss_task << "\") skipped: thread already joined MMCSS task (err=1552)"sv;
      } else {
        BOOST_LOG(warning) << "AvSetMmThreadCharacteristics(\""sv << mmcss_task << "\") failed: "sv << mmerr;
      }
    }
  }

  void set_thread_name(const std::string &name) {
    std::wstring wname = utf_utils::from_utf8(name);
    HRESULT hr = SetThreadDescription(GetCurrentThread(), wname.c_str());
    if (FAILED(hr)) {
      BOOST_LOG(error) << "SetThreadDescription failed: " << hr;
    }
  }

  static std::once_flag load_wlanapi_once_flag;
  static void ensure_wlanapi_loaded() {
    std::call_once(load_wlanapi_once_flag, []() {
      // wlanapi.dll is not installed by default on Windows Server, so we load it dynamically
      HMODULE wlanapi = LoadLibraryExA("wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!wlanapi) {
        BOOST_LOG(debug) << "wlanapi.dll is not available on this OS"sv;
        return;
      }

      fn_WlanOpenHandle = (decltype(fn_WlanOpenHandle)) GetProcAddress(wlanapi, "WlanOpenHandle");
      fn_WlanCloseHandle = (decltype(fn_WlanCloseHandle)) GetProcAddress(wlanapi, "WlanCloseHandle");
      fn_WlanFreeMemory = (decltype(fn_WlanFreeMemory)) GetProcAddress(wlanapi, "WlanFreeMemory");
      fn_WlanEnumInterfaces = (decltype(fn_WlanEnumInterfaces)) GetProcAddress(wlanapi, "WlanEnumInterfaces");
      fn_WlanSetInterface = (decltype(fn_WlanSetInterface)) GetProcAddress(wlanapi, "WlanSetInterface");
      fn_WlanQueryInterface = (decltype(fn_WlanQueryInterface)) GetProcAddress(wlanapi, "WlanQueryInterface");
      fn_WlanGetAvailableNetworkList = (decltype(fn_WlanGetAvailableNetworkList)) GetProcAddress(wlanapi, "WlanGetAvailableNetworkList");
      fn_WlanGetProfile = (decltype(fn_WlanGetProfile)) GetProcAddress(wlanapi, "WlanGetProfile");
      fn_WlanSetProfile = (decltype(fn_WlanSetProfile)) GetProcAddress(wlanapi, "WlanSetProfile");
      fn_WlanConnect = (decltype(fn_WlanConnect)) GetProcAddress(wlanapi, "WlanConnect");
      fn_WlanRegisterNotification = (decltype(fn_WlanRegisterNotification)) GetProcAddress(wlanapi, "WlanRegisterNotification");
      fn_WlanDeleteProfile = (decltype(fn_WlanDeleteProfile)) GetProcAddress(wlanapi, "WlanDeleteProfile");

      if (!fn_WlanOpenHandle || !fn_WlanCloseHandle || !fn_WlanFreeMemory || !fn_WlanEnumInterfaces || !fn_WlanSetInterface) {
        BOOST_LOG(error) << "wlanapi.dll is missing exports?"sv;

        fn_WlanOpenHandle = nullptr;
        fn_WlanCloseHandle = nullptr;
        fn_WlanFreeMemory = nullptr;
        fn_WlanEnumInterfaces = nullptr;
        fn_WlanSetInterface = nullptr;
        fn_WlanQueryInterface = nullptr;
        fn_WlanGetAvailableNetworkList = nullptr;
        fn_WlanGetProfile = nullptr;
        fn_WlanSetProfile = nullptr;
        fn_WlanConnect = nullptr;
        fn_WlanRegisterNotification = nullptr;
        fn_WlanDeleteProfile = nullptr;

        FreeLibrary(wlanapi);
        return;
      }
    });
  }

  // §PERF-1113-R2（A4）：streaming_will_start() 丟到背景的工作（重套 NVIDIA 設定檔）
  static std::mutex start_task_mtx;
  static std::future<void> start_task;

  void streaming_start_tasks_wait() {
    std::future<void> task;
    {
      std::lock_guard lk {start_task_mtx};
      task = std::move(start_task);
    }
    if (task.valid()) {
      task.wait();
    }
  }

  void streaming_will_start() {
    // §STREAM-MENU：第一個串流 session 開始——之後遠端輸入才會被檢查（是不是 VR 由 stream_menu 自己看）
    stream_menu::session_started();

    ensure_wlanapi_loaded();

    // Enable MMCSS scheduling for DWM
    DwmEnableMMCSS(true);

    // Reduce timer period to 0.5ms
    if (nt_set_timer_resolution_max()) {
      used_nt_set_timer_resolution = true;
    } else {
      BOOST_LOG(error) << "NtSetTimerResolution() failed, falling back to timeBeginPeriod()";
      timeBeginPeriod(1);
      used_nt_set_timer_resolution = false;
    }

    // §PERF-1113（審查 05 第 3 項）：Windows 11 對沒有可見視窗的行程（我們是 service）可以不理會它要求的計時器解析度，
    // 上面調高的 0.5 ms 就沒有作用，select／sleep 的逾時退回 15.6 ms 一格（vr_multilink.cpp 的 precise_sleep 註解有
    // 2026-10-07 的實測）。明確告訴系統「這個行程的計時器解析度要求要照辦」。旗標是 Windows 11 才有的，舊系統會回
    // ERROR_INVALID_PARAMETER——那些系統本來就照辦，失敗不必處理。行程存活期間有效，streaming_will_stop 不還原
    // （沒有調高解析度時這個設定沒有任何效果）。
    {
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
  #define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
      static bool timer_honor_logged = false;
      PROCESS_POWER_THROTTLING_STATE throttling = {};
      throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
      throttling.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
      throttling.StateMask = 0;  // 0＝不要忽略（照辦）
      const BOOL honored = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));
      const DWORD honor_err = honored ? 0 : GetLastError();
      if (!timer_honor_logged) {
        timer_honor_logged = true;
        if (honored) {
          BOOST_LOG(info) << "[VIPLE-TIMER-RES] timer resolution requests of this process are now always honored"sv;
        } else {
          BOOST_LOG(info) << "[VIPLE-TIMER-RES] could not opt out of timer-resolution throttling (err="sv << honor_err
                          << ") - expected before Windows 11"sv;
        }
      }
    }

    // Promote ourselves to high priority class
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    // Modify NVIDIA control panel settings again, in case they have been changed externally since sunshine launch
    // §PERF-1113-R2（A4）：這一段每場約 0.4 秒（29 場的中位數，結果全是「No need to modify」），原本擋在 RTSP ANNOUNCE 的
    // 回應前面，client 的 PLAY、解碼器建立全部跟著晚。改到背景做：設定在 server 啟動時已經套過一次，這裡只是再確認。
    // streaming_will_stop() 與行程結束前的還原（main.cpp）都先等它做完。下面的 WLAN 與 enable_mouse_keys() 要留同步——
    // 後者編碼執行緒也會呼叫，搬到背景會兩邊同時寫同一組全域。
    {
      const auto reapply_nvprefs = [] {
        if (nvprefs_instance.load()) {
          if (!nvprefs_instance.owning_undo_file()) {
            nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
          }
          nvprefs_instance.modify_application_profile();
          nvprefs_instance.modify_global_profile();
          nvprefs_instance.unload();
        }
      };

      // 上一場的還沒做完就先等：nvprefs_instance 不是執行緒安全的（正常不會發生，stop 已經等過）
      streaming_start_tasks_wait();

      std::lock_guard lk {start_task_mtx};
      try {
        start_task = std::async(std::launch::async, [reapply_nvprefs] {
          set_thread_name("nvprefs");
          reapply_nvprefs();
        });
      } catch (const std::system_error &) {
        reapply_nvprefs();  // 開不了執行緒：照原本同步做
      }
    }

    // Enable low latency mode on all connected WLAN NICs if wlanapi.dll is available
    if (fn_WlanOpenHandle) {
      DWORD negotiated_version;

      if (fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &negotiated_version, &wlan_handle) == ERROR_SUCCESS) {
        PWLAN_INTERFACE_INFO_LIST wlan_interface_list;

        if (fn_WlanEnumInterfaces(wlan_handle, nullptr, &wlan_interface_list) == ERROR_SUCCESS) {
          for (DWORD i = 0; i < wlan_interface_list->dwNumberOfItems; i++) {
            if (wlan_interface_list->InterfaceInfo[i].isState == wlan_interface_state_connected) {
              // Enable media streaming mode for 802.11 wireless interfaces to reduce latency and
              // unnecessary background scanning operations that cause packet loss and jitter.
              //
              // https://docs.microsoft.com/en-us/windows-hardware/drivers/network/oid-wdi-set-connection-quality
              // https://docs.microsoft.com/en-us/previous-versions/windows/hardware/wireless/native-802-11-media-streaming
              BOOL value = TRUE;
              auto error = fn_WlanSetInterface(wlan_handle, &wlan_interface_list->InterfaceInfo[i].InterfaceGuid, wlan_intf_opcode_media_streaming_mode, sizeof(value), &value, nullptr);
              if (error == ERROR_SUCCESS) {
                BOOST_LOG(info) << "WLAN interface "sv << i << " is now in low latency mode"sv;
              }
            }
          }

          fn_WlanFreeMemory(wlan_interface_list);
        } else {
          fn_WlanCloseHandle(wlan_handle, nullptr);
          wlan_handle = nullptr;
        }
      }
    }
    enable_mouse_keys();
  }

  void enable_mouse_keys() {
    // §REVIEW-1215 R013：串流期間 video 每約 5 秒會再呼叫一次；已由我們啟用時直接返回，不可再覆寫原始設定
    std::lock_guard lk(mouse_keys_mtx);
    if (enabled_mouse_keys) {
      return;
    }
    // If there is no mouse connected, enable Mouse Keys to force the cursor to appear
    if (!GetSystemMetrics(SM_MOUSEPRESENT)) {
      BOOST_LOG(info) << "A mouse was not detected. Sunshine will enable Mouse Keys while streaming to force the mouse cursor to appear.";

      // Get the current state of Mouse Keys so we can restore it when streaming is over
      previous_mouse_keys_state.cbSize = sizeof(previous_mouse_keys_state);
      if (SystemParametersInfoW(SPI_GETMOUSEKEYS, 0, &previous_mouse_keys_state, 0)) {
        MOUSEKEYS new_mouse_keys_state = {};

        // Enable Mouse Keys
        new_mouse_keys_state.cbSize = sizeof(new_mouse_keys_state);
        new_mouse_keys_state.dwFlags = MKF_MOUSEKEYSON | MKF_AVAILABLE;
        new_mouse_keys_state.iMaxSpeed = 10;
        new_mouse_keys_state.iTimeToMaxSpeed = 1000;
        if (SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &new_mouse_keys_state, 0)) {
          // Remember to restore the previous settings when we stop streaming
          enabled_mouse_keys = true;
        } else {
          auto winerr = GetLastError();
          BOOST_LOG(warning) << "Unable to enable Mouse Keys: "sv << winerr;
        }
      } else {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to get current state of Mouse Keys: "sv << winerr;
      }
    }
  }

  void streaming_will_stop() {
    // §STREAM-MENU：最後一個串流 session 結束——停止攔截，還開著的選單一併關掉
    stream_menu::session_stopped();

    // §PERF-1113-R2（A4）：start 丟到背景的工作做完之前不開始還原（§REVIEW-1111：start 與 stop 要成對、不可交錯）
    streaming_start_tasks_wait();

    // Demote ourselves back to normal priority class
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);

    // End our 0.5ms timer request
    if (used_nt_set_timer_resolution) {
      used_nt_set_timer_resolution = false;
      if (!nt_set_timer_resolution_min()) {
        BOOST_LOG(error) << "nt_set_timer_resolution_min() failed even though nt_set_timer_resolution_max() succeeded";
      }
    } else {
      timeEndPeriod(1);
    }

    // Disable MMCSS scheduling for DWM
    DwmEnableMMCSS(false);

    // Closing our WLAN client handle will undo our optimizations
    if (wlan_handle != nullptr) {
      fn_WlanCloseHandle(wlan_handle, nullptr);
      wlan_handle = nullptr;
    }

    // Restore Mouse Keys back to the previous settings if we turned it on
    std::lock_guard lk(mouse_keys_mtx);
    if (enabled_mouse_keys) {
      enabled_mouse_keys = false;
      if (!SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &previous_mouse_keys_state, 0)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to restore original state of Mouse Keys: "sv << winerr;
      }
    }
  }

  void restart_on_exit() {
    STARTUPINFOEXW startup_info {};
    startup_info.StartupInfo.cb = sizeof(startup_info);

    WCHAR executable[MAX_PATH];
    if (GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable)) == 0) {
      auto winerr = GetLastError();
      BOOST_LOG(fatal) << "Failed to get Sunshine path: "sv << winerr;
      return;
    }

    PROCESS_INFORMATION process_info;
    if (!CreateProcessW(executable, GetCommandLineW(), nullptr, nullptr, false, CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, (LPSTARTUPINFOW) &startup_info, &process_info)) {
      auto winerr = GetLastError();
      BOOST_LOG(fatal) << "Unable to restart Sunshine: "sv << winerr;
      return;
    }

    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
  }

  void restart() {
    // If we're running standalone, we have to respawn ourselves via CreateProcess().
    // If we're running from the service, we should just exit and let it respawn us.
    if (GetConsoleWindow() != nullptr) {
      // Avoid racing with the new process by waiting until we're exiting to start it.
      atexit(restart_on_exit);
    }

    // We use an async exit call here because we can't block the HTTP thread or we'll hang shutdown.
    lifetime::exit_sunshine(0, true);
  }

  int set_env(const std::string &name, const std::string &value) {
    return _putenv_s(name.c_str(), value.c_str());
  }

  int unset_env(const std::string &name) {
    return _putenv_s(name.c_str(), "");
  }

  struct enum_wnd_context_t {
    std::set<DWORD> process_ids;
    bool requested_exit;
  };

  static BOOL CALLBACK prgrp_enum_windows(HWND hwnd, LPARAM lParam) {
    auto enum_ctx = (enum_wnd_context_t *) lParam;

    // Find the owner PID of this window
    DWORD wnd_process_id;
    if (!GetWindowThreadProcessId(hwnd, &wnd_process_id)) {
      // Continue enumeration
      return TRUE;
    }

    // Check if this window is owned by a process we want to terminate
    if (enum_ctx->process_ids.find(wnd_process_id) != enum_ctx->process_ids.end()) {
      // Send an async WM_CLOSE message to this window
      if (SendNotifyMessageW(hwnd, WM_CLOSE, 0, 0)) {
        BOOST_LOG(debug) << "Sent WM_CLOSE to PID: "sv << wnd_process_id;
        enum_ctx->requested_exit = true;
      } else {
        auto error = GetLastError();
        BOOST_LOG(warning) << "Failed to send WM_CLOSE to PID ["sv << wnd_process_id << "]: " << error;
      }
    }

    // Continue enumeration
    return TRUE;
  }

  bool request_process_group_exit(std::uintptr_t native_handle) {
    auto job_handle = (HANDLE) native_handle;

    // Get list of all processes in our job object
    bool success;
    DWORD required_length = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST);
    auto process_id_list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST) calloc(1, required_length);
    if (!process_id_list) {
      return false;
    }
    auto fg = util::fail_guard([&process_id_list]() {
      free(process_id_list);
    });
    while (!(success = QueryInformationJobObject(job_handle, JobObjectBasicProcessIdList, process_id_list, required_length, &required_length)) &&
           GetLastError() == ERROR_MORE_DATA) {
      free(process_id_list);
      process_id_list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST) calloc(1, required_length);
      if (!process_id_list) {
        return false;
      }
    }

    if (!success) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to enumerate processes in group: "sv << err;
      return false;
    } else if (process_id_list->NumberOfProcessIdsInList == 0) {
      // If all processes are already dead, treat it as a success
      return true;
    }

    enum_wnd_context_t enum_ctx = {};
    enum_ctx.requested_exit = false;
    for (DWORD i = 0; i < process_id_list->NumberOfProcessIdsInList; i++) {
      enum_ctx.process_ids.emplace(process_id_list->ProcessIdList[i]);
    }

    // Enumerate all windows belonging to processes in the list
    EnumWindows(prgrp_enum_windows, (LPARAM) &enum_ctx);

    // Return success if we told at least one window to close
    return enum_ctx.requested_exit;
  }

  bool process_group_running(std::uintptr_t native_handle) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting_info;

    if (!QueryInformationJobObject((HANDLE) native_handle, JobObjectBasicAccountingInformation, &accounting_info, sizeof(accounting_info), nullptr)) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to get job accounting info: "sv << err;
      return false;
    }

    return accounting_info.ActiveProcesses != 0;
  }

  SOCKADDR_IN to_sockaddr(boost::asio::ip::address_v4 address, uint16_t port) {
    SOCKADDR_IN saddr_v4 = {};

    saddr_v4.sin_family = AF_INET;
    saddr_v4.sin_port = htons(port);

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v4.sin_addr, addr_bytes.data(), sizeof(saddr_v4.sin_addr));

    return saddr_v4;
  }

  SOCKADDR_IN6 to_sockaddr(boost::asio::ip::address_v6 address, uint16_t port) {
    SOCKADDR_IN6 saddr_v6 = {};

    saddr_v6.sin6_family = AF_INET6;
    saddr_v6.sin6_port = htons(port);
    saddr_v6.sin6_scope_id = address.scope_id();

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v6.sin6_addr, addr_bytes.data(), sizeof(saddr_v6.sin6_addr));

    return saddr_v6;
  }

  /**
   * @brief §VIDEO-SEND-DEADLINE：非阻塞 socket 送出回 WSAEWOULDBLOCK 之後，等到可寫或期限到。
   * @param ready_last 上一次 poll 是否回報可寫（是的話送出卻還是 would_block：先讓出 1 ms，避免忙等）；這裡會更新它
   * @return false＝期限已到，不要再送
   */
  static bool wait_writable(SOCKET sock, std::chrono::steady_clock::time_point deadline, bool &ready_last) {
    if (ready_last) {
      // 不用 std::this_thread::sleep_for(1ms)：MinGW 下實際睡約 15.6 ms（計時器粒度），VR 的「一直等」會退步；
      // 原生 Sleep(1) 實測約 1.1 ms
      Sleep(1);
    }
    const auto w = send_deadline::wait_for(deadline, std::chrono::steady_clock::now(), send_deadline::k_forever_poll_cap_ms);
    if (w.expired) {
      return false;
    }
    WSAPOLLFD pfd = {};
    pfd.fd = sock;
    pfd.events = POLLWRNORM;
    // 結果只用來決定要不要讓出：逾時、可寫、錯誤都回頭再送一次（真的錯誤由 WSASendMsg 回報）
    ready_last = WSAPoll(&pfd, 1, w.timeout_ms) > 0;
    return true;
  }

  // Use UDP segmentation offload if it is supported by the OS. If the NIC is capable, this will use
  // hardware acceleration to reduce CPU usage. Support for USO was introduced in Windows 10 20H1.
  bool send_batch(batched_send_info_t &send_info) {
    return send_batch_until(send_info, send_deadline::k_forever) == send_wait_e::sent;
  }

  send_wait_e send_batch_until(batched_send_info_t &send_info, std::chrono::steady_clock::time_point deadline) {
    WSAMSG msg;

    // Convert the target address into a SOCKADDR
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    auto const max_bufs_per_msg = send_info.payload_buffers.size() + (send_info.headers ? 1 : 0);

    // [VIPLE-PERF] per-thread buffer retains capacity across batches —
    // send_batch is called once per ~64-packet batch at 30-100 Hz.
    // §TLS-EXIT（2026-12-09）：原本是 static thread_local std::vector<WSABUF>，MinGW 上執行緒結束時 use-after-free，
    // 改用 util::thread_scratch（見 src/thread_scratch.h）
    struct send_batch_bufs_tag;
    auto &bufs = util::thread_scratch<std::vector<WSABUF>, send_batch_bufs_tag>();
    bufs.resize((send_info.headers ? send_info.block_count : 1) * max_bufs_per_msg);
    DWORD bufcount = 0;
    if (send_info.headers) {
      // Interleave buffers for headers and payloads
      for (auto i = 0; i < send_info.block_count; i++) {
        bufs[bufcount].buf = (char *) &send_info.headers[(send_info.block_offset + i) * send_info.header_size];
        bufs[bufcount].len = send_info.header_size;
        bufcount++;
        auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + i) * send_info.payload_size);
        bufs[bufcount].buf = (char *) payload_desc.buffer;
        bufs[bufcount].len = send_info.payload_size;
        bufcount++;
      }
    } else {
      // Translate buffer descriptors into WSABUFs
      auto payload_offset = send_info.block_offset * send_info.payload_size;
      auto payload_length = payload_offset + (send_info.block_count * send_info.payload_size);
      while (payload_offset < payload_length) {
        auto payload_desc = send_info.buffer_for_payload_offset(payload_offset);
        if (payload_desc.size == 0) {
          break;
        }
        if (bufcount >= bufs.size()) {
          bufs.resize(bufcount + max_bufs_per_msg + 1);
        }
        bufs[bufcount].buf = (char *) payload_desc.buffer;
        bufs[bufcount].len = std::min(payload_desc.size, payload_length - payload_offset);
        if (bufs[bufcount].len == 0) {
          break;
        }
        payload_offset += bufs[bufcount].len;
        bufcount++;
      }
    }

    msg.lpBuffers = bufs.data();
    msg.dwBufferCount = bufcount;
    msg.dwFlags = 0;

    // At most, one DWORD option and one PKTINFO option
    char cmbuf[WSA_CMSG_SPACE(sizeof(DWORD)) + std::max(WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)), WSA_CMSG_SPACE(sizeof(IN_PKTINFO)))] = {};
    ULONG cmbuflen = 0;

    msg.Control.buf = cmbuf;
    msg.Control.len = sizeof(cmbuf);

    auto cm = WSA_CMSG_FIRSTHDR(&msg);
    if (!cm) {
      return send_wait_e::failed;
    }
    if (send_info.source_address.is_v6()) {
      IN6_PKTINFO pktInfo;

      SOCKADDR_IN6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IPV6;
      cm->cmsg_type = IPV6_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    } else {
      IN_PKTINFO pktInfo;

      SOCKADDR_IN saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_addr = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IP;
      cm->cmsg_type = IP_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    }

    if (send_info.block_count > 1) {
      cmbuflen += WSA_CMSG_SPACE(sizeof(DWORD));

      cm = WSA_CMSG_NXTHDR(&msg, cm);
      if (cm) {
      cm->cmsg_level = IPPROTO_UDP;
      cm->cmsg_type = UDP_SEND_MSG_SIZE;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(DWORD));
      *((DWORD *) WSA_CMSG_DATA(cm)) = send_info.header_size + send_info.payload_size;
      }
    }

    msg.Control.len = cmbuflen;

    // If USO is not supported, this will fail and the caller will fall back to unbatched sends.
    // §VIDEO-SEND-DEADLINE：影像 socket 是非阻塞的。送出緩衝滿（WSAEWOULDBLOCK）時在這裡等到可寫或期限到；
    // USO 一次交出整批，不會只送一部分
    DWORD bytes_sent;
    bool ready_last = false;
    for (;;) {
      if (WSASendMsg((SOCKET) send_info.native_socket, &msg, 0, &bytes_sent, nullptr, nullptr) != SOCKET_ERROR) {
        return send_wait_e::sent;
      }
      if (WSAGetLastError() != WSAEWOULDBLOCK) {
        return send_wait_e::failed;
      }
      if (!wait_writable((SOCKET) send_info.native_socket, deadline, ready_last)) {
        return send_wait_e::timed_out;
      }
    }
  }

  // §PERF-1113（審查 05 第 1 項）：VR 多連線的送出執行緒用。一塊連續緩衝＋UDP_SEND_MSG_SIZE，系統照 packet_size 切成
  // 一個個資料報（線上的位元組和逐包送相同）。socket 是非阻塞的：緩衝滿時回 0，呼叫端自己決定重試到什麼時候。
  int send_uso_nonblocking(std::uintptr_t native_socket, const boost::asio::ip::address &target_address, uint16_t target_port, const char *data, size_t packet_size, size_t packet_count, int *err) {
    if (!data || packet_size == 0 || packet_count == 0) {
      if (err) {
        *err = WSAEINVAL;
      }
      return -1;
    }
    // §PERF-1113：USO 整批上限（65535 位元組、最多 64 段）；同時避免下面 packet_size * packet_count 或轉成 ULONG 時溢位。
    if (packet_count > 64 || packet_size > 65535 / packet_count) {
      if (err) {
        *err = WSAEINVAL;
      }
      return -1;
    }

    WSAMSG msg = {};
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (target_address.is_v6()) {
      taddr_v6 = to_sockaddr(target_address.to_v6(), target_port);
      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(target_address.to_v4(), target_port);
      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    WSABUF buf;
    buf.buf = (char *) data;
    buf.len = (ULONG) (packet_size * packet_count);
    msg.lpBuffers = &buf;
    msg.dwBufferCount = 1;
    msg.dwFlags = 0;

    char cmbuf[WSA_CMSG_SPACE(sizeof(DWORD))] = {};
    if (packet_count > 1) {
      msg.Control.buf = cmbuf;
      msg.Control.len = sizeof(cmbuf);
      auto cm = WSA_CMSG_FIRSTHDR(&msg);
      if (!cm) {
        if (err) {
          *err = WSAEINVAL;
        }
        return -1;
      }
      cm->cmsg_level = IPPROTO_UDP;
      cm->cmsg_type = UDP_SEND_MSG_SIZE;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(DWORD));
      *((DWORD *) WSA_CMSG_DATA(cm)) = (DWORD) packet_size;
      msg.Control.len = WSA_CMSG_SPACE(sizeof(DWORD));
    } else {
      msg.Control.buf = nullptr;
      msg.Control.len = 0;
    }

    DWORD bytes_sent = 0;
    if (WSASendMsg((SOCKET) native_socket, &msg, 0, &bytes_sent, nullptr, nullptr) != SOCKET_ERROR) {
      return 1;
    }
    const int e = WSAGetLastError();
    if (err) {
      *err = e;
    }
    return e == WSAEWOULDBLOCK ? 0 : -1;
  }

  // §PERF-1113-R2（A13）：送出失敗 log 的彙總狀態。每條送出執行緒各一份，不共用——
  // 音訊的 10022 和影像的 10051 混在一起就看不出是哪一條在失敗
  static thread_local send_fail_log_t send_fail_log;

  static send_wait_e send_msg(send_info_t &send_info, std::chrono::steady_clock::time_point deadline);

  bool send(send_info_t &send_info) {
    // 只送一次（阻塞 socket 照舊在系統裡等；非阻塞 socket 緩衝滿就照失敗處理、記 log）
    return send_msg(send_info, send_deadline::k_no_wait) == send_wait_e::sent;
  }

  send_wait_e send_until(send_info_t &send_info, std::chrono::steady_clock::time_point deadline) {
    return send_msg(send_info, deadline);
  }

  /// @param deadline k_no_wait＝只送一次（would_block 也當失敗、記 log）；其他＝would_block 時等到可寫或期限到（逾時不記 log）
  static send_wait_e send_msg(send_info_t &send_info, std::chrono::steady_clock::time_point deadline) {
    WSAMSG msg;

    // Convert the target address into a SOCKADDR
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    WSABUF bufs[2];
    DWORD bufcount = 0;
    if (send_info.header) {
      bufs[bufcount].buf = (char *) send_info.header;
      bufs[bufcount].len = send_info.header_size;
      bufcount++;
    }
    bufs[bufcount].buf = (char *) send_info.payload;
    bufs[bufcount].len = send_info.payload_size;
    bufcount++;

    msg.lpBuffers = bufs;
    msg.dwBufferCount = bufcount;
    msg.dwFlags = 0;

    char cmbuf[std::max(WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)), WSA_CMSG_SPACE(sizeof(IN_PKTINFO)))] = {};
    ULONG cmbuflen = 0;

    msg.Control.buf = cmbuf;
    msg.Control.len = sizeof(cmbuf);

    auto cm = WSA_CMSG_FIRSTHDR(&msg);
    if (!cm) {
      return send_wait_e::failed;
    }
    if (send_info.source_address.is_v6()) {
      IN6_PKTINFO pktInfo;

      SOCKADDR_IN6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IPV6;
      cm->cmsg_type = IPV6_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    } else {
      IN_PKTINFO pktInfo;

      SOCKADDR_IN saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_addr = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IP;
      cm->cmsg_type = IP_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    }

    msg.Control.len = cmbuflen;

    DWORD bytes_sent;
    bool ready_last = false;
    while (WSASendMsg((SOCKET) send_info.native_socket, &msg, 0, &bytes_sent, nullptr, nullptr) == SOCKET_ERROR) {
      auto winerr = WSAGetLastError();  // 失敗後第一件事就取：下面取時間、動 thread_local 都可能改掉它
      // §VIDEO-SEND-DEADLINE：有期限的送出在緩衝滿時等；期限到就回 timed_out（呼叫端自己記，這裡不算失敗）
      if (winerr == WSAEWOULDBLOCK && deadline != send_deadline::k_no_wait) {
        if (wait_writable((SOCKET) send_info.native_socket, deadline, ready_last)) {
          continue;
        }
        return send_wait_e::timed_out;
      }
      // §PERF-1113-R2（A13）：路徑斷掉時每一包都會走到這裡（實測每秒約 1.6 萬行），改成每個錯誤碼每秒最多一行
      std::uint32_t repeated = 0;
      switch (send_fail_log.on_fail(winerr, repeated)) {
        case send_fail_log_t::action_e::first:
          BOOST_LOG(warning) << "WSASendMsg() failed: "sv << winerr;
          break;
        case send_fail_log_t::action_e::repeated:
          BOOST_LOG(warning) << "WSASendMsg() failed: "sv << winerr << " (repeated "sv << repeated << " times since the last line)"sv;
          break;
        case send_fail_log_t::action_e::none:
          break;
      }
      return send_wait_e::failed;
    }

    if (std::uint32_t unlogged = 0; send_fail_log.on_ok(unlogged)) {
      BOOST_LOG(info) << "WSASendMsg() is working again on this thread ("sv << unlogged << " more failures since the last line)"sv;
    }

    return send_wait_e::sent;
  }

  bool send_nowait(send_info_t &send_info) {
    // §AUDIO-NOWAIT：WSASendMsg 沒有逐次不等的旗標；呼叫端已把 socket 設成非阻塞，送出緩衝滿時回 WSAEWOULDBLOCK
    return send(send_info);
  }

  class qos_t: public deinit_t {
  public:
    qos_t(QOS_FLOWID flow_id):
        flow_id(flow_id) {
    }

    virtual ~qos_t() {
      if (!fn_QOSRemoveSocketFromFlow(qos_handle, (SOCKET) nullptr, flow_id, 0)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "QOSRemoveSocketFromFlow() failed: "sv << winerr;
      }
    }

  private:
    QOS_FLOWID flow_id;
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
    SOCKADDR_IN saddr_v4;
    SOCKADDR_IN6 saddr_v6;
    PSOCKADDR dest_addr;
    bool using_connect_hack = false;

    // Windows doesn't support any concept of traffic priority without DSCP tagging
    if (!dscp_tagging) {
      return nullptr;
    }

    static std::once_flag load_qwave_once_flag;
    std::call_once(load_qwave_once_flag, []() {
      // qWAVE is not installed by default on Windows Server, so we load it dynamically
      HMODULE qwave = LoadLibraryExA("qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!qwave) {
        BOOST_LOG(debug) << "qwave.dll is not available on this OS"sv;
        return;
      }

      fn_QOSCreateHandle = (decltype(fn_QOSCreateHandle)) GetProcAddress(qwave, "QOSCreateHandle");
      fn_QOSAddSocketToFlow = (decltype(fn_QOSAddSocketToFlow)) GetProcAddress(qwave, "QOSAddSocketToFlow");
      fn_QOSRemoveSocketFromFlow = (decltype(fn_QOSRemoveSocketFromFlow)) GetProcAddress(qwave, "QOSRemoveSocketFromFlow");

      if (!fn_QOSCreateHandle || !fn_QOSAddSocketToFlow || !fn_QOSRemoveSocketFromFlow) {
        BOOST_LOG(error) << "qwave.dll is missing exports?"sv;

        fn_QOSCreateHandle = nullptr;
        fn_QOSAddSocketToFlow = nullptr;
        fn_QOSRemoveSocketFromFlow = nullptr;

        FreeLibrary(qwave);
        return;
      }

      QOS_VERSION qos_version {1, 0};
      if (!fn_QOSCreateHandle(&qos_version, &qos_handle)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "QOSCreateHandle() failed: "sv << winerr;
        return;
      }
    });

    // If qWAVE is unavailable, just return
    if (!fn_QOSAddSocketToFlow || !qos_handle) {
      return nullptr;
    }

    auto disconnect_fg = util::fail_guard([&]() {
      if (using_connect_hack) {
        SOCKADDR_IN6 empty = {};
        empty.sin6_family = AF_INET6;
        if (connect((SOCKET) native_socket, (PSOCKADDR) &empty, sizeof(empty)) < 0) {
          auto wsaerr = WSAGetLastError();
          BOOST_LOG(error) << "qWAVE dual-stack workaround failed: "sv << wsaerr;
        }
      }
    });

    if (address.is_v6()) {
      auto address_v6 = address.to_v6();

      saddr_v6 = to_sockaddr(address_v6, port);
      dest_addr = (PSOCKADDR) &saddr_v6;

      // qWAVE doesn't properly support IPv4-mapped IPv6 addresses, nor does it
      // correctly support IPv4 addresses on a dual-stack socket (despite MSDN's
      // claims to the contrary). To get proper QoS tagging when hosting in dual
      // stack mode, we will temporarily connect() the socket to allow qWAVE to
      // successfully initialize a flow, then disconnect it again so WSASendMsg()
      // works later on.
      if (address_v6.is_v4_mapped()) {
        if (connect((SOCKET) native_socket, (PSOCKADDR) &saddr_v6, sizeof(saddr_v6)) < 0) {
          auto wsaerr = WSAGetLastError();
          BOOST_LOG(error) << "qWAVE dual-stack workaround failed: "sv << wsaerr;
        } else {
          BOOST_LOG(debug) << "Using qWAVE connect() workaround for QoS tagging"sv;
          using_connect_hack = true;
          dest_addr = nullptr;
        }
      }
    } else {
      saddr_v4 = to_sockaddr(address.to_v4(), port);
      dest_addr = (PSOCKADDR) &saddr_v4;
    }

    QOS_TRAFFIC_TYPE traffic_type;
    switch (data_type) {
      case qos_data_type_e::audio:
        traffic_type = QOSTrafficTypeVoice;
        break;
      case qos_data_type_e::video:
        traffic_type = QOSTrafficTypeAudioVideo;
        break;
      default:
        BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
        return nullptr;
    }

    QOS_FLOWID flow_id = 0;
    if (!fn_QOSAddSocketToFlow(qos_handle, (SOCKET) native_socket, dest_addr, traffic_type, QOS_NON_ADAPTIVE_FLOW, &flow_id)) {
      auto winerr = GetLastError();
      BOOST_LOG(warning) << "QOSAddSocketToFlow() failed: "sv << winerr;
      return nullptr;
    }

    return std::make_unique<qos_t>(flow_id);
  }

  int64_t qpc_counter() {
    LARGE_INTEGER performance_counter;
    if (QueryPerformanceCounter(&performance_counter)) {
      return performance_counter.QuadPart;
    }
    return 0;
  }

  int64_t qpc_frequency() {
    // QPF 在開機後固定不變；函式區域 static 的初始化是執行緒安全的，只查一次。
    static const int64_t frequency = []() -> int64_t {
      LARGE_INTEGER f;
      f.QuadPart = 0;
      if (!QueryPerformanceFrequency(&f)) {
        return 0;
      }
      return f.QuadPart;
    }();
    return frequency;
  }

  int64_t qpc_ticks_to_ns(int64_t ticks) {
    const int64_t f = qpc_frequency();
    if (f <= 0) {
      return 0;
    }
    // 整數公式：整秒部分與餘數分開換算。|ticks % f| < f，所以 (ticks % f) * 1e9 在 f < 9.2e9 時不溢位，
    // 餘數項結果 < 1e9。整秒部分超過 max_sec（約 292 年）就對稱飽和到 ±INT64_MAX：
    // 上限先扣一秒，sec * 1e9 ≤ INT64_MAX − 1.85e9，再加上餘數項也不會溢位。
    // 用 −INT64_MAX 而不是 INT64_MIN，保持 f(−t) == −f(t)，呼叫端取負號也不會溢位。
    // 向 0 截斷的除法讓負值與正值對稱。
    constexpr int64_t ns_per_s = std::nano::den;
    constexpr int64_t max_ns = std::numeric_limits<int64_t>::max();
    constexpr int64_t max_sec = max_ns / ns_per_s - 1;  // 9223372035
    const int64_t sec = ticks / f;
    if (sec > max_sec) {
      return max_ns;
    }
    if (sec < -max_sec) {
      return -max_ns;
    }
    return sec * ns_per_s + (ticks % f) * ns_per_s / f;
  }

  int64_t qpc_from_100ns(int64_t t100ns) {
    const int64_t f = qpc_frequency();
    if (f <= 0) {
      return 0;
    }
    // 100 ns 單位 → 秒是 1e7；公式同 qpc_ticks_to_ns（f == 1e7 時，未飽和的範圍內結果恰好等於輸入）。
    // 同樣對稱飽和：sec ≤ INT64_MAX / f − 1 時 sec * f ≤ INT64_MAX − f，加上餘數項（< f）不溢位；
    // 餘數項 (t % 1e7) * f 在 f < 9.2e11 時不溢位。輸入是 OS 給的 WGC 時間，飽和只是補強。
    constexpr int64_t units_per_s = 10'000'000;
    constexpr int64_t max_ticks = std::numeric_limits<int64_t>::max();
    const int64_t max_sec = max_ticks / f - 1;
    const int64_t sec = t100ns / units_per_s;
    if (sec > max_sec) {
      return max_ticks;
    }
    if (sec < -max_sec) {
      return -max_ticks;
    }
    return sec * f + (t100ns % units_per_s) * f / units_per_s;
  }

  std::chrono::nanoseconds qpc_time_difference(int64_t performance_counter1, int64_t performance_counter2) {
    // M1b S1-01（K9）：舊版是 Δtick * frequency / 1e9（方向反了，10 MHz 時小 10⁴ 倍）。
    // 以 unsigned 相減（模 2^64）再轉回 int64：兩個正常 QPC 值的結果與有號相減相同。
    // 減法不會有號溢位，qpc_ticks_to_ns 再對乘法與加法做飽和，所以整條路徑對任何輸入
    // （例如 VR driver 寫進 shm、不可信的值）都沒有有號溢位的 UB；極端輸入得到 ±INT64_MAX ns
    // 或回繞後的差值（數值無意義）。呼叫端做 `steady_now - age` 之前仍要自己檢查範圍（§B.8 第 5 條）。
    const auto delta = static_cast<int64_t>(static_cast<uint64_t>(performance_counter1) - static_cast<uint64_t>(performance_counter2));
    return std::chrono::nanoseconds(qpc_ticks_to_ns(delta));
  }

  int64_t vr_clock_ticks() {
    // VipleStream 2.0 §VR（M1b S1-01／S1-12）：Windows 的 VR 時鐘就是 QPC，與 driver 寫進 shm 的
    // present_qpc／submit_qpc 同一個時基（QPC 在同一次開機中對所有行程、所有 session 一致）。
    return qpc_counter();
  }

  int64_t vr_clock_frequency() {
    return qpc_frequency();
  }

  std::string get_host_name() {
    WCHAR hostname[256];
    if (GetHostNameW(hostname, ARRAYSIZE(hostname)) == SOCKET_ERROR) {
      BOOST_LOG(error) << "GetHostNameW() failed: "sv << WSAGetLastError();
      return "VipleStream"s;
    }
    return utf_utils::to_utf8(hostname);
  }

  class win32_high_precision_timer: public high_precision_timer {
  public:
    win32_high_precision_timer() {
      // Use CREATE_WAITABLE_TIMER_HIGH_RESOLUTION if supported (Windows 10 1809+)
      timer = CreateWaitableTimerEx(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!timer) {
        timer = CreateWaitableTimerEx(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!timer) {
          BOOST_LOG(error) << "Unable to create high_precision_timer, CreateWaitableTimerEx() failed: " << GetLastError();
        }
      }
    }

    ~win32_high_precision_timer() {
      if (timer) {
        CloseHandle(timer);
      }
    }

    void sleep_for(const std::chrono::nanoseconds &duration) override {
      if (!timer) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with uninitialized timer";
        return;
      }
      if (duration < 0s) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with negative duration";
        return;
      }
      if (duration > 5s) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with unexpectedly large duration (>5s)";
        return;
      }

      LARGE_INTEGER due_time;
      due_time.QuadPart = duration.count() / -100;
      SetWaitableTimer(timer, &due_time, 0, nullptr, nullptr, false);
      WaitForSingleObject(timer, INFINITE);
    }

    operator bool() override {
      return timer != nullptr;
    }

  private:
    HANDLE timer = nullptr;
  };

  void short_sleep(std::chrono::milliseconds duration) {
    ::Sleep(static_cast<DWORD>(std::max<int64_t>(0, duration.count())));
  }

  std::unique_ptr<high_precision_timer> create_high_precision_timer() {
    return std::make_unique<win32_high_precision_timer>();
  }

  bool getFileVersionInfo(const std::filesystem::path &file_path, std::string &version_str) {
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(file_path.wstring().c_str(), &handle);
    if (size == 0) {
      return false;
    }

    std::vector<BYTE> buffer(size);
    if (!GetFileVersionInfoW(file_path.wstring().c_str(), handle, size, buffer.data())) {
      return false;
    }

    VS_FIXEDFILEINFO *file_info = nullptr;
    if (UINT file_info_size = 0; !VerQueryValueW(buffer.data(), L"\\", (LPVOID *) &file_info, &file_info_size) || !file_info) {
      return false;
    }

    DWORD major = HIWORD(file_info->dwFileVersionMS);
    DWORD minor = LOWORD(file_info->dwFileVersionMS);
    DWORD build = HIWORD(file_info->dwFileVersionLS);
    DWORD revision = LOWORD(file_info->dwFileVersionLS);

    version_str = std::format("{}.{}.{}.{}", major, minor, build, revision);

    return true;
  }

  // §VR-HOTSPOT-WATCHDOG（2026-10-31）：連頭盔熱點的網卡在串流中斷線就重啟它（有門檻、有上限）。
  // 10-31 實測：host 的 USB 無線網卡串流中離開熱點後，每 5 s 自動重連都回「無法使用指定的網路」、收發計數停在 0，
  // 整場只剩家用 Wi-Fi；Restart-NetAdapter 後 20 s 內連回。這裡做同一件事（停用再啟用驅動），但：
  //   - 只在 VR 串流進行中（vr_hotspot_keepalive 最近 25 s 有呼叫）才監看，關頭盔、串流結束都不動作；
  //   - 斷線連續 kDownNs 才動手，每場最多 vr_hotspot_restart_max 次、間隔至少 kGapNs；
  //   - 用完次數就停手並記一行要人重插：USB 裝置連續軟體重置可能卡成 Port Reset Failed，越重置越糟。
  namespace hotspot_wd {
    using clock = std::chrono::steady_clock;
    constexpr auto kPoll = std::chrono::seconds(5);
    constexpr auto kAlive = std::chrono::seconds(25);
    constexpr auto kDown = std::chrono::seconds(30);
    constexpr auto kGap = std::chrono::minutes(2);
    // §VR-HOTSPOT-RXSTALL（2026-11-09）：網卡顯示「已連線」、但只送不收。11-09 頭盔實測：網路測試暫停再接回頭盔的家用 Wi-Fi 之後，
    // host 的 Wi-Fi 2 一直是 Up、收到的計數完全不動（記憶 reference_host_dongle_rx_wedge：Realtek 8832CU 接收卡住），
    // 多連線的轉接器那條一直 unconfirmed，之後整場只剩家用 Wi-Fi、開場就卡。斷線看門狗只看連線狀態，抓不到
    constexpr auto kRxStall = std::chrono::seconds(20);
    constexpr ULONG64 kRxStallMinSent = 20;  // 這段時間至少送出這麼多封包（多連線的探測、ping）才算「只送不收」
    // §VR-HOTSPOT-FASTJOIN（2026-11-16）：頭盔在串流開始時才把熱點開起來（§FRAME-HOTSPOT-AUTO），約 3 秒後熱點才出現。
    // 熱點資訊一到就發的那一次 WlanConnect 這時一定落空，之後只剩 Windows 自己的自動連線，實測要 20～30 秒才連上
    // （11-16 四場：20、25、30、30 秒），這段時間只有家用 Wi-Fi 一條路徑。arm 之後的 kFastJoin 內、網卡是「未連線」時
    // 每 kFastRetry 主動再連一次（隱藏的 SSID 靠設定檔的 nonBroadcast 探測），輪詢也縮短到 kFastPoll。
    constexpr auto kFastJoin = std::chrono::seconds(40);
    constexpr auto kFastRetry = std::chrono::seconds(2);
    constexpr auto kFastPoll = std::chrono::milliseconds(500);
    constexpr auto kFastRestart = std::chrono::seconds(12);  // §VR-HOTSPOT-RESTART-EARLY
    // §VR-HOTSPOT-YIELD（2026-11-16）：host 上的 Steam 開著時，它自己一直用暫時設定檔連這張網卡（每 4～6 秒一次，
    // 沒有場次時也在跑），而且看到不是它發起的連線就中斷：實測我們連上 0.6 秒後被斷、再連再被斷，最後是它自己連上
    // （「連上約 5 秒後斷開又接回」就是這個）；兩邊的嘗試還會互相擋住，連上的時間從 6 秒到 20 多秒不等。
    // 我們不開串流、手動開熱點的六次與把 vr_hotspot_autoconnect 關掉的三場：只有它在連時 4～14 秒連上、一次都沒斷。
    // 所以這張網卡上看到別人發起的連線（設定檔名稱不是我們的）就退讓，只在沒有別人時才照 FASTJOIN 自己連。
    // arm 之後先只聽 kHold（熱點約 3 秒後才出現，這段本來就連不上）；上一場看過別人時聽 kHoldKnown（它的一輪最長約 10 秒）。
    // 退讓中超過 kRivalQuiet 沒再看到它的動作＝它不在了，回到自己連。
    constexpr auto kHold = std::chrono::seconds(3);
    constexpr auto kHoldKnown = std::chrono::seconds(11);
    constexpr auto kRivalQuiet = std::chrono::seconds(15);
    // §VR-HOTSPOT-PROFILE（2026-11-17）：設定檔的名稱＝熱點的 SSID、connectionMode=manual（以前是 "VipleStream-Frame"、auto）。
    // host 的 Steam 用 SSID 當名稱認這張網卡上的連線（它的紀錄在 Steam 的 logs/remote_connections.txt）：名稱不對就每秒記 4 行
    // "Incorrect profile connected (VipleStream-Frame) expected (<SSID>)"，把我們的連線切掉自己重連；那條連線若是在它沒看到
    // 斷線的情況下結束，它還會停在那個狀態、完全不再發起連線（11-17 實測三小時），直到下一場或重啟 Steam。
    // 名稱改成 SSID 之後實測：我們連上，它記 "Connect event"、替網卡開 VR 模式（RTK_VRFeatureConfig(1)），不切、不卡。
    // 改 manual：Windows 不再背著 Steam 用這份設定檔自動連；斷線後沒有別人在連時由看門狗自己重連（kDownRetry）。
    // 別人（Steam）的連線用的是暫時設定檔，改用連線模式分辨（名稱現在一樣）。
    constexpr wchar_t kLegacyProfile[] = L"VipleStream-Frame";
    constexpr auto kDownRetry = std::chrono::seconds(5);
    std::atomic<std::int64_t> rival_last_ms {0};  // 最後一次看到別人（同名）照舊退讓對象的時刻（steady_clock 毫秒；0＝沒看過）
    // §VR-HOTSPOT-OTHER-SSID（實測）：host 的 Steam 有時讀不到網卡序號，每約 43 秒用暫時設定檔連一個和頭盔熱點
    // 不同名稱的 SSID，約 2 秒後自己失敗，卻先切掉我們已經連好的連線；照舊的退讓會讓它每次都佔住 15 秒以上，
    // 整段只剩家用 Wi-Fi 一條路。所以 on_acm 用通知裡的 dot11Ssid 和這一輪 arm 的 SSID 比對：同名（或空白＝
    // 不知道）照舊更新 rival_last_ms 退讓；不同名只記進下面的 tracker、不更新 rival_last_ms，它失敗後看門狗
    // 立刻接回，不等 kRivalQuiet、也不等 kDownRetry。它若用不同名稱成功連上（使用者把這張卡連去別的網路，
    // 同樣在成功那一刻更新 rival_last_ms）就照舊退讓，絕對不搶回來。判斷都在純邏輯標頭
    // vr_hotspot_rival_logic.h，時間窗（等它結束最多 4 秒等）定義在那裡。tracker 與 wake_gen 由 mtx 保護：
    // on_acm 在 wlansvc 的執行緒上跑，只在持鎖時比對 SSID 與更新 tracker（短操作，不呼叫 WlanXxx），
    // 放鎖後才 notify 把看門狗從平常 5 秒輪詢中提早叫醒。
    hotspot_rival::tracker_t diff_tracker {};
    std::condition_variable wake_cv;
    std::uint64_t wake_gen = 0;  // on_acm／arm 更新上面的狀態時加一，看門狗醒來與等待以這個比對

    // §HOTSPOT-ADAPT（2026-11-20，設計 temp/specs/2026-11-20/hotspot_adaptive.md 的 host 端、不動 wire 的部分）：
    //   - 快速加入（arm 後先聽、退讓、每 kFastRetry 連一次、kFastRestart 提早重啟）一項都不改；
    //   - arm 後滿 kVerdict（上一場看過別人在連時 kVerdictKnown）、這一輪從沒連上過、看到的連線失敗至少 kVerdictMinFails 次、
    //     提早重啟做過（或做不了）而且重啟後已經等了 kVerdictAfterRestart、這時沒有別人在連 → 判定連不上，
    //     重試改成 15 → 30 → 60 秒（之後維持 60 秒）。條件不成立就照舊快速加入到 kFastJoin，之後 5 → 10 → 20 → 40 → 60 秒；
    //   - 這一輪從沒連上過就不為它重啟網卡（提早重啟那一次除外）。以前把「快速加入沒成功」當成斷線，每場多重啟一次；
    //   - 連上過、後來斷線：照舊每 kDownRetry 重連、照舊重啟。記了放棄之後改成每 kGaveUpRetry（以前重連排在
    //     次數上限的檢查之前，記了放棄仍然每 5 秒連一次）；
    //   - on_acm 收到的失敗原因碼留下來（以前丟掉），判定時印一行；之後 wire 回報（HOTSPOT_STATUS）要用。
    constexpr auto kVerdict = std::chrono::seconds(22);
    constexpr auto kVerdictKnown = std::chrono::seconds(30);
    constexpr auto kVerdictAfterRestart = std::chrono::seconds(8);  // 重啟後實測 6 秒連上，留 2 秒
    constexpr std::uint32_t kVerdictMinFails = 4;
    // §HOTSPOT-VERDICT-AFTER-RESTART（2026-11-20 審查）：提早重啟之後，判定只看「介面回來之後」的證據。
    // 原本 kVerdictAfterRestart 從 restart_adapter 返回起算、失敗次數整輪累計：介面查不到十幾秒才回來時，
    // 回來的第一輪就同時滿足（時間到了、重啟前的失敗已經夠多），重啟後一次都還沒連就判定連不上，頭盔跟著關熱點
    // （11-20 14:48 的實例：提早重啟後 host 其實在第 33 秒自己連上了）。現在提早重啟做過時要另外成立：
    //   - 介面回來（重啟後第一次查得到）已經滿 kVerdictAfterRestart；
    //   - 回來之後我們自己至少發過一次連線；
    //   - 回來之後新增的失敗至少 kVerdictMinFailsAfterRestart 次；
    //   - 這時網卡是「未連線、也沒有正在連」（正在關聯或驗證＝可能就要連上了，不判）。
    // 介面重啟後沒有消失過（開發機實測）時，回來的時刻≈重啟返回的時刻，判定仍在第 22 秒前後。
    constexpr std::uint32_t kVerdictMinFailsAfterRestart = 2;
    // §HOTSPOT-VERDICT-LATE（2026-11-20 第二輪審查 C03）：判定只寫在快速加入裡，快速加入在 arm 後 kFastJoin 結束。介面在提早重啟後
    // 查不到十幾秒才回來時（重啟在第 12 秒、回來在第 3x 秒），「回來後滿 kVerdictAfterRestart＋回來後至少 2 次失敗」在期限內湊不齊，
    // 之後的慢速重試又不判定，整輪停在 TRYING|RESTARTED，頭盔要等滿 75 秒（kJoinWaitMaxS）才關熱點。
    // 所以提早重啟做過、介面已經回來時，快速加入的期限延到「回來＋kVerdictAfterRestart＋kVerdictEvidence」，但不超過 arm 後
    // kFastJoinMaxAfterRestart（判定最晚在第 60 秒，頭盔第 75 秒才關，留 15 秒給回報）。介面沒有消失過時回來≈重啟返回（第 13 秒），
    // 延後的期限早於 kFastJoin，行為不變。沒有改成在慢速重試裡判定：慢速時輪詢是 kPoll（5 秒）、重連是 5／10 秒，
    // 湊滿回來後 2 次失敗要到第 57～62 秒，而且時間不固定；快速加入每 kFastRetry 連一次，回來後第 8 秒就判得出來。
    constexpr auto kVerdictEvidence = std::chrono::seconds(10);
    constexpr auto kFastJoinMaxAfterRestart = std::chrono::seconds(60);
    constexpr auto kGaveUpRetry = std::chrono::seconds(60);
    // §VR-HOTSPOT-IDLESTALL（2026-11-20）：連著、收送計數都不動（11-09 有一次是這樣，手動重啟網卡才恢復）。
    // 閒置時本來就可能兩邊都沒有流量，所以不能只看計數：收到的計數 kRxStall 沒動、送出的也沒到 kRxStallMinSent 時，
    // 自己對熱點那一端（DHCP 伺服器，沒有就用閘道）發 ARP。有回應＝通的，重新起算；連續 kIdleProbeFails 次都沒有回應
    // （間隔至少一輪輪詢，合計約 20 秒以上；頭盔熱點被家用 Wi-Fi 搶走無線電最長量到 16 秒）才照接收卡住處理。
    constexpr int kIdleProbeFails = 4;
    // 連線失敗的統計（on_acm 寫、看門狗讀；arm 時歸零）。只放數字，不放 SSID、BSSID
    std::atomic<std::uint32_t> fail_completes {0};  // connection_complete 帶失敗原因的次數
    std::atomic<std::uint32_t> fail_attempts {0};  // connection_attempt_fail 的次數
    std::atomic<std::uint32_t> last_fail_reason {0};  // 最後一次失敗的 WLAN_REASON_CODE；0＝沒有
    std::atomic<bool> fail_assoc {false};  // 有失敗是走到關聯或驗證階段之後才發生的（＝看得到熱點）

    // 原因碼的含義（只給 log 用）。數值以 wlanapi.h 為準
    const char *reason_name(DWORD r) {
      switch (r) {
        case WLAN_REASON_CODE_SUCCESS: return "none";
        case WLAN_REASON_CODE_UNKNOWN: return "unknown";
        case WLAN_REASON_CODE_NETWORK_NOT_COMPATIBLE: return "network not compatible";
        case WLAN_REASON_CODE_PROFILE_NOT_COMPATIBLE: return "profile not compatible";
        case WLAN_REASON_CODE_NOT_VISIBLE: return "network not visible";
        case WLAN_REASON_CODE_IN_FAILED_LIST: return "network in the failed list";
        case WLAN_REASON_CODE_IN_BLOCKED_LIST: return "network in the blocked list";
        case WLAN_REASON_CODE_CONNECT_CALL_FAIL: return "connect call failed";
        case WLAN_REASON_CODE_SCAN_CALL_FAIL: return "scan call failed";
        case WLAN_REASON_CODE_NETWORK_NOT_AVAILABLE: return "network not available (not in range)";
        case WLAN_REASON_CODE_PROFILE_CHANGED_OR_DELETED: return "profile changed or deleted";
        case WLAN_REASON_CODE_KEY_MISMATCH: return "key mismatch";
        case WLAN_REASON_CODE_USER_CANCELLED: return "cancelled";
        case WLAN_REASON_CODE_ASSOCIATION_FAILURE: return "association failure";
        case WLAN_REASON_CODE_ASSOCIATION_TIMEOUT: return "association timeout";
        case WLAN_REASON_CODE_SECURITY_FAILURE: return "security failure";
        case WLAN_REASON_CODE_SECURITY_TIMEOUT: return "security timeout";
        case WLAN_REASON_CODE_DRIVER_DISCONNECTED: return "driver disconnected";
        case WLAN_REASON_CODE_DRIVER_OPERATION_FAILURE: return "driver operation failure";
        case WLAN_REASON_CODE_IHV_NOT_AVAILABLE: return "interface not available";
        case WLAN_REASON_CODE_INTERNAL_FAILURE: return "internal failure";
        case WLAN_REASON_CODE_MSMSEC_CANCELLED: return "security cancelled";
        case WLAN_REASON_CODE_MSMSEC_PSK_MISMATCH_SUSPECTED: return "key mismatch suspected";
        default: break;
      }
      if (r >= WLAN_REASON_CODE_AC_BASE && r <= WLAN_REASON_CODE_AC_END) {
        return "other (before association)";
      }
      if (r >= WLAN_REASON_CODE_MSM_BASE && r <= WLAN_REASON_CODE_MSM_END) {
        return "other (association)";
      }
      if (r >= WLAN_REASON_CODE_MSMSEC_BASE && r <= WLAN_REASON_CODE_MSMSEC_END) {
        return "other (security)";
      }
      return "other";
    }

    std::string reason_text(DWORD r) {
      return std::format("0x{:x} {}", static_cast<std::uint32_t>(r), reason_name(r));
    }

    // 「看得到熱點、但連不上」的判斷。fail_assoc 從 arm 起只會由 false 變 true，而且不分是誰發起的連線：
    // 提早重啟網卡、或網卡原本連著的別的網路斷開，都會留下關聯階段的原因碼（例如 driver disconnected），
    // 之後每一次都是「不在範圍內」也還是 1（實測：原因碼 0x2800b，判定卻印 hotspot seen）。
    // 所以以最後一次的原因碼為準：它屬於關聯之前的那一類（AC 區段：not available、not visible 等）就是找不到熱點。
    bool hotspot_seen() {
      const DWORD last = last_fail_reason.load();
      if (last >= WLAN_REASON_CODE_AC_BASE && last <= WLAN_REASON_CODE_AC_END) {
        return false;
      }
      return fail_assoc.load();
    }

    // 判定之後（verdict）或快速加入逾時之後（沒判定），從沒連上過的慢速重試：做過 n 次之後，下一次之前要等多久
    std::chrono::seconds slow_interval(bool verdict, int n) {
      static const int kAfterVerdict[] = {15, 30, 60};
      static const int kNoVerdict[] = {5, 10, 20, 40, 60};
      const int *tbl = verdict ? kAfterVerdict : kNoVerdict;
      const int len = verdict ? 3 : 5;
      return std::chrono::seconds(tbl[std::clamp(n, 0, len - 1)]);
    }

    std::mutex mtx;
    GUID guid {};
    std::string want_ssid;  // §REVIEW-1111：arm 時記住的熱點 SSID
    bool armed = false;
    // §HOTSPOT-SESSION-END（2026-11-22）：這次 arm 之後，看門狗有沒有看過「已連上這個熱點」（query_state 回 1，
    // 或 arm 當下網卡已經在熱點上）。只在 mtx 下讀寫。arm() 重新起算；note_joined() 在對得上這次 armed_at 時設 true。
    // 場次結束：已 arm 且這面旗標仍是 false 才停掉重試與看門狗；true 的留給跨場延續。
    bool ever_joined = false;
    // arm() 成功時的世代。vr_hotspot_expect 會把 req_gen 往前推、但不會重 arm，
    // 所以 req_gen == gen 且 armed 仍可能是上一輪。只有 armed_gen == gen 才是「這一則已經 arm」。
    std::uint32_t armed_gen = 0;
    bool running = false;
    clock::time_point alive_until {};
    clock::time_point armed_at {};  // §VR-HOTSPOT-FASTJOIN
    int restarts = 0;
    bool gave_up = false;

    // §HOTSPOT-ADAPT 第 3 步：給 wire 回報（S2C HOTSPOT_STATUS）的狀態快照。pub_* 由 mtx 保護。
    // 只在狀態或旗標改變時加序號（stream.cpp 的控制執行緒比序號，變了才送）；fresh＝新的一輪有了第一個結果
    // （arm、挑不到介面、回答查詢），一定加序號。pub_hold：場次收到新的熱點資訊（vr_hotspot_expect）或頭盔說熱點
    // 關了（vr_hotspot_stop）之後，上一輪還在跑的看門狗不可以再改快照，否則新的場次會收到上一輪的判定。
    std::uint32_t pub_seq = 0;
    std::uint8_t pub_state = 0;
    std::uint8_t pub_flags = 0;
    bool pub_hold = false;
    clock::time_point pub_at {};  // 這一輪的起點
    std::atomic<std::uint32_t> pub_attempts {0};  // 這一輪我們自己發起的連線次數（不加序號，重送時順便帶）
    // §HOTSPOT-REQ-GEN（2026-11-20 第三輪審查）：熱點請求的世代號，取代原本只在 CLOSED 時加一的 stop_gen。由 mtx 保護。
    //   req_gen：每一則 INFO／QUERY 加一（vr_hotspot_expect，在交給背景執行緒之前）；
    //   closed_gen：這個世代已經有了不是 INFO 的答案——頭盔說熱點關了（vr_hotspot_stop）、回答了查詢（vr_hotspot_query），
    //   或場次沒送 CLOSED 就結束（vr_hotspot_cancel_pending）。
    // vr_hotspot_connect 使用排程當下傳入的世代，之後「req_gen 變了，或 closed_gen 等於它」＝過期：不寫快照、不 arm。
    // 原本只認 stop_gen：排在佇列裡或還在等介面的舊 INFO，在下一場的 QUERY 之後才做完時，照樣用舊的 SSID arm 看門狗、
    // 把快照從 READY 改成 TRYING（失敗時則用 NO_ADAPTER 蓋掉 READY）；比對又在鎖外，CLOSED 夾在比對與 arm 之間也擋不住。
    // QUERY 標 closed_gen 是因為舊的 INFO 可能還在等介面：只靠「進來才讀 req_gen」會讀到查詢的世代。
    // 審查 11-21：世代在排程當下就定下來、傳進 query／connect，函式內不再重讀 req_gen。
    // 重讀會讓晚一步才執行的查詢把後到的 INFO 的世代寫進 closed_gen，或讓舊的 INFO 冒用新世代。
    std::uint32_t req_gen = 0;
    std::uint32_t closed_gen = ~0u;
    // §HOTSPOT-STATUS-ROUND（第三輪審查）：快照的 attempts／restarts／reason 只在看門狗那一輪（arm 之後）有意義。
    // 沒走到 arm 的結果（回答查詢、挑不到介面、設定檔建不起來）改報 0（reason 用 pub_reason），
    // 不帶上一輪留下的計數；被收掉的舊看門狗收工前寫進計數器的值也一併遮掉
    bool pub_counters = false;
    std::uint32_t pub_reason = 0;

    bool stale_locked(std::uint32_t gen) {
      return req_gen != gen || closed_gen == gen;
    }

    void publish_locked(int state, int flags, bool fresh) {
      if (fresh) {
        pub_hold = false;
        pub_at = clock::now();
      } else if (pub_hold || (state == pub_state && flags == pub_flags)) {
        return;
      }
      pub_state = static_cast<std::uint8_t>(state);
      pub_flags = static_cast<std::uint8_t>(flags);
      ++pub_seq;
    }

    // §HOTSPOT-SUPERSEDE（2026-11-20 審查）：新的一輪沒有走到 arm()（挑不到介面、設定檔建不起來、只是查詢）時，
    // 以 fresh 寫入結果，同時解除上一輪。原本只寫快照：fresh 會把 pub_hold 清掉，而 armed、armed_at、alive_until
    // 都沒動，上一輪還活著的看門狗（連開兩場、同一場重送熱點資訊）繼續被 keepalive 續命、照舊對舊的介面重連與重啟，
    // 它的 TRYING／LEFT／GAVE_UP 還會蓋掉這裡剛寫的結果。所以和 vr_hotspot_stop 一樣：不再續命、下一輪醒來就收工，
    // 並把 pub_hold 設回去——收工前（最慢 kPoll）它不可以再改快照；下一次 fresh 發佈（arm、查詢）自然解除。
    // §HOTSPOT-REQ-GEN：gen＝這一則請求進來時的 req_gen。過期（connect：stale_locked；查詢：req_gen 變了——查詢自己標了
    // closed_gen，所以不看它）就什麼都不寫、不收掉任何東西，回 false。reason 只給沒走到 arm 的結果用（見 pub_reason）。
    // *was_running＝上一輪是不是還在跑。不可拿著 mtx 呼叫
    bool publish_and_supersede(int state, std::uint32_t gen, bool is_query, std::uint32_t reason, bool *was_running) {
      std::lock_guard lk(mtx);
      *was_running = false;
      if (is_query ? req_gen != gen : stale_locked(gen)) {
        return false;
      }
      *was_running = armed && running;
      publish_locked(state, 0, true);
      pub_counters = false;
      pub_reason = reason;
      armed = false;
      alive_until = {};
      pub_hold = true;
      return true;
    }

    // 看門狗用：round＝這一輪迴圈開頭讀到的 armed_at。迴圈跑到一半時新的一輪已經 arm 了，就不可以把上一輪的狀態寫進去
    void publish_round(clock::time_point round, int state, int flags) {
      std::lock_guard lk(mtx);
      if (round == armed_at) {
        publish_locked(state, flags, false);
      }
    }

    // §VR-HOTSPOT-OTHER-SSID：看門狗決定要不要接回前，短暫持鎖複製一份 tracker 快照，判斷在鎖外做
    hotspot_rival::tracker_t diff_snapshot() {
      std::lock_guard lk(mtx);
      return diff_tracker;
    }

    // §VR-HOTSPOT-OTHER-SSID：這一陣別人連不同名稱已經用來接回一次了，之後同一次失敗不再立刻接回
    void consume_diff() {
      std::lock_guard lk(mtx);
      diff_tracker.consume();
    }

    // §HOTSPOT-SESSION-END：看門狗觀測到已連上這一輪的熱點。round 對不上這次 armed_at（新的一輪已經 arm）就不寫。
    void note_joined(clock::time_point round) {
      std::lock_guard lk(mtx);
      if (round == armed_at) {
        ever_joined = true;
      }
    }

    // 依 wlan 介面 GUID（＝網路卡的 NetCfgInstanceId）找到裝置節點，送 DICS_PROPCHANGE（停止＋啟動，等同 devcon restart）
    bool restart_adapter(const GUID &ifGuid) {
      wchar_t want[64] {};
      if (StringFromGUID2(ifGuid, want, 64) == 0) {
        return false;
      }
      static const GUID kNetClass = {0x4d36e972, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
      HDEVINFO devs = SetupDiGetClassDevsW(&kNetClass, nullptr, nullptr, DIGCF_PRESENT);
      if (devs == INVALID_HANDLE_VALUE) {
        return false;
      }
      bool ok = false;
      SP_DEVINFO_DATA dev {sizeof(SP_DEVINFO_DATA)};
      for (DWORD i = 0; SetupDiEnumDeviceInfo(devs, i, &dev); ++i) {
        HKEY key = SetupDiOpenDevRegKey(devs, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
        if (key == INVALID_HANDLE_VALUE) {
          continue;
        }
        wchar_t id[64] {};
        DWORD sz = sizeof(id) - sizeof(wchar_t);
        DWORD type = 0;
        const bool match = RegQueryValueExW(key, L"NetCfgInstanceId", nullptr, &type, (LPBYTE) id, &sz) == ERROR_SUCCESS &&
                           type == REG_SZ && _wcsicmp(id, want) == 0;
        RegCloseKey(key);
        if (!match) {
          continue;
        }
        SP_PROPCHANGE_PARAMS pc {};
        pc.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        pc.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        pc.StateChange = DICS_PROPCHANGE;
        pc.Scope = DICS_FLAG_GLOBAL;
        ok = SetupDiSetClassInstallParamsW(devs, &dev, &pc.ClassInstallHeader, sizeof(pc)) &&
             SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, devs, &dev);
        if (!ok) {
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: adapter restart failed err=" << GetLastError();
        }
        break;
      }
      SetupDiDestroyDeviceInfoList(devs);
      return ok;
    }

    enum class restart_result_e {
      done,
      failed,
      cancelled
    };

    // §REVIEW-1215 R013：呼叫端已把 restarts 計數加好，這裡在真正重啟前再以 mtx 確認這一輪仍有效，
    // stop／cancel／新的 arm 之後舊看門狗就不會再重啟網卡。不讓 stop 那一側等重啟做完：重啟要好幾秒，
    // vr_hotspot_stop 在控制執行緒上，等它會卡住整條控制通道。檢查通過之後才到的 stop 擋不掉這一次重啟（已經在做了）。
    restart_result_e restart_round(const GUID &ifGuid, clock::time_point round) {
      {
        std::lock_guard lk(mtx);
        if (!armed || armed_at != round) {
          return restart_result_e::cancelled;
        }
      }
      return restart_adapter(ifGuid) ? restart_result_e::done : restart_result_e::failed;
    }

    // 介面狀態：1＝已連線、0＝沒連線、-1＝查不到（網卡被拔掉）
    // §REVIEW-1111：連著、但連的不是頭盔熱點（網卡自己改連到家用 Wi-Fi）也算沒連線。原本只看「已連線」，
    // 那張卡有正常收發，斷線與接收卡住兩條規則都不成立，就一直停在別的網路上。
    int query_state(HANDLE hClient, const GUID &ifGuid, const std::string &ssid, DWORD *err = nullptr) {
      DWORD sz = 0;
      PVOID data = nullptr;
      WLAN_OPCODE_VALUE_TYPE vt;
      const DWORD rc = fn_WlanQueryInterface(hClient, &ifGuid, wlan_intf_opcode_interface_state, nullptr, &sz, &data, &vt);
      if (err) {
        *err = rc;
      }
      if (rc != ERROR_SUCCESS || !data) {
        return -1;
      }
      const auto st = *static_cast<WLAN_INTERFACE_STATE *>(data);
      fn_WlanFreeMemory(data);
      if (st != wlan_interface_state_connected) {
        return 0;
      }
      if (!ssid.empty()) {
        PWLAN_CONNECTION_ATTRIBUTES conn = nullptr;
        sz = 0;
        if (fn_WlanQueryInterface(hClient, &ifGuid, wlan_intf_opcode_current_connection, nullptr, &sz, (PVOID *) &conn, &vt) == ERROR_SUCCESS && conn) {
          const auto &cur = conn->wlanAssociationAttributes.dot11Ssid;
          const bool same = cur.uSSIDLength == ssid.size() && std::memcmp(cur.ucSSID, ssid.data(), ssid.size()) == 0;
          fn_WlanFreeMemory(conn);
          if (!same) {
            return 0;
          }
        }
        // 查不到目前的連線（狀態剛好在變）就照「已連線」算，下一輪再看
      }
      return 1;
    }

    std::int64_t now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch()).count();
    }

    // §VR-HOTSPOT-YIELD：連線事件的通知（wlansvc 的執行緒）。只記「這張網卡上有不是我們的設定檔在連」。
    // §VR-HOTSPOT-OTHER-SSID：同一個回呼裡用 dot11Ssid 和這一輪 arm 的 SSID 比對（want_ssid 與 guid 一樣由 mtx
    // 保護，所以比對與更新 tracker 都在同一把鎖裡；只做長度與位元組比對，不呼叫 WlanXxx、不做會卡住的事，
    // 放鎖後才 notify）。同名或 SSID 空白（不知道）照舊當退讓對象；不同名只記 tracker、不更新 rival_last_ms，
    // 它成功連上別的網路時才在成功那一刻更新 rival_last_ms 照舊退讓。我們的連線一律是已存設定檔連到同名
    // SSID（§VR-HOTSPOT-PROFILE），所以只處理「不是我們的」與「不同名稱」這兩種；不同名稱連已存設定檔
    // （例如使用者手動選已存的其他網路）也歸不同名，使用者真的連上時同樣退讓。
    void WINAPI on_acm(PWLAN_NOTIFICATION_DATA data, PVOID) {
      if (!data || data->NotificationSource != WLAN_NOTIFICATION_SOURCE_ACM || !data->pData ||
          data->dwDataSize < sizeof(WLAN_CONNECTION_NOTIFICATION_DATA)) {
        return;
      }
      const auto code = data->NotificationCode;
      if (code != wlan_notification_acm_connection_start && code != wlan_notification_acm_connection_complete &&
          code != wlan_notification_acm_connection_attempt_fail) {
        return;
      }
      const auto *info = static_cast<const WLAN_CONNECTION_NOTIFICATION_DATA *>(data->pData);
      const DWORD reason = info->wlanReasonCode;
      hotspot_rival::event_e ev = hotspot_rival::event_e::start;
      if (code == wlan_notification_acm_connection_attempt_fail) {
        ev = hotspot_rival::event_e::attempt_fail;
      } else if (code == wlan_notification_acm_connection_complete) {
        ev = reason == WLAN_REASON_CODE_SUCCESS ? hotspot_rival::event_e::complete_ok : hotspot_rival::event_e::complete_fail;
      }
      bool wake = false;
      {
        std::lock_guard lk(mtx);
        if (!IsEqualGUID(data->InterfaceGuid, guid)) {
          return;
        }
        const auto now = now_ms();
        const bool rival_mode = info->wlanConnectionMode != wlan_connection_mode_profile;  // §VR-HOTSPOT-PROFILE
        // 還沒 arm 時 want_ssid 是上一輪留下的，不拿來比對：unknown 照舊只認暫時設定檔那一類
        const auto match = armed ? hotspot_rival::classify(want_ssid.data(), want_ssid.size(), info->dot11Ssid.ucSSID,
                                                             info->dot11Ssid.uSSIDLength)
                                 : hotspot_rival::match_e::unknown;
        if (match == hotspot_rival::match_e::different) {
          diff_tracker.on_event(ev, now, reason);
          if (ev == hotspot_rival::event_e::complete_ok) {
            rival_last_ms.store(now);  // 別人用不同名稱成功連上：照舊退讓，不搶回來
          }
          wake = true;
        } else if (rival_mode) {
          rival_last_ms.store(now);
          diff_tracker.reset();  // 最近一次退讓對象是同名（或不知道），不同名的紀錄不再算數
          wake = true;
        }
      }
      if (wake) {
        {
          std::lock_guard lk(mtx);
          ++wake_gen;
        }
        wake_cv.notify_all();
      }
      // §HOTSPOT-ADAPT：失敗的原因碼留下來（不分是我們還是別人發起的，退讓中也數得到）。這裡只寫幾個 atomic，不做別的
      if (code != wlan_notification_acm_connection_start && reason != WLAN_REASON_CODE_SUCCESS) {
        last_fail_reason.store(reason);
        if (reason >= WLAN_REASON_CODE_MSM_BASE && reason <= WLAN_REASON_CODE_MSMSEC_END) {
          fail_assoc.store(true);
        }
        if (code == wlan_notification_acm_connection_complete) {
          fail_completes.fetch_add(1);
        } else {
          fail_attempts.fetch_add(1);
        }
      }
    }

    // §VR-HOTSPOT-FASTJOIN：網卡是不是「未連線、也沒有正在連」（正在關聯或驗證時不要打斷它）
    bool is_idle_disconnected(HANDLE hClient, const GUID &ifGuid) {
      DWORD sz = 0;
      PVOID data = nullptr;
      WLAN_OPCODE_VALUE_TYPE vt;
      if (fn_WlanQueryInterface(hClient, &ifGuid, wlan_intf_opcode_interface_state, nullptr, &sz, &data, &vt) != ERROR_SUCCESS || !data) {
        return false;
      }
      const auto st = *static_cast<WLAN_INTERFACE_STATE *>(data);
      fn_WlanFreeMemory(data);
      return st == wlan_interface_state_disconnected;
    }

    // §VR-HOTSPOT-FASTJOIN：照我們的設定檔（名稱＝SSID）再連一次
    DWORD connect_profile(HANDLE hClient, const GUID &ifGuid, const std::string &ssid) {
      DOT11_SSID dot11Ssid {};
      dot11Ssid.uSSIDLength = static_cast<ULONG>(std::min<std::size_t>(ssid.size(), sizeof(dot11Ssid.ucSSID)));
      std::memcpy(dot11Ssid.ucSSID, ssid.data(), dot11Ssid.uSSIDLength);
      WLAN_CONNECTION_PARAMETERS params {};
      params.wlanConnectionMode = wlan_connection_mode_profile;
      const std::wstring profile = utf_utils::from_utf8(ssid);  // §VR-HOTSPOT-PROFILE
      params.strProfile = profile.c_str();
      params.pDot11Ssid = &dot11Ssid;
      params.dot11BssType = dot11_BSS_type_infrastructure;
      return fn_WlanConnect(hClient, &ifGuid, &params, nullptr);
    }

    // 介面的收發封包計數；查不到回 false
    bool query_counters(const GUID &ifGuid, ULONG64 *in, ULONG64 *out) {
      MIB_IF_ROW2 row {};
      if (ConvertInterfaceGuidToLuid(&ifGuid, &row.InterfaceLuid) != NO_ERROR || GetIfEntry2(&row) != NO_ERROR) {
        return false;
      }
      *in = row.InUcastPkts + row.InNUcastPkts;
      *out = row.OutUcastPkts + row.OutNUcastPkts;
      return true;
    }

    // §VR-HOTSPOT-IDLESTALL：對熱點那一端發一次 ARP。1＝有回應、0＝沒有回應、-1＝沒有可以問的對象（還沒拿到位址等）。
    // 會擋住最多幾秒，只能在看門狗自己的執行緒呼叫、不可拿著 mtx。位址只拿來發 ARP，不印出來
    int probe_peer(const GUID &ifGuid) {
      NET_LUID luid {};
      if (ConvertInterfaceGuidToLuid(&ifGuid, &luid) != NO_ERROR) {
        return -1;
      }
      constexpr ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
      std::vector<std::uint8_t> buf;
      ULONG size = 16 * 1024;
      ULONG rc = ERROR_BUFFER_OVERFLOW;
      for (int i = 0; i < 3 && rc == ERROR_BUFFER_OVERFLOW; ++i) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
      }
      if (rc != NO_ERROR) {
        return -1;
      }
      auto ipv4_of = [](const SOCKET_ADDRESS &sa) -> IPAddr {
        if (!sa.lpSockaddr || sa.lpSockaddr->sa_family != AF_INET || sa.iSockaddrLength < (int) sizeof(sockaddr_in)) {
          return 0;
        }
        const IPAddr a = reinterpret_cast<const sockaddr_in *>(sa.lpSockaddr)->sin_addr.s_addr;
        return a == INADDR_NONE ? 0 : a;
      };
      for (auto a = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); a; a = a->Next) {
        if (a->Luid.Value != luid.Value) {
          continue;
        }
        IPAddr src = 0;
        for (auto u = a->FirstUnicastAddress; u && !src; u = u->Next) {
          src = ipv4_of(u->Address);
        }
        IPAddr dst = ipv4_of(a->Dhcpv4Server);
        for (auto gw = a->FirstGatewayAddress; gw && !dst; gw = gw->Next) {
          dst = ipv4_of(gw->Address);
        }
        if (!src || !dst || src == dst) {
          return -1;
        }
        // 2026-11-20 第三輪審查：SendARP 在本機鄰居表裡已經有這個位址時直接回表裡的值、不上線（文件如此；Windows 的 Stale
        // 項目沒有流量時會一直留著）。接收卡住、兩邊都沒有流量時表裡多半還有熱點那一端，探測就一直回「有回應」、
        // 卡住永遠判不出來。所以先把這一筆（不是手動設的固定項目才刪）拿掉，逼它真的發 ARP。走到這裡時這張網卡
        // 已經 kRxStall 以上收送都不動，刪一筆鄰居項目不會影響進行中的流量
        MIB_IPNET_ROW2 nb {};
        nb.InterfaceLuid = luid;
        nb.Address.Ipv4.sin_family = AF_INET;
        nb.Address.Ipv4.sin_addr.s_addr = dst;
        if (GetIpNetEntry2(&nb) == NO_ERROR && nb.State != NlnsPermanent) {
          DeleteIpNetEntry2(&nb);
        }
        ULONG mac[2] {};
        ULONG len = 6;
        return SendARP(dst, src, mac, &len) == NO_ERROR ? 1 : 0;
      }
      return -1;
    }

    void loop() {
      HANDLE hClient = nullptr;
      DWORD ver = 0;
      // §REVIEW-1215 R013：開 handle 失敗時原本直接設 running=false 結束；若新一輪 arm() 剛好在設旗標前看到
      // running=true，會留下 armed 但沒有執行緒的看門狗。只要這一輪仍 armed 就留在這裡重試（直到停止或存活期限到）。
      bool open_fail_logged = false;
      while (true) {
        hClient = nullptr;
        ver = 0;
        if (fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
          break;
        }
        if (!open_fail_logged) {
          open_fail_logged = true;
          BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: couldn't open the WLAN handle - retrying while armed"sv;
        }
        std::unique_lock lk(mtx);
        if (!armed || clock::now() > alive_until) {
          running = false;
          return;
        }
        lk.unlock();
        std::this_thread::sleep_for(kPoll);
      }
      std::optional<clock::time_point> down_since;
      std::optional<clock::time_point> last_restart;
      bool missing_logged = false;
      // §VR-HOTSPOT-RXSTALL：連著時，收到的計數最後一次變動的時刻與當時的計數
      std::optional<clock::time_point> rx_still_since;
      ULONG64 rx_in0 = 0, rx_out0 = 0;
      // §VR-HOTSPOT-FASTJOIN
      bool fast = true;
      int fast_tries = 0;
      clock::time_point fast_armed_at {};
      GUID round_guid {};  // 審查 11-21：上一輪的介面。換了介面才清 last_restart
      std::optional<clock::time_point> fast_last_try;
      // §VR-HOTSPOT-YIELD
      if (fn_WlanRegisterNotification) {
        fn_WlanRegisterNotification(hClient, WLAN_NOTIFICATION_SOURCE_ACM, TRUE, on_acm, nullptr, nullptr, nullptr);
      }
      bool rival_known = false;   // 這一場開始時，上一場看過別人
      bool yield_logged = false;
      bool resumed_logged = false;
      // §VR-HOTSPOT-OTHER-SSID：看門狗這一輪的計數，arm 換輪次時在迴圈裡歸零。
      // wake_seen 是上次醒來時看過的 wake_gen，通知在上一輪處理的空檔到達也能讓下一輪不必等滿一輪輪詢。
      std::uint64_t wake_seen = 0;
      int diff_cuts = 0;         // 這一場被不同名的別人切斷幾次（連上過、斷線、且開始時刻在斷線附近）
      int diff_recovered = 0;    // 其中幾次已接回
      std::int64_t diff_recover_total_ms = 0;
      std::int64_t diff_last_log_ms = 0;  // 0＝還沒印過診斷行
      bool diff_pending_cut = false;
      const auto log_diff_maybe = [&](std::int64_t now_ms_v) {
        if (!hotspot_rival::log_due(diff_last_log_ms, now_ms_v)) {
          return;
        }
        diff_last_log_ms = now_ms_v;
        const std::int64_t avg_s = diff_recovered > 0 ? diff_recover_total_ms / diff_recovered / 1000 : 0;
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] another program keeps trying a different network on this adapter"
                        << " - this session " << diff_cuts << " cut(s), average recovery " << avg_s << " s";
      };
      bool fast_restarted = false;  // §VR-HOTSPOT-RESTART-EARLY
      // §HOTSPOT-ADAPT
      bool joined = false;  // 這一輪（這次 arm 之後）連上過
      bool early_done = false;  // 提早重啟真的做了（fast_restarted 在次數用完時也會是 true）
      bool verdict = false;  // 判定連不上
      clock::duration verdict_after = kVerdict;
      int slow_n = 0;  // 從沒連上過的慢速重試做了幾次
      std::uint32_t slow_logged_reason = 0;
      DWORD slow_logged_rc = ERROR_SUCCESS;
      clock::time_point retry_due {};  // 快速加入之後，下一次自己重連的時刻
      int idle_probe_fails = 0;  // §VR-HOTSPOT-IDLESTALL
      int hs_flags = 0;  // §HOTSPOT-ADAPT 第 3 步：這一輪的 VIPLE_VR_HS_F_*
      // §HOTSPOT-MISSING
      constexpr std::chrono::seconds kRestartSettle {30};
      constexpr std::chrono::seconds kMissingReopen {10};
      std::optional<clock::time_point> missing_since;
      clock::time_point missing_reopen_at {};
      int reopen_n = 0;  // 這一段查不到期間重開了幾次控制代碼（第三輪審查 C23：退避與限制 log）
      DWORD reopen_last_rc = ERROR_SUCCESS;
      bool came_back = false;
      // §HOTSPOT-VERDICT-AFTER-RESTART：提早重啟後介面第一次查得到的時刻，與當時的兩種失敗次數、我們自己的連線次數。
      // 第三輪審查 C16：兩種失敗通知分開記基準、各自取增量再取大。原本基準是兩者的 max、判定時再拿 max 去減：
      // 重啟前 attempt_fail 比較多、重啟後只增加 connection_complete（熱點看不到時就是這樣）時，新增的失敗被基準吃掉
      std::optional<clock::time_point> restart_ready_at;
      std::uint32_t restart_complete_base = 0;
      std::uint32_t restart_attempt_base = 0;
      int restart_try_base = 0;
      while (true) {
        {
          // §VR-HOTSPOT-OTHER-SSID：平常照舊 500 ms／5 秒一輪，但 on_acm／arm 更新狀態後會把這裡提早叫醒。
          // 別人的那一次若還在連，也把等待縮到它逾時（kMaxWaitMs）的那一刻，結束通知沒到也醒得來；
          // 逾時後還沒結束就用平常的短輪詢等它有結果，不空轉。它剛失敗、我們還沒接回時也用短輪詢：失敗通知到的那一刻
          // 介面常常還沒回到「未連線」，等滿 5 秒就白白多斷一段（超過 kDownSlackMs 還接不回就回到平常的間隔）。
          std::unique_lock lk(mtx);
          auto wait_dur = std::chrono::duration_cast<std::chrono::milliseconds>(fast ? kFastPoll : kPoll);
          if (diff_tracker.seen() && diff_tracker.end_ms == 0 && !diff_tracker.consumed) {
            const auto remain = hotspot_rival::kMaxWaitMs - (now_ms() - diff_tracker.start_ms);
            if (remain > 0) {
              wait_dur = std::min(wait_dur, std::chrono::milliseconds(remain));
            } else {
              wait_dur = std::min(wait_dur, std::chrono::milliseconds(500));
            }
          } else if (diff_tracker.failed && !diff_tracker.consumed && now_ms() - diff_tracker.end_ms < hotspot_rival::kDownSlackMs) {
            wait_dur = std::min(wait_dur, std::chrono::milliseconds(250));
          }
          wake_cv.wait_for(lk, wait_dur, [&] { return wake_gen != wake_seen; });
          wake_seen = wake_gen;
        }
        const auto now = clock::now();
        GUID g;
        std::string ssid;
        int max_restarts;
        clock::time_point armed;
        bool given_up;
        {
          std::lock_guard lk(mtx);
          if (now > alive_until) {
            running = false;  // 串流結束：收工，下一場 vr_hotspot_connect 再叫起來
            break;
          }
          g = guid;
          ssid = want_ssid;
          max_restarts = config::vr.hotspot_restart_max;
          armed = armed_at;
          given_up = gave_up;
        }
        if (armed != fast_armed_at) {
          // 新的一場（或同一場重新送了熱點資訊）：重新進入快速加入
          // 審查 11-21：g 與 armed 是這一輪迴圈開頭一起讀的，跟這次 arm 是同一組。
          const bool other_adapter = !IsEqualGUID(round_guid, g);
          round_guid = g;
          fast_armed_at = armed;
          fast = true;
          fast_tries = 0;
          fast_last_try.reset();
          fast_restarted = false;
          rival_known = rival_last_ms.load() != 0;
          yield_logged = false;
          resumed_logged = false;
          diff_cuts = 0;  // §VR-HOTSPOT-OTHER-SSID：統計與診斷行節流都只算這一場（tracker 在 arm() 歸零）
          diff_recovered = 0;
          diff_recover_total_ms = 0;
          diff_last_log_ms = 0;
          diff_pending_cut = false;
          // §HOTSPOT-ADAPT：這一輪的狀態從頭算（失敗統計在 arm() 歸零）
          joined = false;
          early_done = false;
          verdict = false;
          verdict_after = rival_known ? std::chrono::duration_cast<clock::duration>(kVerdictKnown) : std::chrono::duration_cast<clock::duration>(kVerdict);
          slow_n = 0;
          slow_logged_reason = 0;
          slow_logged_rc = ERROR_SUCCESS;
          retry_due = {};
          down_since.reset();  // 上一輪留下來的斷線時刻不算在這一輪
          hs_flags = 0;  // 這一輪的 TRYING 已經在 arm() 放進快照
          restart_ready_at.reset();
          restart_complete_base = 0;
          restart_attempt_base = 0;
          restart_try_base = 0;
          // 上一輪記過「網卡不在」：這一輪介面還是查不到時要再回報一次（arm 已經把快照改回 TRYING）
          missing_logged = false;
          // 審查 11-21：這條執行緒在 kAlive 內被下一輪重用時，上面沒清這幾個，新的一輪會沿用上一輪的
          // 接收停滯、閒置探測與網卡失蹤。同一張網卡剛重啟過，冷卻（kRestartSettle／kGap）仍要算在這張卡上；
          // 換成另一張介面，上次重啟的時刻不算。
          rx_still_since.reset();
          idle_probe_fails = 0;
          missing_since.reset();
          came_back = false;
          if (other_adapter) {
            last_restart.reset();
          }
        }
        DWORD st_err = ERROR_SUCCESS;
        const int st = query_state(hClient, g, ssid, &st_err);
        // §HOTSPOT-MISSING（2026-11-20）：我們自己重啟網卡之後，介面有一段時間查不到。原本一查不到就離開快速加入、
        // 當成「網卡被拔掉」，之後整場沒有再連（11-20 實測：第 12 秒提早重啟，第 21 秒記「adapter not present」，
        // 接下來 2 分鐘到場次結束都沒有動作；下一場 4.5 秒就連上，網卡其實好好的）。所以：
        //   重啟後 kRestartSettle 內查不到＝還在回來的路上，留在原本的階段等；
        //   查不到持續 kMissingReopen＝WLAN 控制代碼可能還指著重啟前的介面，重開一次（之後每 kMissingReopen 再試）；
        //   介面回來時（下面 missing_logged 那一段）馬上重連，不等慢速重試的間隔。
        if (st < 0) {
          // §HOTSPOT-VERDICT-AFTER-RESTART（第二輪審查 D2）：重啟後先查得到、又消失、再回來時，「回來」以最後一次為準，
          // 判定的時間與兩個基準在下一次查得到時重取（查不到的期間判定段本來就不會跑）。介面反覆閃斷只會讓判定往後延，
          // 快速加入最晚在 kFastJoinMaxAfterRestart 結束，頭盔也有自己的 75 秒期限
          if (early_done && !joined && !verdict) {
            restart_ready_at.reset();
          }
          if (!missing_since) {
            missing_since = now;
            missing_reopen_at = now + std::chrono::duration_cast<clock::duration>(kMissingReopen);
            reopen_n = 0;
            reopen_last_rc = ERROR_SUCCESS;
          } else if (now >= missing_reopen_at) {
            // 第三輪審查 C23：原本整段查不到期間每 10 秒重開一次、每次印一行，網卡被拔掉的長場次沒有上限。
            // 我們自己重啟後的 kRestartSettle＋60 秒內維持每 kMissingReopen（重啟後介面晚回來時要靠它換控制代碼，時間軸不變）；
            // 之外改成 10 → 20 → 40 → 60 秒（之後每 60 秒）。log 只印第一次、回傳值變了、之後每 10 次一行
            ++reopen_n;
            const bool after_our_restart = last_restart && now - *last_restart < kRestartSettle + std::chrono::seconds(60);
            const int backoff_s = after_our_restart ? static_cast<int>(kMissingReopen.count()) :
                                                      std::min(60, static_cast<int>(kMissingReopen.count()) << std::min(reopen_n, 3));
            missing_reopen_at = now + std::chrono::duration_cast<clock::duration>(std::chrono::seconds(backoff_s));
            HANDLE h2 = nullptr;
            DWORD ver2 = 0;
            const DWORD orc = fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &ver2, &h2);
            if (orc == ERROR_SUCCESS && h2) {
              fn_WlanCloseHandle(hClient, nullptr);
              hClient = h2;
              if (fn_WlanRegisterNotification) {
                fn_WlanRegisterNotification(hClient, WLAN_NOTIFICATION_SOURCE_ACM, TRUE, on_acm, nullptr, nullptr, nullptr);
              }
            }
            if (reopen_n == 1 || orc != reopen_last_rc || reopen_n % 10 == 0) {
              BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] adapter not found for "
                              << std::chrono::duration_cast<std::chrono::seconds>(now - *missing_since).count() << " s (query err=" << st_err
                              << ") - reopened the WLAN handle (rc=" << orc << ", #" << reopen_n << ", next in " << backoff_s << " s)";
            }
            reopen_last_rc = orc;
          }
          if (last_restart && now - *last_restart < kRestartSettle) {
            continue;  // 剛重啟：等它回來，不改階段
          }
        } else if (missing_since) {
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] adapter is back after "
                          << std::chrono::duration_cast<std::chrono::seconds>(now - *missing_since).count() << " s";
          missing_since.reset();
        }
        if (st >= 0) {
          // 介面查得到：之後再查不到要重新記一行、重新回報 NO_ADAPTER（原本只在連上時清掉，
          // 回來了但一直沒連上、又再消失的那一次就沒有回報，快照停在 TRYING）
          missing_logged = false;
          if (early_done && !restart_ready_at) {
            // §HOTSPOT-VERDICT-AFTER-RESTART：提早重啟後第一次查得到。判定從這裡起算
            restart_ready_at = now;
            restart_complete_base = fail_completes.load();
            restart_attempt_base = fail_attempts.load();
            restart_try_base = fast_tries;
          }
        }
        // §HOTSPOT-VERDICT-LATE：快速加入的期限（見 kVerdictEvidence 的說明）
        auto fast_deadline = armed + std::chrono::duration_cast<clock::duration>(kFastJoin);
        if (early_done && restart_ready_at && !verdict) {
          fast_deadline = std::max(fast_deadline,
                                   std::min(*restart_ready_at + std::chrono::duration_cast<clock::duration>(kVerdictAfterRestart + kVerdictEvidence),
                                            armed + std::chrono::duration_cast<clock::duration>(kFastJoinMaxAfterRestart)));
        }
        if (fast) {
          if (st == 1) {
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] joined the headset hotspot "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(now - armed).count() << " ms after the hotspot info ("
                            << fast_tries << " connect attempt(s) of ours" << (fast_restarted ? ", after an early adapter restart" : "")
                            << (yield_logged ? "; the connection was left to the other program" : "") << ')';
            fast = false;
            joined = true;
            hs_flags &= ~VIPLE_VR_HS_F_RIVAL;
            publish_round(armed, VIPLE_VR_HS_JOINED, hs_flags);
          } else if (st < 0 || now > fast_deadline) {
            fast = false;
            if (st == 0) {
              // §HOTSPOT-ADAPT：沒判定（失敗次數不夠、或別人一直在連）就走到快速加入的期限：放慢，但不當成斷線、不重啟網卡
              slow_n = 0;
              retry_due = now + slow_interval(false, 0);
              down_since = now;
              hs_flags = hotspot_seen() ? (hs_flags | VIPLE_VR_HS_F_SEEN) : (hs_flags & ~VIPLE_VR_HS_F_SEEN);
              publish_round(armed, VIPLE_VR_HS_TRYING, hs_flags);
              BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] not joined after " << std::chrono::duration_cast<std::chrono::seconds>(now - armed).count()
                              << " s (fast-join window "
                              << std::chrono::duration_cast<std::chrono::seconds>(fast_deadline - armed).count() << " s"
                              << (restart_ready_at ? std::format(", adapter back {} s after the hotspot info",
                                                                 std::chrono::duration_cast<std::chrono::seconds>(*restart_ready_at - armed).count())
                                                   : std::string())
                              << "; " << fast_tries << " connect attempt(s) of ours, " << fail_completes.load() << " failed connection(s), "
                              << fail_attempts.load() << " failed attempt(s), hotspot seen=" << (hotspot_seen() ? 1 : 0)
                              << ", association-stage failure this round=" << (fail_assoc.load() ? 1 : 0)
                              << ", last reason=" << reason_text(last_fail_reason.load())
                              << ") - no verdict; retrying slower (5/10/20/40/60 s), no adapter restart unless it joins first";
            }
          } else {
            // §VR-HOTSPOT-RESTART-EARLY（2026-11-18）：網卡隔一陣子（實測 57 分鐘、3 小時、15 小時）沒連頭盔熱點之後，
            // 會進入「找不到熱點」的狀態：Windows 每 4 秒連一次都回「無法使用指定的網路」，46 秒以上才連得上，而頭盔等
            // 45 秒沒人加入就關熱點。這時重啟網卡，6 秒就連上（重啟後兩次都是）。主動發指定名稱的掃描沒有用——
            // Steam 一直在重連，WlanScan 每次都回 ERROR_BUSY。所以 kFastRestart 還沒連上就先重啟一次（算進這一場的重啟次數）；
            // 平常 3～8 秒就連上，不會走到這裡。
            if (!fast_restarted && now - armed >= kFastRestart && st == 0) {
              std::unique_lock lk(mtx);
              // 審查 11-21／11-22：query_state 放鎖之後才走到這裡。CLOSED、或場次結束收掉還沒連上的這一輪，已把 armed 清掉；
              // 新的一輪 arm 換了輪次時也不能重啟，也不能扣新一輪的 restarts。
              if (!hotspot_wd::armed || armed != armed_at) {
                continue;
              }
              fast_restarted = true;
              const bool allowed = restarts < max_restarts;
              const int n = allowed ? ++restarts : restarts;
              lk.unlock();
              if (allowed) {
                early_done = true;
                hs_flags |= VIPLE_VR_HS_F_RESTARTED;
                publish_round(armed, VIPLE_VR_HS_TRYING, hs_flags);
                BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] not joined "
                                   << std::chrono::duration_cast<std::chrono::seconds>(now - armed).count()
                                   << " s after the hotspot info - restarting the adapter early (" << n << '/' << max_restarts << ')';
                // §REVIEW-1215 R013：真正重啟前再一次確認這一輪沒被 stop／cancel／新 arm 取代
                const auto rr = restart_round(g, armed);
                if (rr == restart_result_e::cancelled) {
                  continue;
                }
                const bool ok = rr == restart_result_e::done;
                BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] early adapter restart " << (ok ? "done" : "failed");
                last_restart = clock::now();
                restart_ready_at.reset();  // 下一次查得到介面時才起算（見 §HOTSPOT-VERDICT-AFTER-RESTART）
                continue;
              }
            }
            // §VR-HOTSPOT-YIELD：先聽、有別人在連就退讓
            const auto armed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(armed.time_since_epoch()).count();
            const auto rival_ms = rival_last_ms.load();
            const bool rival_this_session = rival_ms >= armed_ms;
            // §VR-HOTSPOT-OTHER-SSID：只看到不同名的別人時 rival_this_session 是 false（不退讓、照沒有別人處理），
            // 但它還在連的那一小段下面會先等它，不發我們的連線免得互相取消；它成功連上別的網路時 rival_last_ms
            // 在成功那一刻更新過，這裡還是照舊退讓
            const auto diff_now_ms = now_ms();
            const auto diff_plan = diff_snapshot().plan(diff_now_ms, 0);
            // §HOTSPOT-ADAPT：判定連不上（條件見 kVerdict 的說明）。成立就離開快速加入，往下走慢速重試；
            // 不成立時下面的快速加入照舊。verdict_after 最短 22 秒，在那之前這一段不會成立
            // §HOTSPOT-VERDICT-AFTER-RESTART：提早重啟做過時，時間與我們自己的連線都從介面回來之後算
            const bool after_restart_ok = !early_done ||
                                          (restart_ready_at && now - *restart_ready_at >= kVerdictAfterRestart && fast_tries > restart_try_base);
            if (now - armed >= verdict_after && fast_restarted && after_restart_ok &&
                !(rival_this_session && now_ms() - rival_ms < std::chrono::duration_cast<std::chrono::milliseconds>(kRivalQuiet).count())) {
              const auto completes = fail_completes.load();
              const auto attempts = fail_attempts.load();
              const auto fails = std::max(completes, attempts);
              // 重啟後新增的失敗（計數只增不減；重啟後失敗統計沒有歸零，所以用差值）。兩種通知各自相減再取大（C16）：
              // 關聯失敗兩種都會發、熱點看不到時只有 connection_complete，取大不會比原本多算
              const auto dc = completes >= restart_complete_base ? completes - restart_complete_base : 0u;
              const auto da = attempts >= restart_attempt_base ? attempts - restart_attempt_base : 0u;
              const auto fails_after = early_done ? std::max(dc, da) : fails;
              // 最後才查介面狀態（多一次 WLAN 查詢）：正在關聯或驗證時不判，等它有結果
              if (fails >= kVerdictMinFails && (!early_done || fails_after >= kVerdictMinFailsAfterRestart) &&
                  (!early_done || is_idle_disconnected(hClient, g))) {
                const bool assoc = hotspot_seen();  // 以最後一次的原因碼為準，見 hotspot_seen()
                fast = false;
                verdict = true;
                slow_n = 0;
                slow_logged_reason = last_fail_reason.load();
                retry_due = now + slow_interval(true, 0);
                down_since = now;
                hs_flags = assoc ? (hs_flags | VIPLE_VR_HS_F_SEEN) : (hs_flags & ~VIPLE_VR_HS_F_SEEN);
                hs_flags &= ~VIPLE_VR_HS_F_RIVAL;
                publish_round(armed, assoc ? VIPLE_VR_HS_FAILED : VIPLE_VR_HS_UNREACHABLE, hs_flags);
                BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] verdict: " << (assoc ? "failed (hotspot seen, cannot connect)" : "unreachable") << ' '
                                   << std::chrono::duration_cast<std::chrono::milliseconds>(now - armed).count() << " ms after the hotspot info ("
                                   << completes << " failed connection(s), " << attempts << " failed attempt(s), hotspot seen=" << (assoc ? 1 : 0)
                                   << ", association-stage failure this round=" << (fail_assoc.load() ? 1 : 0)
                                   << ", last reason=" << reason_text(slow_logged_reason) << ", " << fast_tries << " connect attempt(s) of ours, early restart "
                                   << (early_done ? "done" : "not available") << ", " << (early_done ? fails_after : 0)
                                   << " failure(s) and " << (early_done ? fast_tries - restart_try_base : 0)
                                   << " attempt(s) of ours since the adapter came back"
                                   << ") - next retry in 15 s, then 30 s, then every 60 s; no adapter restart unless it joins first";
              }
            }
            if (verdict) {
              // 離開快速加入：這一輪到這裡為止，下一輪起走下面的慢速重試
              continue;
            }
            if (now - armed < (rival_known ? kHoldKnown : kHold) && !rival_this_session) {
              continue;  // 還在聽
            }
            if (rival_this_session && now_ms() - rival_ms < std::chrono::duration_cast<std::chrono::milliseconds>(kRivalQuiet).count()) {
              if (!yield_logged) {
                yield_logged = true;
                hs_flags |= VIPLE_VR_HS_F_RIVAL;
                publish_round(armed, VIPLE_VR_HS_TRYING, hs_flags);
                BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] another program (usually Steam) is connecting this adapter "
                                << std::chrono::duration_cast<std::chrono::milliseconds>(now - armed).count()
                                << " ms after the hotspot info - leaving the connection to it (" << fast_tries << " attempt(s) of ours so far)";
              }
              continue;
            }
            if (!rival_this_session && rival_known) {
              rival_last_ms.store(0);  // 上一場有、這一場整段沒看到：它不在了
              rival_known = false;
            }
            if (yield_logged && !resumed_logged) {
              resumed_logged = true;
              hs_flags &= ~VIPLE_VR_HS_F_RIVAL;
              publish_round(armed, VIPLE_VR_HS_TRYING, hs_flags);
              BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the other program stopped connecting this adapter - connecting it ourselves";
            }
            if (diff_plan == hotspot_rival::plan_e::wait_other) {
              // §VR-HOTSPOT-OTHER-SSID：不同名的別人還在連，先等它這一小段，不跟它互相取消
              log_diff_maybe(diff_now_ms);
              continue;
            }
            if ((!fast_last_try || now - *fast_last_try >= kFastRetry) && is_idle_disconnected(hClient, g)) {
              if (diff_plan == hotspot_rival::plan_e::reconnect_now) {
                consume_diff();
                log_diff_maybe(diff_now_ms);
              }
              fast_last_try = now;
              ++fast_tries;
              pub_attempts.fetch_add(1);
              connect_profile(hClient, g, ssid);
            }
            continue;  // 快速加入期間不算斷線、不重啟網卡
          }
        }
        if (st == 1) {
          // §HOTSPOT-SESSION-END：場次結束靠 ever_joined 分辨這次 arm 之後連上過沒有。
          // 快速加入當下連上會從上面落到這裡，所以只在這一處記。
          note_joined(armed);
          if (!joined) {
            // §HOTSPOT-ADAPT：快速加入沒成功、放慢之後才連上
            joined = true;
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] joined the headset hotspot "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(now - armed).count()
                            << " ms after the hotspot info (late, after " << slow_n << " slow retr" << (slow_n == 1 ? "y" : "ies")
                            << (verdict ? ", after the verdict" : "") << ')';
            verdict = false;
            slow_n = 0;
          } else if (down_since) {
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] watchdog: adapter connected again after "
                            << std::chrono::duration_cast<std::chrono::seconds>(now - *down_since).count() << " s";
            if (diff_pending_cut) {
              // §VR-HOTSPOT-OTHER-SSID：這一場被切斷後接回的耗時，給上面的診斷行算平均
              diff_pending_cut = false;
              ++diff_recovered;
              diff_recover_total_ms += std::chrono::duration_cast<std::chrono::milliseconds>(now - *down_since).count();
              log_diff_maybe(now_ms());
            }
          }
          down_since.reset();
          missing_logged = false;
          hs_flags &= ~VIPLE_VR_HS_F_RIVAL;
          publish_round(armed, VIPLE_VR_HS_JOINED, hs_flags);  // 沒變就不加序號
          // §VR-HOTSPOT-RXSTALL：連著，但收到的計數 kRxStall 都沒動、同時送出的有在增加＝接收卡住，照斷線一樣重啟網卡
          ULONG64 in = 0, out = 0;
          if (!query_counters(g, &in, &out)) {
            rx_still_since.reset();
            idle_probe_fails = 0;
            continue;
          }
          if (!rx_still_since || in != rx_in0) {
            rx_still_since = now;
            rx_in0 = in;
            rx_out0 = out;
            idle_probe_fails = 0;
            continue;
          }
          if (now - *rx_still_since < kRxStall || (last_restart && now - *last_restart < kGap)) {
            continue;
          }
          const bool sent_enough = out >= rx_out0 + kRxStallMinSent;
          if (!sent_enough) {
            // §VR-HOTSPOT-IDLESTALL：收、送都不動。可能只是閒置，所以自己發 ARP 問熱點那一端，連續沒有回應才算卡住
            if (given_up) {
              continue;  // 次數用完就不再探測
            }
            const int pr = probe_peer(g);
            if (pr != 0) {
              // 有回應（通的，重新起算）或沒有可以問的對象（不判斷）
              idle_probe_fails = 0;
              if (pr > 0) {
                rx_still_since.reset();
              }
              continue;
            }
            if (++idle_probe_fails < kIdleProbeFails) {
              continue;
            }
          }
          std::unique_lock lk(mtx);
          // 審查 11-21：probe_peer 會堵住數秒。回來時這一輪可能已經結束或被新的 arm 換掉，先確認仍是這一輪再重啟、再記放棄。
          if (!hotspot_wd::armed || armed != armed_at) {
            continue;
          }
          if (restarts >= max_restarts) {
            if (!gave_up) {
              gave_up = true;
              lk.unlock();
              if (max_restarts <= 0) {
                BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: connected but receiving nothing - adapter restarts are disabled (vr_hotspot_restart_max = 0)";
              } else {
                BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: still receiving nothing after " << max_restarts
                                   << " restart(s) - giving up for this session; unplug and replug the adapter";
              }
            }
            continue;
          }
          const int n = ++restarts;
          lk.unlock();
          if (sent_enough) {
            BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: connected but received nothing for "
                               << std::chrono::duration_cast<std::chrono::seconds>(now - *rx_still_since).count() << " s while sending "
                               << (out - rx_out0) << " packet(s) - restarting the adapter (" << n << '/' << max_restarts << ')';
          } else {
            BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: connected but no traffic either way for "
                               << std::chrono::duration_cast<std::chrono::seconds>(now - *rx_still_since).count() << " s and the hotspot side did not answer "
                               << idle_probe_fails << " probe(s) in a row - restarting the adapter (" << n << '/' << max_restarts << ')';
          }
          // §REVIEW-1215 R013：真正重啟前再一次確認這一輪沒被 stop／cancel／新 arm 取代
          const auto rr = restart_round(g, armed);
          if (rr == restart_result_e::cancelled) {
            continue;
          }
          const bool ok = rr == restart_result_e::done;
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] watchdog: adapter restart " << (ok ? "done" : "failed");
          last_restart = clock::now();
          rx_still_since.reset();
          idle_probe_fails = 0;
          continue;
        }
        rx_still_since.reset();
        idle_probe_fails = 0;
        if (st < 0) {
          // 網卡不在（被拔掉）：不重啟；插回來後由下面的重連接手（設定檔是 manual，Windows 不會自己連）
          if (!missing_logged) {
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] watchdog: adapter not present - not restarting (query err=" << st_err << ')';
            missing_logged = true;
            publish_round(armed, VIPLE_VR_HS_NO_ADAPTER, hs_flags);
          }
          came_back = true;
          down_since.reset();
          diff_pending_cut = false;  // §VR-HOTSPOT-OTHER-SSID：網卡不在了，這一段斷線的接回耗時不算進平均
          continue;
        }
        if (!down_since) {
          down_since = now;
          if (joined) {
            retry_due = now;  // 下一輪就重連（照舊）
            publish_round(armed, VIPLE_VR_HS_LEFT, hs_flags);
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] watchdog: adapter disconnected from the headset hotspot"sv;
            // §VR-HOTSPOT-OTHER-SSID：斷線時刻附近有不同名的別人在連，就算這一場被它切斷一次（成功連上別的網路的不算）
            const auto snap = diff_snapshot();
            if (!diff_pending_cut && !snap.succeeded && snap.recent_start(now_ms())) {
              ++diff_cuts;
              diff_pending_cut = true;
            }
          } else {
            // §HOTSPOT-ADAPT：這一輪從沒連上過（例如網卡不在、後來才出現），不記成「斷線」
            // §HOTSPOT-MISSING：剛從「查不到」回來的那一次馬上連
            retry_due = came_back ? now : now + slow_interval(verdict, slow_n);
            came_back = false;
            if (!verdict) {
              publish_round(armed, VIPLE_VR_HS_TRYING, hs_flags);  // 判定過的維持判定（頭盔已經依它關了熱點）
            }
            BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] watchdog: adapter present but never joined in this round - retrying slowly, no adapter restart"sv;
          }
          continue;
        }
        // §VR-HOTSPOT-PROFILE：設定檔是 manual，Windows 不會自己連回去。沒有別人（Steam）在連就自己再連。
        // §HOTSPOT-ADAPT：間隔——連上過：每 kDownRetry，記了放棄之後每 kGaveUpRetry；從沒連上過：slow_interval()
        // §VR-HOTSPOT-OTHER-SSID：連上過又斷線、且最近一次別人是連不同名稱又失敗（或等它結束逾時）時立刻接回，
        // 不等 kRivalQuiet 也不等 retry_due；別人還在連的那一小段先不發我們的。它成功連上別的網路時
        // 不走這條（plan 是 succeeded，而且 rival_last_ms 已照舊更新）。這條接回只發一次 WlanConnect：
        // 不重啟網卡、不計入 restarts／gave_up，失敗之後 retry_due 照下面 joined 時設的 kDownRetry 間隔。
        // 從沒連上過的慢速重試只在別人還在連時暫緩，不因為它失敗就跳過 slow_interval。
        const auto diff_now_ms = now_ms();
        const auto diff_snap = diff_snapshot();
        const auto diff_down_ms = std::chrono::duration_cast<std::chrono::milliseconds>(down_since->time_since_epoch()).count();
        const auto diff_plan = diff_snap.plan(diff_now_ms, diff_down_ms);
        const bool diff_reconnect_now = joined && diff_plan == hotspot_rival::plan_e::reconnect_now;
        if (diff_plan == hotspot_rival::plan_e::wait_other) {
          log_diff_maybe(diff_now_ms);
        }
        const bool due = diff_reconnect_now ||
                         (now >= retry_due && diff_now_ms - rival_last_ms.load() >=
                                                std::chrono::duration_cast<std::chrono::milliseconds>(kRivalQuiet).count());
        if (due && diff_plan != hotspot_rival::plan_e::wait_other && is_idle_disconnected(hClient, g)) {
          if (diff_reconnect_now) {
            consume_diff();
            log_diff_maybe(diff_now_ms);
          }
          fast_last_try = now;
          pub_attempts.fetch_add(1);
          const DWORD rc = connect_profile(hClient, g, ssid);
          if (joined) {
            retry_due = now + (given_up ? std::chrono::duration_cast<clock::duration>(kGaveUpRetry) : std::chrono::duration_cast<clock::duration>(kDownRetry));
          } else {
            ++slow_n;
            const auto next = slow_interval(verdict, slow_n);
            retry_due = now + next;
            // 間隔還在拉長、原因碼或 WlanConnect 的回傳值變了才記；到上限之後每 10 次記一行
            const auto reason = last_fail_reason.load();
            if (slow_n <= (verdict ? 3 : 5) || slow_n % 10 == 0 || reason != slow_logged_reason || rc != slow_logged_rc) {
              slow_logged_reason = reason;
              slow_logged_rc = rc;
              BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] slow retry #" << slow_n << " (never joined, "
                              << std::chrono::duration_cast<std::chrono::seconds>(now - armed).count() << " s after the hotspot info, "
                              << (verdict ? "after the verdict" : "no verdict") << "; connect rc=" << rc << ", last reason=" << reason_text(reason)
                              << ", " << fail_completes.load() << " failed connection(s)) - next in " << next.count() << " s";
            }
          }
        }
        if (!joined) {
          continue;  // §HOTSPOT-ADAPT：從沒連上過，不為它重啟網卡（提早重啟那一次除外）
        }
        if (now - *down_since < kDown || (last_restart && now - *last_restart < kGap)) {
          continue;
        }
        std::unique_lock lk(mtx);
        // 審查 11-21：斷線判斷在鎖外。gave_up 要等確認仍是這一輪之後才設，否則會把新一輪提前標成放棄，或在 CLOSED 之後仍重啟網卡。
        if (!hotspot_wd::armed || armed != armed_at) {
          continue;
        }
        if (restarts >= max_restarts) {
          if (!gave_up) {
            gave_up = true;
            if (armed == armed_at) {
              publish_locked(VIPLE_VR_HS_GAVE_UP, hs_flags, false);
            }
            lk.unlock();
            BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: still disconnected after " << max_restarts
                               << (max_restarts <= 0 ? " restart(s) - adapter restarts are disabled (vr_hotspot_restart_max = 0)" :
                                                       " restart(s) - giving up for this session; unplug and replug the adapter")
                               << " (reconnect attempts continue every "
                               << std::chrono::duration_cast<std::chrono::seconds>(kGaveUpRetry).count() << " s, last reason="
                               << reason_text(last_fail_reason.load()) << ')';
          }
          continue;
        }
        const int n = ++restarts;
        lk.unlock();
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] watchdog: disconnected for "
                           << std::chrono::duration_cast<std::chrono::seconds>(now - *down_since).count() << " s - restarting the adapter ("
                           << n << '/' << max_restarts << ')';
        // §REVIEW-1215 R013：真正重啟前再一次確認這一輪沒被 stop／cancel／新 arm 取代
        const auto rr = restart_round(g, armed);
        if (rr == restart_result_e::cancelled) {
          continue;
        }
        const bool ok = rr == restart_result_e::done;
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] watchdog: adapter restart " << (ok ? "done" : "failed");
        last_restart = clock::now();
        down_since = last_restart;  // 重新起算：給它 kDown 自己連回去
      }
      fn_WlanCloseHandle(hClient, nullptr);
    }

    // vr_hotspot_connect 選定網卡後呼叫：每場重新起算次數。gen＝排程當下傳入的 req_gen（審查 11-21）；過期就不 arm、回 false。
    // already_joined：選定時這張網卡已經連在熱點上。看門狗下一輪才看得到，場次可能在那之前結束，所以 arm 當下就記下。
    // 比對和寫入在同一把鎖底下（第三輪審查 C20）：vr_hotspot_stop、vr_hotspot_query、vr_hotspot_expect 都在鎖內改世代號，
    // 所以這裡讀到「沒過期」時它們的臨界區還沒開始，之後進來的會照常把這一輪收掉。
    // 第三輪審查 C18：vr_hotspot_restart_max = 0 時原本直接發 DISABLED、不啟動看門狗（之後沒有人會去連），但查詢照樣回 READY，
    // 頭盔每場都開熱點再關、退避一直被清掉。文件寫的是「0 只關掉重啟」，所以看門狗照常啟動；每條重啟路徑本來就用
    // restarts < max_restarts 擋著，0 時一次都不重啟
    bool arm(const GUID &g, const std::string &ssid, std::uint32_t gen, bool already_joined) {
      std::lock_guard lk(mtx);
      if (stale_locked(gen)) {
        return false;
      }
      guid = g;
      want_ssid = ssid;
      armed = true;
      armed_gen = gen;
      ever_joined = already_joined;
      restarts = 0;
      gave_up = false;
      alive_until = clock::now() + kAlive;
      armed_at = clock::now();
      // §HOTSPOT-ADAPT：失敗統計每一輪重新起算
      fail_completes.store(0);
      fail_attempts.store(0);
      last_fail_reason.store(0);
      fail_assoc.store(false);
      pub_attempts.store(0);
      pub_counters = true;
      pub_reason = 0;
      diff_tracker.reset();  // §VR-HOTSPOT-OTHER-SSID：不同名的別人的紀錄只算這一輪 arm 的熱點
      ++wake_gen;            // 叫醒可能還在等上一輪的看門狗，讓它這一輪先聽／快速加入不要等滿一輪輪詢
      publish_locked(VIPLE_VR_HS_TRYING, 0, true);  // §HOTSPOT-ADAPT 第 3 步：這一輪的第一個狀態
      if (!running) {
        running = true;
        std::thread(loop).detach();
      }
      wake_cv.notify_all();
      return true;
    }
  }  // namespace hotspot_wd

  void vr_hotspot_keepalive() {
    std::lock_guard lk(hotspot_wd::mtx);
    // 只延長期限、不叫起執行緒：執行緒由這一場的 HOTSPOT_INFO（arm）啟動，沒送熱點資訊的場次不監看
    if (hotspot_wd::armed && hotspot_wd::running) {
      hotspot_wd::alive_until = hotspot_wd::clock::now() + hotspot_wd::kAlive;
    }
  }

  vr_hotspot_status_t vr_hotspot_status() {
    vr_hotspot_status_t out;
    std::lock_guard lk(hotspot_wd::mtx);
    out.seq = hotspot_wd::pub_seq;
    out.state = hotspot_wd::pub_state;
    out.flags = hotspot_wd::pub_flags;
    // §HOTSPOT-STATUS-ROUND：計數只屬於看門狗那一輪；沒走到 arm 的結果報 0（reason 用那個結果自己的）
    const bool counters = hotspot_wd::pub_counters;
    out.attempts = static_cast<std::uint8_t>(counters ? std::min<std::uint32_t>(hotspot_wd::pub_attempts.load(), 255) : 0u);
    out.restarts = static_cast<std::uint8_t>(counters ? std::clamp(hotspot_wd::restarts, 0, 255) : 0);
    const auto ds = std::chrono::duration_cast<std::chrono::milliseconds>(hotspot_wd::clock::now() - hotspot_wd::pub_at).count() / 100;
    out.elapsed_ds = static_cast<std::uint16_t>(std::clamp<std::int64_t>(ds, 0, 65535));
    out.reason = counters ? hotspot_wd::last_fail_reason.load() : hotspot_wd::pub_reason;
    return out;
  }

  vr_hotspot_expect_t vr_hotspot_expect() {
    std::lock_guard lk(hotspot_wd::mtx);
    hotspot_wd::pub_hold = true;
    ++hotspot_wd::req_gen;  // §HOTSPOT-REQ-GEN：排著或處理中的舊請求從此過期
    // 審查 11-21：seq 與 gen 在同一把鎖裡一起交出去。呼叫端拿 gen 傳進 query／connect，不再進函式重讀。
    return {hotspot_wd::pub_seq, hotspot_wd::req_gen};
  }

  void vr_hotspot_stop() {
    bool was_running;
    {
      std::lock_guard lk(hotspot_wd::mtx);
      // 審查 11-21：查詢的 publish_and_supersede 在 is_query 時只比 req_gen、不看 closed_gen。
      // 只標 closed_gen 的話，已經在列舉介面的查詢仍會用同一世代寫上 READY／NO_ADAPTER，並把看門狗收掉。
      hotspot_wd::closed_gen = hotspot_wd::req_gen;  // §HOTSPOT-REQ-GEN：這一則（含排著、處理中的）不再 arm、不再寫結果
      ++hotspot_wd::req_gen;
      was_running = hotspot_wd::armed && hotspot_wd::running;
      hotspot_wd::armed = false;  // keepalive 不再延長
      hotspot_wd::alive_until = {};  // 看門狗下一輪（最慢 kPoll）醒來先看這個就收工，不會再連
      hotspot_wd::pub_hold = true;
    }
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the client closed its hotspot - "
                    << (was_running ? "stopping the retries and the watchdog for this round (profile kept)" : "nothing was running");
  }

  void vr_hotspot_cancel_pending(std::uint32_t gen) {
    // 審查 11-21／11-22：場次沒送 CLOSED 就結束。
    // 還沒 arm 的只標 closed，connect 在等待迴圈與 arm() 都用 stale_locked，對得上就自己退出。
    // 這一則已經 arm、從這次 arm 起一次都沒連上：比照 vr_hotspot_stop 收掉重試與看門狗（設定檔留著）。
    // 頭盔把熱點關了、client 來不及送 CLOSED 時，不能讓看門狗在 12 秒後重啟網卡。
    // 已經連上過的不改 armed、alive_until，留給跨場延續，活到存活期限。
    // req_gen 已經被更新的 INFO／QUERY／CLOSED 往前推時不動。
    // 判斷與修改都在這把鎖裡。不在持鎖時做 WLAN 呼叫；log 在放鎖之後。
    bool stop_unjoined = false;
    {
      std::lock_guard lk(hotspot_wd::mtx);
      if (gen == 0 || hotspot_wd::req_gen != gen || hotspot_wd::closed_gen == gen) {
        return;
      }
      if (hotspot_wd::armed && hotspot_wd::armed_gen == gen && !hotspot_wd::ever_joined) {
        hotspot_wd::closed_gen = gen;
        ++hotspot_wd::req_gen;
        hotspot_wd::armed = false;  // keepalive 不再延長；進行中的重啟路徑再拿鎖時會看到
        hotspot_wd::alive_until = {};  // 看門狗下一輪（最慢 kPoll；快速加入時 kFastPoll）醒來就收工
        hotspot_wd::pub_hold = true;  // 收工前不可以再改快照
        stop_unjoined = true;
      } else {
        // 還沒 arm，或這次 arm 之後連上過：只讓這一則過期
        hotspot_wd::closed_gen = gen;
      }
    }
    if (stop_unjoined) {
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the session ended before the host joined the hotspot - stopping the retries and the watchdog (profile kept)";
    }
  }

  void vr_hotspot_query(std::uint32_t gen) {
    // 熱點沒開，所以「已連線」的介面一定是連在別的網路上：只要有一張沒連線的無線介面就算可以
    bool ready = false;
    // §HOTSPOT-REQ-GEN：gen 是排程當下的世代（expect 在 round_begin 做完）。還是這一則才標 closed：
    // 排著或還在等介面的舊 INFO 不可以在這個答案之後再 arm 或寫結果。
    // 審查 11-21：這裡再讀全域 req_gen 當自己的世代，會把等待期間新到的 INFO 標成 closed。
    bool stale = false;
    {
      std::lock_guard lk(hotspot_wd::mtx);
      stale = hotspot_wd::req_gen != gen || hotspot_wd::closed_gen == gen;
      if (!stale) {
        hotspot_wd::closed_gen = gen;
      }
    }
    if (stale) {
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] query: a newer hotspot request arrived meanwhile - answer not reported"sv;
      return;
    }
    ensure_wlanapi_loaded();
    if (fn_WlanOpenHandle && fn_WlanCloseHandle && fn_WlanFreeMemory && fn_WlanEnumInterfaces && fn_WlanSetProfile && fn_WlanConnect) {
      HANDLE hClient = nullptr;
      DWORD negotiatedVersion = 0;
      if (fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &negotiatedVersion, &hClient) == ERROR_SUCCESS && hClient) {
        PWLAN_INTERFACE_INFO_LIST ifList = nullptr;
        if (fn_WlanEnumInterfaces(hClient, nullptr, &ifList) == ERROR_SUCCESS && ifList) {
          for (DWORD i = 0; i < ifList->dwNumberOfItems && !ready; ++i) {
            ready = ifList->InterfaceInfo[i].isState != wlan_interface_state_connected;
          }
          fn_WlanFreeMemory(ifList);
        }
        fn_WlanCloseHandle(hClient, nullptr);
      }
    }
    // §HOTSPOT-SUPERSEDE：頭盔明說熱點沒開，上一輪的看門狗沒有東西可連，一併收掉（之後的熱點資訊會重新 arm）
    bool superseded = false;
    const bool published = hotspot_wd::publish_and_supersede(ready ? VIPLE_VR_HS_READY : VIPLE_VR_HS_NO_ADAPTER, gen, true, 0, &superseded);
    BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] query: " << (ready ? "a wireless interface is free (ready)" : "no free wireless interface")
                    << (superseded ? "; the watchdog of the previous round was still running - stopped it" : "")
                    << (published ? "" : "; a newer hotspot request arrived meanwhile - answer not reported");
  }

  void vr_hotspot_connect(uint8_t version, uint8_t auth_type, uint8_t band, uint8_t channel, std::string ssid, std::string key, std::uint32_t req_gen) {
    (void) version;
    (void) channel;
    // §HOTSPOT-ADAPT 第 3 步：走不到 arm() 就離開（沒有 wlanapi、沒有閒著的無線介面、設定檔建不起來）＝這台現在沒有
    // 可以連熱點的介面，放進狀態快照讓頭盔馬上知道（以前只有一行 log，頭盔要空等 45 秒）
    // §HOTSPOT-REQ-GEN：這一則的世代。之後 INFO／QUERY／CLOSED 任一則到了，這一則就過期（不寫快照、不 arm）
    // 審查 11-21：世代是排程當下傳進來的。這裡再讀全域 req_gen，等介面的那幾秒裡新到的 INFO 會被這一則冒用。
    const std::uint32_t gen_at_entry = req_gen;
    // 第三輪審查 C19／C21：設定檔建不起來（介面其實閒著）改報 FAILED＋原因碼，不再報 NO_ADAPTER。NO_ADAPTER 是靜態原因，
    // 頭盔之後只送 QUERY，查詢只看有沒有閒著的介面、回 READY，頭盔清掉紀錄重開熱點、又建不起來，每場循環、退避失效。
    // FAILED 是判定，頭盔照時間退避。其餘提早離開（沒有 wlanapi、開不了控制代碼、列不了介面、挑不到介面）查詢也回
    // NO_ADAPTER，兩邊一致，照舊
    int fail_state = VIPLE_VR_HS_NO_ADAPTER;
    std::uint32_t fail_reason = 0;
    bool status_done = false;
    auto status_guard = util::fail_guard([&status_done, &fail_state, &fail_reason, gen_at_entry]() {
      if (!status_done) {
        // §HOTSPOT-SUPERSEDE：上一輪還在跑的看門狗一併收掉，不讓它蓋掉這個結果、也不讓它繼續動那張網卡
        bool was_running = false;
        if (!hotspot_wd::publish_and_supersede(fail_state, gen_at_entry, false, fail_reason, &was_running)) {
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request (info, query or close) arrived meanwhile - this result is not reported"sv;
        } else if (was_running) {
          BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] the watchdog of the previous round was still running - stopped it"sv;
        }
      }
    });
    ensure_wlanapi_loaded();
    if (!fn_WlanOpenHandle || !fn_WlanCloseHandle || !fn_WlanFreeMemory || !fn_WlanEnumInterfaces ||
        !fn_WlanQueryInterface || !fn_WlanGetAvailableNetworkList || !fn_WlanGetProfile || !fn_WlanSetProfile || !fn_WlanConnect) {
      BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] connect failed err=wlanapi not available"sv;
      SecureZeroMemory(key.data(), key.size());
      return;
    }

    HANDLE hClient = nullptr;
    DWORD negotiatedVersion = 0;
    DWORD res = fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &negotiatedVersion, &hClient);
    if (res != ERROR_SUCCESS || !hClient) {
      BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] connect failed err=" << res;
      SecureZeroMemory(key.data(), key.size());
      return;
    }

    // §HOTSPOT-SUPERSEDE：上一輪的看門狗還在跑、而它那張介面這時列不到＝多半是它剛重啟網卡，介面還在回來的路上
    // （§HOTSPOT-MISSING：可能超過 10 秒）。這時回 NO_ADAPTER，頭盔會當成「這台沒有可用的網卡」關掉熱點，
    // 其實是我們自己造成的暫時狀態。所以每秒重列一次、最多 kEnumRetries 次；這條是背景執行緒，等得起。
    // 介面列得到（只是連著別的網路）、或沒有上一輪，照舊馬上有結果。
    // 第三輪審查 D7：原本等 15 秒，比看門狗自己的寬限（kRestartSettle＝30 秒）短：重啟後介面要二十幾秒才回來時，
    // 熱點資訊若在重啟後幾秒內到，這裡先報 NO_ADAPTER、還把會接手重連的看門狗收掉。改成跟寬限一樣 30 秒；
    // 等的期間新的 INFO／QUERY／CLOSED 一到就放棄（§HOTSPOT-REQ-GEN），不會多擋
    constexpr int kEnumRetries = 30;
    GUID wd_guid {};
    bool wd_alive = false;
    {
      std::lock_guard lk(hotspot_wd::mtx);
      wd_alive = hotspot_wd::armed && hotspot_wd::running;
      wd_guid = hotspot_wd::guid;
    }

    GUID selectedGuid {};
    bool found = false;
    bool already_connected = false;

    for (int enum_try = 0;; ++enum_try) {
      PWLAN_INTERFACE_INFO_LIST ifList = nullptr;
      res = fn_WlanEnumInterfaces(hClient, nullptr, &ifList);
      if (res != ERROR_SUCCESS || !ifList) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] connect failed err=" << res;
        fn_WlanCloseHandle(hClient, nullptr);
        SecureZeroMemory(key.data(), key.size());
        return;
      }

      bool wd_listed = false;
      for (DWORD i = 0; i < ifList->dwNumberOfItems; ++i) {
        const auto &ifInfo = ifList->InterfaceInfo[i];
        if (wd_alive && IsEqualGUID(ifInfo.InterfaceGuid, wd_guid)) {
          wd_listed = true;
        }
        if (ifInfo.isState == wlan_interface_state_connected) {
          DWORD dwSize = 0;
          PWLAN_CONNECTION_ATTRIBUTES pConn = nullptr;
          WLAN_OPCODE_VALUE_TYPE opType;
          if (fn_WlanQueryInterface(hClient, &ifInfo.InterfaceGuid, wlan_intf_opcode_current_connection, nullptr, &dwSize, (PVOID*) &pConn, &opType) == ERROR_SUCCESS && pConn) {
            bool already = false;
            if (pConn->wlanAssociationAttributes.dot11Ssid.uSSIDLength == ssid.size()) {
              if (std::memcmp(pConn->wlanAssociationAttributes.dot11Ssid.ucSSID, ssid.data(), ssid.size()) == 0) {
                already = true;
              }
            }
            fn_WlanFreeMemory(pConn);
            if (already) {
              // §VR-HOTSPOT-RECONNECT（2026-10-31 實測）：已連上通常是 Steam 自己用臨時連線接的（host 上沒有任何設定檔）。
              // 以前這裡直接返回，網卡一斷（拔插、Restart-NetAdapter）就沒有設定檔可以自動重連，多連線少一條直到下一場。
              // 現在照樣把我們的 all-user 設定檔建在這張網卡上（§VR-HOTSPOT-PROFILE：名稱＝SSID、manual，斷線後由看門狗重連），
              // 只是不再主動 WlanConnect。
              BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] already connected - ensuring the reconnect profile"sv;
              selectedGuid = ifInfo.InterfaceGuid;
              found = true;
              already_connected = true;
              break;
            }
          }
          // 目前連到其他網路的介面排除
          continue;
        }

        // 沒有連到其他網路的無線介面就用它。頭盔的熱點是隱藏的（softapmanager create … --hidden，2026-10-30 在頭盔上確認），
        // 掃描清單看不到 SSID，所以不能用「看得到目標 SSID」來挑（不看網卡型號，見專案規則）
        selectedGuid = ifInfo.InterfaceGuid;
        found = true;
        break;
      }

      fn_WlanFreeMemory(ifList);

      if (found || !wd_alive || wd_listed || enum_try >= kEnumRetries) {
        break;
      }
      if (enum_try == 0) {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] no free interface, and the adapter of the previous round is not listed (probably restarting) - waiting up to "
                        << kEnumRetries << " s for it"sv;
      }
      std::this_thread::sleep_for(std::chrono::seconds(1));
      bool stale;
      {
        std::lock_guard lk(hotspot_wd::mtx);
        stale = hotspot_wd::stale_locked(gen_at_entry);
      }
      if (stale) {
        // 等的時候頭盔說熱點關了、或新的 INFO／QUERY 到了：結果歸新的那一則，這裡不再寫結果
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request (info, query or close) arrived while waiting for the adapter - giving up this request"sv;
        status_done = true;
        fn_WlanCloseHandle(hClient, nullptr);
        SecureZeroMemory(key.data(), key.size());
        return;
      }
      // 重啟前開的控制代碼可能列不到回來的介面（§HOTSPOT-MISSING 同一個理由）：換一個新的
      HANDLE h2 = nullptr;
      DWORD ver2 = 0;
      if (fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &ver2, &h2) == ERROR_SUCCESS && h2) {
        fn_WlanCloseHandle(hClient, nullptr);
        hClient = h2;
      }
    }

    if (!found) {
      BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] connect failed err=no suitable interface found"sv;
      fn_WlanCloseHandle(hClient, nullptr);
      SecureZeroMemory(key.data(), key.size());
      return;
    }

    // 建立或更新 all-user 設定檔（§VR-HOTSPOT-PROFILE：名稱＝SSID，WPA2/WPA3-Personal，手動連線）
    const std::wstring profileNameW = utf_utils::from_utf8(ssid);
    // §REVIEW-1215 R013：覆寫前先用 WlanGetProfile 查同名設定檔；只有符合 VipleStream 建立的 manual／hidden／WPA2/WPA3-PSK
    // 結構才允許更新，避免 client 用同 SSID 改掉主機既有的全使用者 Wi-Fi 設定檔。
    // 對不上（或查不到狀態）時不覆寫、也不報失敗：同名設定檔可能是 Steam 或使用者自己建的，直接沿用它連線——
    // 用主機自己原有的設定檔連上同名網路沒有改動任何東西；報失敗反而會讓原本連得上的熱點從此連不上。
    bool keep_existing_profile = false;
    {
      LPWSTR existingXml = nullptr;
      DWORD existingFlags = 0;
      DWORD grantedAccess = 0;
      const DWORD getRes = fn_WlanGetProfile(hClient, &selectedGuid, profileNameW.c_str(), nullptr, &existingXml, &existingFlags, &grantedAccess);
      bool refuse_overwrite = false;
      if (getRes == ERROR_SUCCESS) {
        if (!existingXml) {
          refuse_overwrite = true;
        } else {
          auto has = [existingXml](const wchar_t *marker) {
            return wcsstr(existingXml, marker) != nullptr;
          };
          const bool ours =
            has(L"<connectionMode>manual</connectionMode>") &&
            has(L"<nonBroadcast>true</nonBroadcast>") &&
            has(L"<connectionType>ESS</connectionType>") &&
            has(L"<encryption>AES</encryption>") &&
            has(L"<useOneX>false</useOneX>") &&
            has(L"<keyType>passPhrase</keyType>") &&
            (has(L"<authentication>WPA2PSK</authentication>") || has(L"<authentication>WPA3SAE</authentication>"));
          // 查回的 XML 可能含金鑰，檢查完先抹除再釋放
          SecureZeroMemory(existingXml, (wcslen(existingXml) + 1) * sizeof(wchar_t));
          fn_WlanFreeMemory(existingXml);
          if (!ours) {
            refuse_overwrite = true;
          }
        }
      } else if (getRes != ERROR_NOT_FOUND && getRes != ERROR_FILE_NOT_FOUND) {
        refuse_overwrite = true;
      }
      if (refuse_overwrite) {
        keep_existing_profile = true;
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] an existing profile with the same name is not ours or couldn't be verified (err="sv << getRes
                           << ") - not overwriting it, using it as it is"sv;
      }
    }

    const std::string authStr = (auth_type == VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE) ? "WPA3SAE" : "WPA2PSK";
    // §REVIEW-1215 R013：直接逐段寫入最終緩衝，避免 xml_escape(key)／operator+ 的暫存物件把金鑰留在 heap
    auto append_xml_escaped = [](std::string &out, const std::string &s) {
      for (char ch : s) {
        switch (ch) {
          case '&': out += "&amp;"; break;
          case '<': out += "&lt;"; break;
          case '>': out += "&gt;"; break;
          case '"': out += "&quot;"; break;
          case '\'': out += "&apos;"; break;
          default: out += ch;
        }
      }
    };
    std::string profileXml;
    profileXml.reserve(1024 + ssid.size() * 6 + key.size() * 6);
    profileXml +=
      "<?xml version=\"1.0\"?>\n"
      "<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n"
      "    <name>";
    append_xml_escaped(profileXml, ssid);
    profileXml +=
      "</name>\n"
      "    <SSIDConfig>\n"
      "        <SSID>\n"
      "            <name>";
    append_xml_escaped(profileXml, ssid);
    profileXml +=
      "</name>\n"
      "        </SSID>\n"
      "        <nonBroadcast>true</nonBroadcast>\n"
      "    </SSIDConfig>\n"
      "    <connectionType>ESS</connectionType>\n"
      "    <connectionMode>manual</connectionMode>\n"
      "    <MSM>\n"
      "        <security>\n"
      "            <authEncryption>\n"
      "                <authentication>";
    profileXml += authStr;
    profileXml +=
      "</authentication>\n"
      "                <encryption>AES</encryption>\n"
      "                <useOneX>false</useOneX>\n"
      "            </authEncryption>\n"
      "            <sharedKey>\n"
      "                <keyType>passPhrase</keyType>\n"
      "                <protected>false</protected>\n"
      "                <keyMaterial>";
    append_xml_escaped(profileXml, key);
    profileXml +=
      "</keyMaterial>\n"
      "            </sharedKey>\n"
      "        </security>\n"
      "    </MSM>\n"
      "</WLANProfile>\n";

    std::wstring profileXmlW = utf_utils::from_utf8(profileXml);
    DWORD reasonCode = 0;
    DWORD setRes = ERROR_SUCCESS;
    if (!keep_existing_profile) {
      setRes = fn_WlanSetProfile(hClient, &selectedGuid, 0, profileXmlW.c_str(), nullptr, TRUE, nullptr, &reasonCode);
    }

    // 呼叫完畢後立即覆寫抹除包含金鑰之 XML 字串記憶體
    SecureZeroMemory(profileXml.data(), profileXml.size());
    SecureZeroMemory(profileXmlW.data(), profileXmlW.size() * sizeof(wchar_t));

    if (setRes != ERROR_SUCCESS) {
      // C19／C21：介面是閒著的，只是設定檔被拒（例如網卡不支援 WPA3-SAE）：報 FAILED＋原因碼（沒有 WLAN 原因碼就放 setRes）
      fail_state = VIPLE_VR_HS_FAILED;
      fail_reason = reasonCode ? reasonCode : setRes;
      BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] connect failed: profile rejected err=" << setRes << " reason=" << hotspot_wd::reason_text(reasonCode)
                         << " auth=" << authStr << " - reporting failed";
      fn_WlanCloseHandle(hClient, nullptr);
      SecureZeroMemory(key.data(), key.size());
      return;
    }

    BOOST_LOG(info) << (keep_existing_profile ? "[VIPLE-VR-HOTSPOT] existing profile kept"sv : "[VIPLE-VR-HOTSPOT] profile set"sv);
    // §VR-HOTSPOT-PROFILE：舊版留下的那一份（auto、名稱 Steam 不認）拿掉
    if (fn_WlanDeleteProfile && fn_WlanDeleteProfile(hClient, &selectedGuid, hotspot_wd::kLegacyProfile, nullptr) == ERROR_SUCCESS) {
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] removed the old auto-connect profile (VipleStream-Frame)"sv;
    }
    status_done = true;
    if (!hotspot_wd::arm(selectedGuid, ssid, gen_at_entry, already_connected)) {
      // 這一則熱點資訊還在處理（或還排著）時頭盔就說熱點關了、或新的 INFO／QUERY 到了：以後到的為準，不啟動看門狗、不寫快照
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] a newer hotspot request (info, query or close) arrived while the profile was being set - not starting the watchdog"sv;
    }
    if (already_connected) {
      fn_WlanCloseHandle(hClient, nullptr);
      SecureZeroMemory(key.data(), key.size());
      return;
    }

    // §VR-HOTSPOT-YIELD：這裡不再立刻 WlanConnect。熱點多半這時才被頭盔開起來（約 3 秒後才出現），這一次一定落空，
    // 還會擋住 Steam 自己的連線嘗試；改由看門狗先聽 kHold，沒有別人在連才照 FASTJOIN 連。

    fn_WlanCloseHandle(hClient, nullptr);
    SecureZeroMemory(key.data(), key.size());
  }
}  // namespace platf
