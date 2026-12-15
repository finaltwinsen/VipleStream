/**
 * VipleStream: UDP Hole Punch Implementation
 *
 * Client sends SYN → Server replies ACK → Client sends CONFIRM.
 * After this exchange, both NATs have bidirectional UDP mappings
 * and ENet can connect through the punched hole.
 */

#include "Limelight-internal.h"
#include "HolePunch.h"

#include <string.h>
#include <stddef.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <unistd.h>
  #include <fcntl.h>
#endif

#define PUNCH_SEND_INTERVAL_MS 200
#define PUNCH_MAX_ATTEMPTS 25  /* 25 * 200ms = 5 seconds */

/* See HolePunch.h — used by ControlStream.c to re-bind the ENet client
 * socket to the same local port, preserving the NAT pinhole. */
unsigned short LocalControlPort = 0;

int isHolePunchPacket(const void *data, int len) {
    if (!data || len < (int)sizeof(HOLEPUNCH_PACKET)) return 0;
    const HOLEPUNCH_PACKET *pkt = (const HOLEPUNCH_PACKET *)data;
    return (pkt->magic == HOLEPUNCH_MAGIC && pkt->version == HOLEPUNCH_VERSION);
}

static uint32_t getTimestampMs(void) {
    return (uint32_t)PltGetMillis();
}

int LiHolePunch(const char *serverAddr, unsigned short serverPort,
                const uint8_t *serverUuid, const uint8_t *clientUuid,
                int timeoutMs) {
    SOCKET sock;
    struct addrinfo hints, *res = NULL;
    char portStr[8];
    int err = -1;
    HOLEPUNCH_PACKET pkt;
    char recvBuf[256];

    // 新連線或重試前先將殘留 port 歸零，防止未成功 punch 時殘留舊 port
    // §REVIEW-1215 R078：不成立——這裡清的是「上一次呼叫」留下的埠。這一次沒等到 ACK 時 LocalControlPort 仍留著剛綁的埠
    // 沒有害處：SYN 已經從這個埠送出去，NAT 的對外映射還在，ENet 沿用它反而吃得到；綁不上時 startControlStream 會退回
    // OS 指派的埠。
    LocalControlPort = 0;

    if (!serverAddr || serverPort == 0 || !serverUuid || !clientUuid) {
        Limelog("[PUNCH] Invalid parameters\n");
        return -1;
    }

    Limelog("[PUNCH] Attempting hole punch to %s:%d\n", serverAddr, serverPort);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    snprintf(portStr, sizeof(portStr), "%u", serverPort);
    if (getaddrinfo(serverAddr, portStr, &hints, &res) != 0 || !res) {
        Limelog("[PUNCH] Failed to resolve %s\n", serverAddr);
        return -2;
    }

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        freeaddrinfo(res);
        return -3;
    }

    /* Explicitly bind to an OS-chosen ephemeral port and read it back via
     * getsockname. ControlStream.c later binds ENet to this same port so
     * the NAT mapping opened by the punch covers the streaming traffic. */
    {
        struct sockaddr_in bindAddr;
        memset(&bindAddr, 0, sizeof(bindAddr));
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = INADDR_ANY;
        bindAddr.sin_port = 0;
        if (bind(sock, (struct sockaddr *)&bindAddr, sizeof(bindAddr)) == 0) {
            struct sockaddr_in assigned;
            SOCKADDR_LEN alen = sizeof(assigned);
            if (getsockname(sock, (struct sockaddr *)&assigned, &alen) == 0) {
                LocalControlPort = ntohs(assigned.sin_port);
                Limelog("[PUNCH] Bound punch socket to local port %u (ENet will reuse)\n",
                        LocalControlPort);
            }
        }
    }

    /* Set receive timeout */
#ifdef _WIN32
    {
        DWORD tv = PUNCH_SEND_INTERVAL_MS;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    }
