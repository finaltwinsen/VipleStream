#pragma once

#ifdef VIPLE_MPQUIC

#include "Platform.h"
#include "PlatformSockets.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LC_NETIF_MAX_NAME 64
#define LC_NETIF_MAX_COUNT 16

#define LC_NETIF_TYPE_UNKNOWN   0
#define LC_NETIF_TYPE_ETHERNET  1
#define LC_NETIF_TYPE_WIFI      2
#define LC_NETIF_TYPE_CELLULAR  3
#define LC_NETIF_TYPE_LOOPBACK  4
#define LC_NETIF_TYPE_VPN       5
#define LC_NETIF_TYPE_VIRTUAL   6  // Hyper-V, UsbNcm, VMware, etc.

typedef struct _LC_NET_INTERFACE {
    char name[LC_NETIF_MAX_NAME];
    int index;
    int type;
    int family;
    struct sockaddr_storage addr;
    SOCKADDR_LEN addrLen;
    int metric;
    bool up;
    bool preferred;
    // §MP-ONLINK：本機位址的子網路前綴長度（0 = 未知，例如 Android JNI 未填）
    int prefixLen;
    // §CELL-BIND：Android 的 Network handle（Java 端 Network.getNetworkHandle()）。0 = 沒有
    //（桌面端與 VPN 恆 0：socket 走系統預設的路由）。
    uint64_t netHandle;
    // §CELL-BIND：這條網路計量（沒有 NET_CAPABILITY_NOT_METERED）。桌面端恆 false。
    bool metered;
} LC_NET_INTERFACE, *PLC_NET_INTERFACE;

// Enumerate all usable network interfaces on this host.
// Returns the number of interfaces written to `out` (up to `maxCount`),
// or -1 on error. Only returns interfaces that are up and have an
// address assigned.
int lcEnumNetInterfaces(PLC_NET_INTERFACE out, int maxCount);

// Get a human-readable description for a network interface type.
const char* lcNetIfTypeName(int type);

#ifdef __ANDROID__
// Android-only: inject network interface list from Java JNI layer.
// Must be called before lcEnumNetInterfaces() to populate the list.
void lcSetNetInterfacesFromJni(PLC_NET_INTERFACE interfaces, int count);
#endif

#ifdef __cplusplus
}
#endif

#endif // VIPLE_MPQUIC
