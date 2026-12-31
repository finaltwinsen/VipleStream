// 自成一檔：common-c 的 PlatformSockets.h 在 Windows 會改掉 errno 巨集，不要帶進 session.cpp
#include "netpathcount.h"

#ifdef VIPLE_MPQUIC
#include <Limelight.h>
extern "C" {
#include <PlatformNetIf.h>
}

int countUsableNetPaths()
{
    static LC_NET_INTERFACE ifs[LC_NETIF_MAX_COUNT];  // 只在連線執行緒呼叫；每筆有 200 多位元組，不放堆疊
    const int n = lcEnumNetInterfaces(ifs, LC_NETIF_MAX_COUNT);
    int seen[LC_NETIF_MAX_COUNT];
    int count = 0;
    for (int i = 0; i < n; i++) {
        const bool usable = ifs[i].type == LC_NETIF_TYPE_ETHERNET || ifs[i].type == LC_NETIF_TYPE_WIFI ||
                            ifs[i].type == LC_NETIF_TYPE_CELLULAR || ifs[i].type == LC_NETIF_TYPE_VPN;
        if (!usable || ifs[i].family != AF_INET) {
            continue;
        }
        const unsigned char* ip = (const unsigned char*)&((const struct sockaddr_in*)&ifs[i].addr)->sin_addr;
        if (ip[0] == 169 && ip[1] == 254) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < count; j++) {
            dup = dup || seen[j] == ifs[i].index;
        }
        if (!dup) {
            seen[count++] = ifs[i].index;
        }
    }
    return count;
}
#else
int countUsableNetPaths() { return 0; }
#endif