#else
    {
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = PUNCH_SEND_INTERVAL_MS * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
#endif

    /* Build SYN packet */
    memset(&pkt, 0, sizeof(pkt));
    pkt.magic = HOLEPUNCH_MAGIC;
    pkt.version = HOLEPUNCH_VERSION;
    pkt.type = HOLEPUNCH_SYN;
    memcpy(pkt.serverUuid, serverUuid, 16);
    memcpy(pkt.clientUuid, clientUuid, 16);

    int maxAttempts = timeoutMs / PUNCH_SEND_INTERVAL_MS;
    if (maxAttempts < 5) maxAttempts = 5;
    if (maxAttempts > PUNCH_MAX_ATTEMPTS) maxAttempts = PUNCH_MAX_ATTEMPTS;

    for (int i = 0; i < maxAttempts; i++) {
        pkt.timestamp = getTimestampMs();

        /* Send SYN */
        sendto(sock, (const char *)&pkt, sizeof(pkt), 0,
               res->ai_addr, (int)res->ai_addrlen);

        /* Wait for ACK */
        // §REVIEW-1215 R078：不修——ACK 只比對 UUID、不看來源位址，也沒有每次嘗試的 nonce，區網上看得到 SYN 的人可以
        // 偽造或重放。加 nonce 要改封包內容，已發佈的 server 不會帶回來；比對來源位址則會擋掉多網卡或 hairpin NAT 下
        // server 從另一個位址回 ACK 的情況，要有實際的 NAT 環境才驗得了。偽造成功的後果只是誤判打洞成功，
        // 之後 ENet 連不上、照一般連線失敗處理，拿不到場次金鑰。
        int n = recvfrom(sock, recvBuf, sizeof(recvBuf), 0, NULL, NULL);
        /* §REVIEW-1103：現有 server 的 ACK 只回前 38 bytes（不含 timestamp），
         * 要求完整 42 bytes 會讓打洞永遠失敗。這裡只讀到 UUID，到 timestamp 之前就夠，
         * 新舊 server（38 或 42 bytes）都吃。 */
        if (n >= (int)offsetof(HOLEPUNCH_PACKET, timestamp)) {
            HOLEPUNCH_PACKET *resp = (HOLEPUNCH_PACKET *)recvBuf;
            if (resp->magic == HOLEPUNCH_MAGIC &&
                resp->version == HOLEPUNCH_VERSION &&
                resp->type == HOLEPUNCH_ACK) {

                /* 核對 UUID 防止網路非預期封包或冒充攻擊 (CWE-345/CWE-287) */
                if (memcmp(resp->serverUuid, serverUuid, 16) != 0 ||
                    memcmp(resp->clientUuid, clientUuid, 16) != 0) {
                    continue;
                }

                uint32_t rtt = getTimestampMs() - pkt.timestamp;
                Limelog("[PUNCH] Received ACK (RTT=%ums, attempt=%d)\n", rtt, i + 1);

                /* Send CONFIRM */
                pkt.type = HOLEPUNCH_CONFIRM;
                pkt.timestamp = getTimestampMs();
                sendto(sock, (const char *)&pkt, sizeof(pkt), 0,
                       res->ai_addr, (int)res->ai_addrlen);

                /* Send a few more CONFIRMs to be safe */
                for (int j = 0; j < 3; j++) {
                    PltSleepMs(50);
                    sendto(sock, (const char *)&pkt, sizeof(pkt), 0,
                           res->ai_addr, (int)res->ai_addrlen);
                }

                Limelog("[PUNCH] Hole punch SUCCESS to %s:%d\n", serverAddr, serverPort);
                err = 0;
                goto Exit;
            }
        }
    }

    Limelog("[PUNCH] Hole punch FAILED (no ACK after %d attempts)\n", maxAttempts);
    err = -4;

Exit:
    closeSocket(sock);
    freeaddrinfo(res);
    return err;
}
