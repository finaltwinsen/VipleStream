#include "Limelight-internal.h"

#ifdef VIPLE_MPQUIC

#include "PlatformNetIf.h"

#include <string.h>

const char* lcNetIfTypeName(int type) {
    switch (type) {
        case LC_NETIF_TYPE_ETHERNET: return "Ethernet";
        case LC_NETIF_TYPE_WIFI:     return "Wi-Fi";
        case LC_NETIF_TYPE_CELLULAR: return "Cellular";
        case LC_NETIF_TYPE_LOOPBACK: return "Loopback";
        case LC_NETIF_TYPE_VPN:      return "VPN";
        case LC_NETIF_TYPE_VIRTUAL:  return "Virtual";
        default:                     return "Unknown";
    }
}

#ifdef _WIN32

#include <winsock2.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>

#pragma comment(lib, "iphlpapi.lib")

// §SINGLE-INST-NET: 用 adapter Description (driver 名稱) 辨識
// 純虛擬（host-internal）網路介面。這些介面的 IfType 通常報為
// IF_TYPE_ETHERNET_CSMACD (6)，跟實體 Ethernet 一模一樣，
// 無法光靠 IfType 區分。
//
// 注意：USB tethering (UsbNcm / RNDIS) 不在此列——它們是透過
// 實體 USB 線提供的真實網路連線，具備完整路由能力。能不能到達
// 特定 server 應該由可達性探測決定，不該在介面分類階段就擋掉。
static bool isVirtualAdapterByDescription(const WCHAR* desc) {
    if (!desc) return false;
    // Hyper-V virtual switches (WSL, Default Switch, etc.)
    if (wcsstr(desc, L"Hyper-V") != NULL) return true;
    // VMware virtual adapters
    if (wcsstr(desc, L"VMware") != NULL) return true;
    // VirtualBox Host-Only
    if (wcsstr(desc, L"VirtualBox") != NULL) return true;
    // Docker / WSL2 internal
    if (wcsstr(desc, L"vEthernet") != NULL) return true;
    return false;
}

// Description-based VPN detection for adapters that don't use
// standard IfType values (Tailscale uses a WinTun adapter that
// reports as IF_TYPE_PROP_VIRTUAL, not IF_TYPE_TUNNEL).
static bool isVpnAdapterByDescription(const WCHAR* desc) {
    if (!desc) return false;
    if (wcsstr(desc, L"Tailscale") != NULL) return true;
    if (wcsstr(desc, L"WireGuard") != NULL) return true;
    if (wcsstr(desc, L"Cloudflare") != NULL) return true;
    if (wcsstr(desc, L"ZeroTier") != NULL) return true;
    return false;
}

static int classifyWindowsAdapter(DWORD ifType, const WCHAR* description) {
    // Description-based check catches adapters that report IfType=6
    // (Ethernet) but are actually virtual/USB. Must run before the
    // IfType switch so these don't get misclassified as Ethernet.
    if (isVirtualAdapterByDescription(description))
        return LC_NETIF_TYPE_VIRTUAL;

    // VPN adapters often use non-standard IfType values; classify
    // by description so they appear as LC_NETIF_TYPE_VPN and are
    // eligible for multipath via alt-peer.
    if (isVpnAdapterByDescription(description))
        return LC_NETIF_TYPE_VPN;

    switch (ifType) {
        case IF_TYPE_ETHERNET_CSMACD:
        case IF_TYPE_GIGABITETHERNET:
        case IF_TYPE_FASTETHER:
            return LC_NETIF_TYPE_ETHERNET;
        case IF_TYPE_IEEE80211:
            return LC_NETIF_TYPE_WIFI;
        case IF_TYPE_SOFTWARE_LOOPBACK:
            return LC_NETIF_TYPE_LOOPBACK;
        case IF_TYPE_TUNNEL:
        case IF_TYPE_PPP:
            return LC_NETIF_TYPE_VPN;
        case IF_TYPE_WWANPP:
        case IF_TYPE_WWANPP2:
            return LC_NETIF_TYPE_CELLULAR;
        default:
            return LC_NETIF_TYPE_UNKNOWN;
    }
}

