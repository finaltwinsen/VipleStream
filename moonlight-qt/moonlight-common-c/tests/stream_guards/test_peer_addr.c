// §RTP-PEER-GATE 的測試：真的 PlatformSockets.c 有沒有給出來源位址、位址的比對。socket 只綁 127.0.0.1。
#include "Limelight-internal.h"

#include <stdio.h>
#include <string.h>

CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static struct sockaddr_storage addr(int family, const char* text) {
    struct sockaddr_storage s;
    memset(&s, 0, sizeof(s));
    s.ss_family = (unsigned short)family;
    CHECK(inet_pton(family, text, family == AF_INET ? (void*)&((struct sockaddr_in*)&s)->sin_addr
                                                    : (void*)&((struct sockaddr_in6*)&s)->sin6_addr) == 1);
    return s;
}

static bool other(int fa, const char* a, int fb, const char* b) {
    const struct sockaddr_storage x = addr(fa, a), y = addr(fb, b);
    return isFromOtherHost(&x, &y);
}

static bool lan(int family, const char* text) {
    struct sockaddr_storage s = addr(family, text);
    return isLanOrLoopbackAddress(&s);
}

int main(void) {
    struct sockaddr_storage from, none;
    struct sockaddr_in self;
    SOCKADDR_LEN len = sizeof(self);
    SOCKET rx, tx;
    char buf[16];
    int mode;
#if defined(LC_WINDOWS)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    CHECK(!other(AF_INET, "10.0.0.5", AF_INET, "10.0.0.5"));
    CHECK(other(AF_INET, "10.0.0.6", AF_INET, "10.0.0.5"));
    CHECK(!other(AF_INET6, "fe80::1", AF_INET6, "fe80::1"));
    CHECK(other(AF_INET6, "fe80::2", AF_INET6, "fe80::1"));
    CHECK(!other(AF_INET, "10.0.0.5", AF_INET6, "fe80::1"));  // 看不出來就不算別人
    memset(&none, 0, sizeof(none));
    from = addr(AF_INET, "10.0.0.5");
    CHECK(!isFromOtherHost(&none, &from));

    CHECK(lan(AF_INET, "10.1.2.3"));
    CHECK(lan(AF_INET, "192.168.0.1"));
    CHECK(lan(AF_INET, "127.0.0.1"));
    CHECK(lan(AF_INET6, "::1"));
    CHECK(lan(AF_INET6, "fd00::1"));
    CHECK(!lan(AF_INET, "100.64.0.1"));
    CHECK(!lan(AF_INET, "203.0.113.9"));
    CHECK(!lan(AF_INET6, "2001:db8::1"));

    rx = socket(AF_INET, SOCK_DGRAM, 0);
    tx = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&self, 0, sizeof(self));
    self.sin_family = AF_INET;
    self.sin_addr.s_addr = htonl(0x7F000001);
    CHECK(bind(rx, (struct sockaddr*)&self, sizeof(self)) == 0);
    CHECK(getsockname(rx, (struct sockaddr*)&self, &len) == 0);
    CHECK(setNonFatalRecvTimeoutMs(rx, 100) == 0);
    for (mode = 0; mode < 2; mode++) {
        const struct sockaddr_storage me = addr(AF_INET, "127.0.0.1");
        memset(&from, 0xFF, sizeof(from));
        CHECK(sendto(tx, "abc", 3, 0, (struct sockaddr*)&self, sizeof(self)) == 3);
        CHECK(recvUdpSocketFrom(rx, buf, sizeof(buf), mode == 1, &from) == 3);
        CHECK(from.ss_family == AF_INET && !isFromOtherHost(&from, &me));
        CHECK(recvUdpSocketFrom(rx, buf, sizeof(buf), mode == 1, &from) == 0);  // 逾時
        CHECK(from.ss_family == 0);
        CHECK(sendto(tx, "abcd", 4, 0, (struct sockaddr*)&self, sizeof(self)) == 4);
        CHECK(recvUdpSocket(rx, buf, sizeof(buf), mode == 1) == 4);
    }
    closeSocket(rx);
    closeSocket(tx);
    printf("peer address: %s: %d checks, %d failed\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