int lcEnumNetInterfaces(PLC_NET_INTERFACE out, int maxCount) {
    PIP_ADAPTER_ADDRESSES adapterList = NULL;
    PIP_ADAPTER_ADDRESSES adapter;
    ULONG bufLen = 15000;
    ULONG ret;
    int count = 0;

    adapterList = (PIP_ADAPTER_ADDRESSES)malloc(bufLen);
    if (!adapterList) return -1;

    // §REVIEW-1215 SV-R079：不成立——沒帶 GAA_FLAG_INCLUDE_PREFIX 不會讓下面讀的 OnLinkPrefixLength 變成 0：那個旗標管的是
    // FirstPrefix 清單。Windows client 的 log 實際印過 `§MP-ONLINK: if … /24`（前綴非 0，§MP-ONLINK 有生效）
    ret = GetAdaptersAddresses(
        AF_UNSPEC,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
        NULL, adapterList, &bufLen);

    if (ret == ERROR_BUFFER_OVERFLOW) {
        free(adapterList);
        adapterList = (PIP_ADAPTER_ADDRESSES)malloc(bufLen);
        if (!adapterList) return -1;
        ret = GetAdaptersAddresses(
            AF_UNSPEC,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
            NULL, adapterList, &bufLen);
    }

    if (ret != NO_ERROR) {
        free(adapterList);
        return -1;
    }

    for (adapter = adapterList; adapter && count < maxCount; adapter = adapter->Next) {
        PIP_ADAPTER_UNICAST_ADDRESS unicast;
        int ifType;

        if (adapter->OperStatus != IfOperStatusUp)
            continue;

        ifType = classifyWindowsAdapter(adapter->IfType, adapter->Description);
        // Hyper-V 外部交換器：實體網卡的位址搬到 vEthernet 上，它有預設閘道，就是這台真正對外的網路。
        // 純本機的（WSL、Default Switch、內部交換器）沒有閘道，照舊當虛擬網卡略過。
        if (ifType == LC_NETIF_TYPE_VIRTUAL && adapter->FirstGatewayAddress != NULL)
            ifType = LC_NETIF_TYPE_ETHERNET;
        if (ifType == LC_NETIF_TYPE_LOOPBACK)
            continue;

        for (unicast = adapter->FirstUnicastAddress;
             unicast && count < maxCount;
             unicast = unicast->Next) {
            struct sockaddr* sa = unicast->Address.lpSockaddr;

            if (sa->sa_family != AF_INET && sa->sa_family != AF_INET6)
                continue;
            // Skip link-local IPv6
            if (sa->sa_family == AF_INET6) {
                struct sockaddr_in6* sin6 = (struct sockaddr_in6*)sa;
                if (IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr))
                    continue;
            }

            memset(&out[count], 0, sizeof(out[count]));
            WideCharToMultiByte(CP_UTF8, 0, adapter->FriendlyName, -1,
                                out[count].name, LC_NETIF_MAX_NAME, NULL, NULL);
            // §REVIEW-1215 R079：介面名稱轉成 UTF-8 超過緩衝區時 WideCharToMultiByte 會失敗，而且不保證補結尾；
            // 強制收尾，後面把 name 當 C 字串用才不會讀過界（同一張網卡每次列舉截出來的名稱都一樣）。
            out[count].name[LC_NETIF_MAX_NAME - 1] = 0;
            // §REVIEW-1103：IPv6 位址要用 IPv6 的介面索引與 metric（停用 IPv4 的介面 IfIndex 是 0）
            out[count].index = (int)adapter->IfIndex;
            if (sa->sa_family == AF_INET6 && adapter->Ipv6IfIndex != 0)
                out[count].index = (int)adapter->Ipv6IfIndex;
            out[count].type = ifType;
            out[count].family = sa->sa_family;
            memcpy(&out[count].addr, sa, unicast->Address.iSockaddrLength);
            out[count].addrLen = (SOCKADDR_LEN)unicast->Address.iSockaddrLength;
            out[count].metric = (int)(sa->sa_family == AF_INET6 ? adapter->Ipv6Metric : adapter->Ipv4Metric);
            out[count].up = true;
            out[count].preferred = (unicast->DadState == IpDadStatePreferred);
            out[count].prefixLen = (int)unicast->OnLinkPrefixLength;
            count++;
        }
    }

    free(adapterList);
    return count;
}

#elif defined(__ANDROID__)

// Android: interface enumeration done via JNI in MultiNetworkAdapter.java.
// This stub returns 0 interfaces; the real list is provided by the Java
// layer and injected via lcSetNetInterfacesFromJni().

static LC_NET_INTERFACE s_jniInterfaces[LC_NETIF_MAX_COUNT];
static int s_jniInterfaceCount = 0;
// §REVIEW-1103：JNI 執行緒寫、串流執行緒讀，網路切換瞬間會讀到半新半舊的清單；加鎖。
static pthread_mutex_t s_jniInterfacesLock = PTHREAD_MUTEX_INITIALIZER;

void lcSetNetInterfacesFromJni(PLC_NET_INTERFACE interfaces, int count) {
    if (count > LC_NETIF_MAX_COUNT)
        count = LC_NETIF_MAX_COUNT;
    if (count < 0)
        count = 0;
    pthread_mutex_lock(&s_jniInterfacesLock);
    memcpy(s_jniInterfaces, interfaces, count * sizeof(LC_NET_INTERFACE));
    s_jniInterfaceCount = count;
    pthread_mutex_unlock(&s_jniInterfacesLock);
}

int lcEnumNetInterfaces(PLC_NET_INTERFACE out, int maxCount) {
    pthread_mutex_lock(&s_jniInterfacesLock);
    int count = s_jniInterfaceCount;
    if (count > maxCount)
        count = maxCount;
    memcpy(out, s_jniInterfaces, count * sizeof(LC_NET_INTERFACE));
    pthread_mutex_unlock(&s_jniInterfacesLock);
    return count;
}

#else
// POSIX (Linux, macOS, etc.)

#include <ifaddrs.h>
#include <net/if.h>
#include <sys/ioctl.h>

#ifdef __linux__
#include <linux/wireless.h>
#endif

static int classifyPosixInterface(const char* name, unsigned int flags) {
    if (flags & IFF_LOOPBACK)
        return LC_NETIF_TYPE_LOOPBACK;

#ifdef __linux__
    // Try wireless ioctl to distinguish WiFi from Ethernet
    {
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock >= 0) {
            struct iwreq wrq;
            memset(&wrq, 0, sizeof(wrq));
            strncpy(wrq.ifr_name, name, IFNAMSIZ - 1);
            if (ioctl(sock, SIOCGIWNAME, &wrq) == 0) {
                close(sock);
                return LC_NETIF_TYPE_WIFI;
            }
            close(sock);
        }
    }

    // Check sysfs for cellular (wwan) interfaces
    {
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/net/%s/type", name);
        FILE* f = fopen(path, "r");
        if (f) {
            int type = 0;
            if (fscanf(f, "%d", &type) == 1 && type == 512) {
                fclose(f);
                return LC_NETIF_TYPE_CELLULAR;
            }
            fclose(f);
        }
    }
#endif

    if (strncmp(name, "tun", 3) == 0 || strncmp(name, "tap", 3) == 0 ||
        strncmp(name, "wg", 2) == 0 || strncmp(name, "tailscale", 9) == 0)
        return LC_NETIF_TYPE_VPN;

    return LC_NETIF_TYPE_ETHERNET;
}

// §MP-ONLINK：由 netmask 算前綴長度（連續 1 位元數）；未知回 0。
static int netmaskPrefixLen(const struct sockaddr* mask) {
    const unsigned char* p;
    int len, bits = 0;

    if (!mask)
        return 0;
    if (mask->sa_family == AF_INET) {
        p = (const unsigned char*)&((const struct sockaddr_in*)mask)->sin_addr;
        len = 4;
    } else if (mask->sa_family == AF_INET6) {
        p = (const unsigned char*)&((const struct sockaddr_in6*)mask)->sin6_addr;
        len = 16;
    } else {
        return 0;
    }
    for (int i = 0; i < len; i++) {
        unsigned char b = p[i];
        while (b & 0x80) {
            bits++;
            b = (unsigned char)(b << 1);
        }
        if (p[i] != 0xFF)
            break;
    }
    return bits;
}

int lcEnumNetInterfaces(PLC_NET_INTERFACE out, int maxCount) {
    struct ifaddrs* ifList = NULL;
    struct ifaddrs* ifa;
    int count = 0;

    if (getifaddrs(&ifList) != 0)
        return -1;

    for (ifa = ifList; ifa && count < maxCount; ifa = ifa->ifa_next) {
        int ifType;
        SOCKADDR_LEN saLen;

        if (!ifa->ifa_addr)
            continue;
        if (!(ifa->ifa_flags & IFF_UP) || !(ifa->ifa_flags & IFF_RUNNING))
            continue;
        if (ifa->ifa_addr->sa_family != AF_INET && ifa->ifa_addr->sa_family != AF_INET6)
            continue;

        // Skip link-local IPv6
        if (ifa->ifa_addr->sa_family == AF_INET6) {
            struct sockaddr_in6* sin6 = (struct sockaddr_in6*)ifa->ifa_addr;
            if (IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr))
                continue;
        }

        ifType = classifyPosixInterface(ifa->ifa_name, ifa->ifa_flags);
        if (ifType == LC_NETIF_TYPE_LOOPBACK)
            continue;

        saLen = (ifa->ifa_addr->sa_family == AF_INET)
            ? (SOCKADDR_LEN)sizeof(struct sockaddr_in)
            : (SOCKADDR_LEN)sizeof(struct sockaddr_in6);

        memset(&out[count], 0, sizeof(out[count]));
        PltSafeStrcpy(out[count].name, sizeof(out[count].name), ifa->ifa_name);
        out[count].index = (int)if_nametoindex(ifa->ifa_name);
        out[count].type = ifType;
        out[count].family = ifa->ifa_addr->sa_family;
        memcpy(&out[count].addr, ifa->ifa_addr, saLen);
        out[count].addrLen = saLen;
        out[count].metric = 0;
        out[count].up = true;
        out[count].preferred = true;
        out[count].prefixLen = netmaskPrefixLen(ifa->ifa_netmask);
        count++;
    }

    freeifaddrs(ifList);
    return count;
}

#endif // platform

#endif // VIPLE_MPQUIC
