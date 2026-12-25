#include "Limelight-internal.h"
#include "Rtsp.h"
#ifdef VIPLE_MPQUIC
#include "QuicTransport.h"
#include "QuicSessionProof.h"  // §Q-SESSION-TOKEN（R020）
#endif

// §REVIEW-1223 U1：放在 #ifdef 外面。瀏覽器閘道編這份檔時沒有 VIPLE_MPQUIC，Linux 的其他標頭不會帶進 INT_MIN／INT_MAX
#include <errno.h>
#include <limits.h>

#define RTSP_CONNECT_TIMEOUT_SEC 10
#define RTSP_RECEIVE_TIMEOUT_SEC 15
#define RTSP_POLL_SLICE_MS 100
#define RTSP_RETRY_DELAY_MS 500
// §REVIEW-1127 commonc #1：TCP 回應的總時限與大小上限（寬鬆值，正常回應遠低於此）
#define RTSP_TOTAL_RECEIVE_TIMEOUT_MS 60000ULL
#define RTSP_MAX_RESPONSE_BYTES (1024 * 1024)

static int currentSeqNumber;
static char rtspTargetUrl[256];
static char* sessionIdString;
static bool hasSessionId;
static bool setupsWithoutSessionSupported;
bool HostMultilinkRebind;
static int rtspClientVersion;
static char urlAddr[URLSAFESTRING_LEN];
static bool useEnet;
static char* controlStreamId;
static bool encryptedRtspEnabled;

static PPLT_CRYPTO_CONTEXT encryptionCtx;
static PPLT_CRYPTO_CONTEXT decryptionCtx;
static uint32_t encryptionSequenceNumber;

extern char* RtspAddrString;  // Connection.c：RTSP 走中繼隧道時的本機位址，NULL＝直接連 RemoteAddr

static SOCKET sock = INVALID_SOCKET;
static ENetHost* client;
static ENetPeer* peer;

#define CHAR_TO_INT(x) ((x) - '0')
#define CHAR_IS_DIGIT(x) ((x) >= '0' && (x) <= '9')

// Create RTSP Option
static POPTION_ITEM createOptionItem(char* option, char* content)
{
    POPTION_ITEM item = malloc(sizeof(*item));
    if (item == NULL) {
        return NULL;
    }

    item->option = strdup(option);
    if (item->option == NULL) {
        free(item);
        return NULL;
    }

    item->content = strdup(content);
    if (item->content == NULL) {
        free(item->option);
        free(item);
        return NULL;
    }

    item->next = NULL;
    item->flags = FLAG_ALLOCATED_OPTION_FIELDS;

    return item;
}

// Add an option to the RTSP Message
static bool addOption(PRTSP_MESSAGE msg, char* option, char* content)
{
    POPTION_ITEM item = createOptionItem(option, content);
    if (item == NULL) {
        return false;
    }

    insertOption(&msg->options, item);
    msg->flags |= FLAG_ALLOCATED_OPTION_ITEMS;

    return true;
}

// Create an RTSP Request
static bool initializeRtspRequest(PRTSP_MESSAGE msg, char* command, char* target)
{
    char sequenceNumberStr[16];
    char clientVersionStr[16];

    // FIXME: Hacked CSeq attribute due to RTSP parser bug
    createRtspRequest(msg, NULL, 0, command, target, "RTSP/1.0",
        0, NULL, NULL, 0);

    snprintf(sequenceNumberStr, sizeof(sequenceNumberStr), "%d", currentSeqNumber++);
    snprintf(clientVersionStr, sizeof(clientVersionStr), "%d", rtspClientVersion);
    if (!addOption(msg, "CSeq", sequenceNumberStr) ||
        !addOption(msg, "X-GS-ClientVersion", clientVersionStr) ||
        (!useEnet && !addOption(msg, "Host", urlAddr))) {
        freeMessage(msg);
        return false;
    }

    return true;
}

#define ENCRYPTED_RTSP_BIT 0x80000000

typedef struct _ENC_RTSP_HEADER {
    uint32_t typeAndLength; // BE
    uint32_t sequenceNumber; // BE
    uint8_t tag[16];
} ENC_RTSP_HEADER, *PENC_RTSP_HEADER;

static char* sealRtspMessage(PRTSP_MESSAGE request, int* messageLen) {
    char* serializedMessage;
    PENC_RTSP_HEADER encryptedMessage;
    int plaintextLen;
    bool success;
    uint8_t iv[12] = { 0 };

    serializedMessage = serializeRtspMessage(request, &plaintextLen);
    if (serializedMessage == NULL) {
        return NULL;
    }
    else if (!encryptedRtspEnabled) {
        *messageLen = plaintextLen;
        return serializedMessage;
    }

    encryptedMessage = (PENC_RTSP_HEADER)malloc(sizeof(ENC_RTSP_HEADER) + plaintextLen);
    if (encryptedMessage == NULL) {
        free(serializedMessage);
        return NULL;
    }

    // Populate the IV in little endian byte order
    encryptionSequenceNumber++;
    iv[3] = (uint8_t)(encryptionSequenceNumber >> 24);
    iv[2] = (uint8_t)(encryptionSequenceNumber >> 16);
    iv[1] = (uint8_t)(encryptionSequenceNumber >> 8);
    iv[0] = (uint8_t)(encryptionSequenceNumber >> 0);

    // Set high bytes to something unique to ensure no IV collisions
    iv[10] = (uint8_t)'C'; // Client originated
    iv[11] = (uint8_t)'R'; // RTSP stream

    encryptedMessage->typeAndLength = BE32(ENCRYPTED_RTSP_BIT | plaintextLen);
    encryptedMessage->sequenceNumber = BE32(encryptionSequenceNumber);

    success = PltEncryptMessage(encryptionCtx, ALGORITHM_AES_GCM, 0,
                                (uint8_t*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                                iv, sizeof(iv),
                                encryptedMessage->tag, sizeof(encryptedMessage->tag),
                                (uint8_t*)serializedMessage, plaintextLen,
                                (uint8_t*)(encryptedMessage + 1), messageLen);
    free(serializedMessage);

    if (!success) {
        free(encryptedMessage);
        return NULL;
    }

    // The size returned from PltEncryptMessage() is the payload only
    *messageLen += sizeof(ENC_RTSP_HEADER);

    return (char*)encryptedMessage;
}

// §REVIEW-1223 U1（上游 18a63ab）：多檢查一項——呼叫端一律讀 message.response，解析出來的是請求時那個 union 裡放的是別的欄位
static bool acceptOnlyRtspResponse(PRTSP_MESSAGE response) {
    if (response->type == TYPE_RESPONSE) {
        return true;
    }

    Limelog("Rejecting non-response RTSP message\n");
    freeMessage(response);
    return false;
}

static bool unsealRtspMessage(char* rawMessage, int rawMessageLen, PRTSP_MESSAGE response) {
    char* decryptedMessage;
    int decryptedMessageLen;
    bool success;

    // If the server just closed the connection without responding with anything,
    // there's no point in proceeding any further trying to parse it.
    if (rawMessageLen == 0) {
        return false;
    }

    if (encryptedRtspEnabled) {
        PENC_RTSP_HEADER encryptedMessage;
        uint32_t seq;
        uint32_t typeAndLen;
        uint32_t len;
        uint8_t iv[12] = { 0 };

        if (rawMessageLen <= (int)sizeof(ENC_RTSP_HEADER)) {
            Limelog("RTSP encrypted header too small\n");
            return false;
        }

        encryptedMessage = (PENC_RTSP_HEADER)rawMessage;
        typeAndLen = BE32(encryptedMessage->typeAndLength);

        if (!(typeAndLen & ENCRYPTED_RTSP_BIT)) {
            Limelog("Rejecting unencrypted RTSP message\n");
            return false;
        }

        len = typeAndLen & ~ENCRYPTED_RTSP_BIT;
        if (len + sizeof(ENC_RTSP_HEADER) > (uint32_t)rawMessageLen) {
            Limelog("Rejecting partial encrypted RTSP message\n");
            return false;
        }
        else if (len + sizeof(ENC_RTSP_HEADER) < (uint32_t)rawMessageLen) {
            Limelog("Rejecting encrypted RTSP message with excess data\n");
            return false;
        }

        // Populate the IV in little endian byte order
        seq = BE32(encryptedMessage->sequenceNumber);
        iv[3] = (uint8_t)(seq >> 24);
        iv[2] = (uint8_t)(seq >> 16);
        iv[1] = (uint8_t)(seq >> 8);
        iv[0] = (uint8_t)(seq >> 0);

        // Set high bytes to something unique to ensure no IV collisions
        iv[10] = (uint8_t)'H'; // Host originated
        iv[11] = (uint8_t)'R'; // RTSP stream

        decryptedMessageLen = rawMessageLen - sizeof(ENC_RTSP_HEADER);
        decryptedMessage = (char*)malloc(decryptedMessageLen);
        if (decryptedMessage == NULL) {
            return false;
        }

        success = PltDecryptMessage(decryptionCtx, ALGORITHM_AES_GCM, 0,
                                    (uint8_t*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                                    iv, sizeof(iv),
                                    encryptedMessage->tag, sizeof(encryptedMessage->tag),
                                    (uint8_t*)(encryptedMessage + 1), decryptedMessageLen,
                                    (uint8_t*)decryptedMessage, &decryptedMessageLen);
        if (!success) {
            Limelog("Failed to decrypt RTSP response\n");
            free(decryptedMessage);
            return false;
        }
    }
    else {
        decryptedMessage = rawMessage;
        decryptedMessageLen = rawMessageLen;
    }

    if (parseRtspMessage(response, decryptedMessage, decryptedMessageLen) == RTSP_ERROR_SUCCESS) {
        success = acceptOnlyRtspResponse(response);
    }
    else {
        Limelog("Failed to parse RTSP response\n");
        success = false;
    }

    if (decryptedMessage != rawMessage) {
        free(decryptedMessage);
    }

    return success;
}

// Connect with the same timeout and error handling as connectTcpSocket(), but
// poll in short slices so a user cancel is noticed instead of waiting out the
// whole connect timeout.
static SOCKET connectTcpSocketInterruptible(struct sockaddr_storage* dstaddr, SOCKADDR_LEN addrlen, unsigned short port, int timeoutSec) {
    SOCKET s;
    struct pollfd pfd;
    uint64_t startMs;
    int err;

    s = startTcpConnect(dstaddr, addrlen, port);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    pfd.fd = s;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    startMs = PltGetMillis();
    for (;;) {
        uint64_t elapsedMs;
        int sliceMs;

        if (ConnectionInterrupted) {
            closeSocket(s);
            SetLastSocketError(ETIMEDOUT);
            return INVALID_SOCKET;
        }
        elapsedMs = PltGetMillis() - startMs;
        if (elapsedMs >= (uint64_t)timeoutSec * 1000ull) {
            Limelog("Connection timed out after %d seconds (TCP port %u)\n", timeoutSec, port);
            closeSocket(s);
            SetLastSocketError(ETIMEDOUT);
            return INVALID_SOCKET;
        }
        sliceMs = (int)((uint64_t)timeoutSec * 1000ull - elapsedMs);
        if (sliceMs > RTSP_POLL_SLICE_MS) {
            sliceMs = RTSP_POLL_SLICE_MS;
        }
        err = pollSockets(&pfd, 1, sliceMs);
        if (err < 0) {
            err = LastSocketError();
            Limelog("pollSockets() failed: %d\n", err);
            closeSocket(s);
            SetLastSocketError(err);
            return INVALID_SOCKET;
        }
        if (err > 0) {
            break;
        }
    }

    err = finishTcpConnect(s, pfd.revents);
    if (err != 0) {
        Limelog("connect() failed: %d\n", err);
        closeSocket(s);
        SetLastSocketError(err);
        return INVALID_SOCKET;
    }
    return s;
}

// Send RTSP message and get response over ENet
static bool transactRtspMessageEnet(PRTSP_MESSAGE request, PRTSP_MESSAGE response, bool expectingPayload, int* error) {
    ENetEvent event;
    char* serializedMessage;
    int messageLen;
    int offset;
    ENetPacket* packet;
    char* payload;
    int payloadLength;
    bool ret;
    char* responseBuffer;

    // RTSP encryption is not supported using ENet due to our special handling
    // of the payload below. Modern versions of Sunshine use TCP for RTSP.
    LC_ASSERT(!encryptedRtspEnabled);

    *error = -1;
    ret = false;
    responseBuffer = NULL;

    // We're going to handle the payload separately, so temporarily set the payload to NULL
    payload = request->payload;
    payloadLength = request->payloadLength;
    request->payload = NULL;
    request->payloadLength = 0;

    // Serialize the RTSP message into a message buffer
    serializedMessage = serializeRtspMessage(request, &messageLen);
    if (serializedMessage == NULL) {
        goto Exit;
    }

    // Create the reliable packet that describes our outgoing message
    packet = enet_packet_create(serializedMessage, messageLen, ENET_PACKET_FLAG_RELIABLE);
    if (packet == NULL) {
        goto Exit;
    }

    // Send the message
    if (enet_peer_send(peer, 0, packet) < 0) {
        enet_packet_destroy(packet);
        goto Exit;
    }
    enet_host_flush(client);

    // If we have a payload to send, we'll need to send that separately
    if (payload != NULL) {
        packet = enet_packet_create(payload, payloadLength, ENET_PACKET_FLAG_RELIABLE);
        if (packet == NULL) {
            goto Exit;
        }

        // Send the payload
        if (enet_peer_send(peer, 0, packet) < 0) {
            enet_packet_destroy(packet);
            goto Exit;
        }

        enet_host_flush(client);
    }

    // Wait for a reply
    if (serviceEnetHost(client, &event, RTSP_RECEIVE_TIMEOUT_SEC * 1000) <= 0 ||
        event.type != ENET_EVENT_TYPE_RECEIVE) {
        Limelog("Failed to receive RTSP reply: %d\n", LastSocketFail());
        goto Exit;
    }

    responseBuffer = malloc(event.packet->dataLength);
    if (responseBuffer == NULL) {
        Limelog("Failed to allocate RTSP response buffer\n");
        enet_packet_destroy(event.packet);
        goto Exit;
    }

    // Copy the data out and destroy the packet
    memcpy(responseBuffer, event.packet->data, event.packet->dataLength);
    offset = (int) event.packet->dataLength;
    enet_packet_destroy(event.packet);

    // Wait for the payload if we're expecting some
    if (expectingPayload) {
        // The payload comes in a second packet
        if (serviceEnetHost(client, &event, RTSP_RECEIVE_TIMEOUT_SEC * 1000) <= 0 ||
            event.type != ENET_EVENT_TYPE_RECEIVE) {
            Limelog("Failed to receive RTSP reply payload: %d\n", LastSocketFail());
            goto Exit;
        }

        responseBuffer = extendBuffer(responseBuffer, event.packet->dataLength + offset);
        if (responseBuffer == NULL) {
            Limelog("Failed to extend RTSP response buffer\n");
            enet_packet_destroy(event.packet);
            goto Exit;
        }

        // Copy the payload out to the end of the response buffer and destroy the packet
        memcpy(&responseBuffer[offset], event.packet->data, event.packet->dataLength);
        offset += (int) event.packet->dataLength;
        enet_packet_destroy(event.packet);
    }

    if (parseRtspMessage(response, responseBuffer, offset) == RTSP_ERROR_SUCCESS) {
        // Successfully parsed response
        ret = acceptOnlyRtspResponse(response);
    }
    else {
        Limelog("Failed to parse RTSP response\n");
    }

Exit:
    // Swap back the payload pointer to avoid leaking memory later
    request->payload = payload;
    request->payloadLength = payloadLength;

    // Free the serialized buffer
    if (serializedMessage != NULL) {
        free(serializedMessage);
    }

    // Free the response buffer
    if (responseBuffer != NULL) {
        free(responseBuffer);
    }

    return ret;
}

// §REVIEW-1224 P5-4：host 每回一個請求就關掉連線，所以每個請求都要重新連線，往返多一倍。握手一開始就把要用的連線一次
// 開好，之後每個請求拿一條現成的：五個請求從 10 個往返變成 6 個。請求還是一個接一個、內容與順序都不變，host 看到的一樣是
// 五條連線，舊版 host 也一樣。拿不到現成的（還沒連上、host 已經關掉）就照舊當場連一條，行為和以前相同。
#define RTSP_PRECONNECT_COUNT 5              // DESCRIBE、SETUP×3、ANNOUNCE
#define RTSP_PRECONNECT_FIRST_WAIT_MS 1000   // 第一個請求最多等這麼久；每一條的第一個 SYN 都掉了時不必空等更久

static struct {
    SOCKET pending[RTSP_PRECONNECT_COUNT];   // 還沒拿去用的
    int pendingCount;
    uint64_t startMs;
    int firstConnectMs;                      // 第一條連上花多久，-1＝還沒有任何一條連上
    int used;
} preconnect;

// UDP 也走中繼時，app 給的位址本來就是 127.0.0.1，Connection.c 看到兩個位址相同就不設 RtspAddrString，所以要另外看
static bool remoteIsLoopback(void) {
    if (RemoteAddr.ss_family == AF_INET) {
        const unsigned char* a = (const unsigned char*)&((const struct sockaddr_in*)&RemoteAddr)->sin_addr;
        return a[0] == 127;
    }
#ifdef AF_INET6
    if (RemoteAddr.ss_family == AF_INET6) {
        static const unsigned char loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        return memcmp(&((const struct sockaddr_in6*)&RemoteAddr)->sin6_addr, loopback, sizeof(loopback)) == 0;
    }
#endif
    return false;
}

static void openPreconnects(void) {
    int i;

    memset(&preconnect, 0, sizeof(preconnect));
    preconnect.firstConnectMs = -1;
    preconnect.startMs = PltGetMillis();

    // 中繼隧道（目標是本機，或另外給了 RtspAddrString）照舊一條一條開：那一頭是本機的轉接程式，它再替每條連線各開一條隧道，一次來五條沒有驗過。
    // GFE 也照舊。
    if (useEnet || !IS_SUNSHINE() || RtspAddrString != NULL || remoteIsLoopback()) {
        return;
    }

    for (i = 0; i < RTSP_PRECONNECT_COUNT; i++) {
        SOCKET s = startTcpConnect(&RemoteAddr, AddrLen, RtspPortNumber);
        if (s == INVALID_SOCKET) {
            break;
        }
        preconnect.pending[preconnect.pendingCount++] = s;
    }
}

static void closePreconnects(void) {
    while (preconnect.pendingCount > 0) {
        closeSocket(preconnect.pending[--preconnect.pendingCount]);
    }
}

// 拿一條已經連上的，沒有就回 INVALID_SOCKET。只有還沒有任何一條連上時才等；之後的請求離開始連線至少過了兩個往返，
// 還沒連上的就是掉了封包，當場重連比較快。
static SOCKET takePreconnect(void) {
    while (preconnect.pendingCount > 0 && !ConnectionInterrupted) {
        struct pollfd pfds[RTSP_PRECONNECT_COUNT];
        SOCKET taken = INVALID_SOCKET;
        int waitMs = 0;
        int kept = 0;
        int count = preconnect.pendingCount;
        int i;

        if (preconnect.firstConnectMs < 0) {
            uint64_t elapsedMs = PltGetMillis() - preconnect.startMs;
            if (elapsedMs < RTSP_PRECONNECT_FIRST_WAIT_MS) {
                waitMs = RTSP_PRECONNECT_FIRST_WAIT_MS - (int)elapsedMs;
            }
        }

        for (i = 0; i < count; i++) {
            pfds[i].fd = preconnect.pending[i];
            pfds[i].events = POLLOUT;
            pfds[i].revents = 0;
        }
        {
            uint64_t pollStartMs = PltGetMillis();
            for (;;) {
                uint64_t waitedMs;
                int sliceMs;

                if (ConnectionInterrupted) {
                    return INVALID_SOCKET;
                }
                waitedMs = PltGetMillis() - pollStartMs;
                sliceMs = (waitedMs >= (uint64_t)waitMs) ? 0 : waitMs - (int)waitedMs;
                if (sliceMs > RTSP_POLL_SLICE_MS) {
                    sliceMs = RTSP_POLL_SLICE_MS;
                }
                int pollResult = pollSockets(pfds, count, sliceMs);
                if (pollResult > 0) {
                    break;
                }
                if (pollResult < 0 || waitedMs >= (uint64_t)waitMs) {
                    return INVALID_SOCKET;
                }
            }
        }

        for (i = 0; i < count; i++) {
            SOCKET s = preconnect.pending[i];

            if (pfds[i].revents == 0 || taken != INVALID_SOCKET) {
                preconnect.pending[kept++] = s;
            }
            // 還沒送請求就讀得到東西，代表 host 已經關掉這一條
            else if (finishTcpConnect(s, pfds[i].revents) != 0 || isSocketReadable(s)) {
                closeSocket(s);
            }
            else {
                taken = s;
            }
        }
        preconnect.pendingCount = kept;

        if (taken != INVALID_SOCKET) {
            if (preconnect.firstConnectMs < 0) {
                preconnect.firstConnectMs = (int)(PltGetMillis() - preconnect.startMs);
            }
            preconnect.used++;
            return taken;
        }
    }

    return INVALID_SOCKET;
}

// Return a preconnected socket that was taken but not used.
static void returnPreconnect(SOCKET s) {
    if (s == INVALID_SOCKET) {
        return;
    }

    if (preconnect.pendingCount < RTSP_PRECONNECT_COUNT) {
        preconnect.pending[preconnect.pendingCount++] = s;
        if (preconnect.used > 0) {
            preconnect.used--;
        }
    }
    else {
        closeSocket(s);
    }
}

// Take two ready preconnected sockets for the overlapping video/control SETUPs.
// If only one is available, put it back for the sequential path.
static bool takePreconnectPair(SOCKET* first, SOCKET* second) {
    *first = takePreconnect();
    if (*first == INVALID_SOCKET) {
        return false;
    }

    *second = takePreconnect();
    if (*second == INVALID_SOCKET) {
        returnPreconnect(*first);
        *first = INVALID_SOCKET;
        return false;
    }

    return true;
}

// Take three ready preconnected sockets for the overlapping audio/video/control
// SETUPs. If fewer are available, put them back for the original path.
static bool takePreconnectTriple(SOCKET* first, SOCKET* second, SOCKET* third) {
    *first = takePreconnect();
    if (*first == INVALID_SOCKET) {
        return false;
    }

    *second = takePreconnect();
    if (*second == INVALID_SOCKET) {
        returnPreconnect(*first);
        *first = INVALID_SOCKET;
        return false;
    }

    *third = takePreconnect();
    if (*third == INVALID_SOCKET) {
        returnPreconnect(*first);
        returnPreconnect(*second);
        *first = INVALID_SOCKET;
        *second = INVALID_SOCKET;
        return false;
    }

    return true;
}

// Seal and send one RTSP request on an already connected TCP socket.
// Returns 1 when sent, 0 when sending failed with *error set, and -1 when
// the request could not be sealed.
static int sendRtspRequestTcp(SOCKET s, PRTSP_MESSAGE request, int* error) {
    char* serializedMessage;
    int messageLen;
    SOCK_RET err;

    serializedMessage = sealRtspMessage(request, &messageLen);
    if (serializedMessage == NULL) {
        return -1;
    }

    // Send our message split into smaller chunks to avoid MTU issues.
    // enableNoDelay() must have been called for sendMtuSafe() to work.
    enableNoDelay(s);
    err = sendMtuSafe(s, serializedMessage, messageLen);
    free(serializedMessage);
    if (err == SOCKET_ERROR) {
        *error = LastSocketError();
        return 0;
    }

    return 1;
}

// Read one RTSP response until the server closes the connection.
// The caller owns the socket and closes it after this returns.
static bool receiveRtspResponseTcp(SOCKET s, PRTSP_MESSAGE response, int* error) {
    SOCK_RET err;
    bool ret = false;
    int offset = 0;
    int responseBufferSize = 0;
    char* responseBuffer = NULL;
    uint64_t rtspReadStartMs = PltGetMillis();

    // §REVIEW-1127 commonc #1：持續滴流或灌資料的回應不能把連線建立卡住任意久、讓記憶體
    // 一直長。總時限與大小上限都取正常值的數倍以上（單次等待仍是 15 秒），正常回應不受影響。
    for (;;) {
        struct pollfd pfd;
        uint64_t rtspElapsedMs;
        int rtspWaitMs;

        if (ConnectionInterrupted) {
            // §REVIEW-1127 commonc #1：使用者取消時不必等滿逾時
            *error = -1;
            Limelog("[VIPLE-RTSP] RTSP read interrupted\n");
            goto Exit;
        }

        rtspElapsedMs = PltGetMillis() - rtspReadStartMs;
        if (rtspElapsedMs >= RTSP_TOTAL_RECEIVE_TIMEOUT_MS) {
            *error = ETIMEDOUT;
            Limelog("[VIPLE-RTSP] RTSP response exceeded total time limit (%d bytes so far)\n", offset);
            goto Exit;
        }
        rtspWaitMs = RTSP_RECEIVE_TIMEOUT_SEC * 1000;
        if ((uint64_t)rtspWaitMs > RTSP_TOTAL_RECEIVE_TIMEOUT_MS - rtspElapsedMs) {
            rtspWaitMs = (int)(RTSP_TOTAL_RECEIVE_TIMEOUT_MS - rtspElapsedMs);
        }

        if (offset >= responseBufferSize) {
            responseBufferSize = offset + 16384;
            responseBuffer = extendBuffer(responseBuffer, responseBufferSize);
            if (responseBuffer == NULL) {
                Limelog("Failed to allocate RTSP response buffer\n");
                goto Exit;
            }
        }

        pfd.fd = s;
        pfd.events = POLLIN;
        // §取消：pollSockets 本身不會被 ConnectionInterrupted 叫醒，切成短段才不會按了返回還等滿 15 秒
        {
            uint64_t pollStartMs = PltGetMillis();
            for (;;) {
                uint64_t waitedMs;
                int sliceMs;

                if (ConnectionInterrupted) {
                    *error = -1;
                    Limelog("[VIPLE-RTSP] RTSP read interrupted\n");
                    goto Exit;
                }
                waitedMs = PltGetMillis() - pollStartMs;
                if (waitedMs >= (uint64_t)rtspWaitMs) {
                    *error = ETIMEDOUT;
                    Limelog("RTSP request timed out\n");
                    goto Exit;
                }
                sliceMs = rtspWaitMs - (int)waitedMs;
                if (sliceMs > RTSP_POLL_SLICE_MS) {
                    sliceMs = RTSP_POLL_SLICE_MS;
                }
                err = pollSockets(&pfd, 1, sliceMs);
                if (err > 0) {
                    break;
                }
                else if (err < 0) {
                    *error = LastSocketError();
                    Limelog("Failed to wait for RTSP response: %d\n", *error);
                    goto Exit;
                }
            }
        }

        err = recv(s, &responseBuffer[offset], responseBufferSize - offset, 0);
        if (err < 0) {
            // Error reading
            *error = LastSocketError();
            Limelog("Failed to read RTSP response: %d\n", *error);
            goto Exit;
        }
        else if (err == 0) {
            // Done reading
            break;
        }
        else {
            offset += err;
            if (offset > RTSP_MAX_RESPONSE_BYTES) {
                // §REVIEW-1127 commonc #1：正常回應（含 DESCRIBE 的 SDP）只有數 KB
                *error = -1;
                Limelog("[VIPLE-RTSP] RTSP response too large (%d bytes)\n", offset);
                goto Exit;
            }
        }
    }

    // Decrypt (if necessary) and deserialize the RTSP response
    ret = unsealRtspMessage(responseBuffer, offset, response);

Exit:
    if (responseBuffer != NULL) {
        free(responseBuffer);
    }

    return ret;
}

// Send RTSP message and get response over TCP
static bool transactRtspMessageTcp(PRTSP_MESSAGE request, PRTSP_MESSAGE response, int* error) {
    bool ret;
    int sendResult;
    int connectRetries;

    *error = -1;
    ret = false;
    connectRetries = 0;

    // VipleStream: If RTSP host override exists (tunnel), resolve it instead of RemoteAddr
    struct sockaddr_storage rtspAddr;
    SOCKADDR_LEN rtspAddrLen = AddrLen;
    if (RtspAddrString) {
        if (resolveHostName(RtspAddrString, AF_UNSPEC, RtspPortNumber, &rtspAddr, &rtspAddrLen) != 0) {
            Limelog("Failed to resolve RTSP tunnel host: %s\n", RtspAddrString);
            *error = -1;
            return false;
        }
        Limelog("RTSP connecting to tunnel: %s:%u\n", RtspAddrString, RtspPortNumber);
    } else {
        memcpy(&rtspAddr, &RemoteAddr, sizeof(rtspAddr));
        rtspAddrLen = AddrLen;
    }

    // Retry up to 10 seconds if we receive ECONNREFUSED errors from the host PC.
    do {
        // §REVIEW-1224 P5-4：先拿預先開好的，沒有才當場連
        sock = connectRetries == 0 ? takePreconnect() : INVALID_SOCKET;
        if (sock == INVALID_SOCKET) {
            if (ConnectionInterrupted) {
                *error = -1;
                break;
            }
            sock = connectTcpSocketInterruptible(&rtspAddr, rtspAddrLen, RtspPortNumber, RTSP_CONNECT_TIMEOUT_SEC);
        }
        if (sock == INVALID_SOCKET && ConnectionInterrupted) {
            *error = -1;
            break;
        }
        if (sock == INVALID_SOCKET) {
            *error = LastSocketError();
            if (*error == ECONNREFUSED) {
                // Try again after 500 ms on ECONNREFUSED
                PltSleepMs(RTSP_RETRY_DELAY_MS);
            }
            else {
                // Fail if we get some other error
                break;
            }
        }
        else {
            // We successfully connected
            break;
        }
    } while (connectRetries++ < (RTSP_CONNECT_TIMEOUT_SEC * 1000) / RTSP_RETRY_DELAY_MS && !ConnectionInterrupted);
    if (sock == INVALID_SOCKET) {
        return ret;
    }

    sendResult = sendRtspRequestTcp(sock, request, error);
    if (sendResult == 0) {
        Limelog("Failed to send RTSP message: %d\n", *error);
    }
    if (sendResult <= 0) {
        closeSocket(sock);
        sock = INVALID_SOCKET;
        return ret;
    }

    ret = receiveRtspResponseTcp(sock, response, error);

    closeSocket(sock);
    sock = INVALID_SOCKET;
    return ret;
}

// §REVIEW-1215 R081：不修——回應的 CSeq 沒有和請求比對，加密 RTSP 的回應也只驗 GCM tag、不檢查序號遞增（同一場內
// 的合法回應可被中間人重放或對調）。開始比對等於改握手的接受條件：已發佈的 server（含舊版與 GFE 相容路徑）回的
// CSeq 與加密序號是否每一步都對得上，沒有逐版實測過；對不上就連不上線。要先用各版 server 抓握手記錄確認再加
static bool transactRtspMessage(PRTSP_MESSAGE request, PRTSP_MESSAGE response, bool expectingPayload, int* error) {
    if (ConnectionInterrupted) {
        *error = -1;
        return false;
    }

    if (useEnet) {
        return transactRtspMessageEnet(request, response, expectingPayload, error);
    }
    else {
        return transactRtspMessageTcp(request, response, error);
    }
}

// Send RTSP OPTIONS request
static bool requestOptions(PRTSP_MESSAGE response, int* error) {
    RTSP_MESSAGE request;
    bool ret;

    *error = -1;

    ret = initializeRtspRequest(&request, "OPTIONS", rtspTargetUrl);
    if (ret) {
        ret = transactRtspMessage(&request, response, false, error);
        freeMessage(&request);
    }

    return ret;
}

// Send RTSP DESCRIBE request
static bool requestDescribe(PRTSP_MESSAGE response, int* error) {
    RTSP_MESSAGE request;
    bool ret;

    *error = -1;

    ret = initializeRtspRequest(&request, "DESCRIBE", rtspTargetUrl);
    if (ret) {
        if (addOption(&request, "Accept",
            "application/sdp") &&
            addOption(&request, "If-Modified-Since",
                "Thu, 01 Jan 1970 00:00:00 GMT")) {
            ret = transactRtspMessage(&request, response, true, error);
        }
        else {
            ret = false;
        }
        freeMessage(&request);
    }

    return ret;
}

// Build a SETUP request. The caller owns request and must freeMessage() it.
static bool createSetupRequest(PRTSP_MESSAGE request, char* target) {
    bool ret;
    char* transportValue;

    ret = initializeRtspRequest(request, "SETUP", target);
    if (!ret) {
        return false;
    }

    if (hasSessionId) {
        if (!addOption(request, "Session", sessionIdString)) {
            freeMessage(request);
            return false;
        }
    }

    if (AppVersionQuad[0] >= 6) {
        // It looks like GFE doesn't care what we say our port is but
        // we need to give it some port to successfully complete the
        // handshake process.
        transportValue = "unicast;X-GS-ClientPort=50000-50001";
    }
    else {
        transportValue = " ";
    }

    if (!addOption(request, "Transport", transportValue) ||
        !addOption(request, "If-Modified-Since",
            "Thu, 01 Jan 1970 00:00:00 GMT")) {
        freeMessage(request);
        return false;
    }

    return true;
}

// Send RTSP SETUP request
static bool setupStream(PRTSP_MESSAGE response, char* target, int* error) {
    RTSP_MESSAGE request;
    bool ret;

    *error = -1;

    if (createSetupRequest(&request, target)) {
        ret = transactRtspMessage(&request, response, false, error);
        freeMessage(&request);
    }
    else {
        ret = false;
    }

    return ret;
}

// Send RTSP PLAY request
static bool playStream(PRTSP_MESSAGE response, char* target, int* error) {
    RTSP_MESSAGE request;
    bool ret;

    *error = -1;

    ret = initializeRtspRequest(&request, "PLAY", target);
    if (ret != 0) {
        if (addOption(&request, "Session", sessionIdString)) {
            ret = transactRtspMessage(&request, response, false, error);
        }
        else {
            ret = false;
        }
        freeMessage(&request);
    }

    return ret;
}

// Send RTSP ANNOUNCE message
static bool sendVideoAnnounce(PRTSP_MESSAGE response, int* error) {
    RTSP_MESSAGE request;
    bool ret;
    int payloadLength;
    char payloadLengthStr[16];

    *error = -1;

    ret = initializeRtspRequest(&request, "ANNOUNCE",
                                APP_VERSION_AT_LEAST(7, 1, 431) ? controlStreamId : "streamid=video");
    if (ret) {
        ret = false;

        if (!addOption(&request, "Session", sessionIdString) ||
            !addOption(&request, "Content-type", "application/sdp")) {
            goto FreeMessage;
        }

        request.payload = getSdpPayloadForStreamConfig(rtspClientVersion, &payloadLength);
        if (request.payload == NULL) {
            goto FreeMessage;
        }
        request.flags |= FLAG_ALLOCATED_PAYLOAD;
        request.payloadLength = payloadLength;

        snprintf(payloadLengthStr, sizeof(payloadLengthStr), "%d", payloadLength);
        if (!addOption(&request, "Content-length", payloadLengthStr)) {
            goto FreeMessage;
        }

        ret = transactRtspMessage(&request, response, false, error);

    FreeMessage:
        freeMessage(&request);
    }

    return ret;
}

static int parseOpusConfigFromParamString(char* paramStr, int channelCount, POPUS_MULTISTREAM_CONFIGURATION opusConfig) {
    int i;

    if (channelCount > AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT) {
        Limelog("Invalid channel count: %d\n", channelCount);
        return -1;
    }

    // Set channel count (included in the prefix, so not parsed below)
    opusConfig->channelCount = channelCount;

    // Parse the remaining data from the surround-params value
    if (!CHAR_IS_DIGIT(*paramStr)) {
        Limelog("Invalid stream count: %c\n", *paramStr);
        return -1;
    }
    opusConfig->streams = CHAR_TO_INT(*paramStr);
    paramStr++;

    if (!CHAR_IS_DIGIT(*paramStr)) {
        Limelog("Invalid coupled stream count: %c\n", *paramStr);
        return -2;
    }
    opusConfig->coupledStreams = CHAR_TO_INT(*paramStr);
    paramStr++;

    for (i = 0; i < opusConfig->channelCount; i++) {
        if (!CHAR_IS_DIGIT(*paramStr)) {
            Limelog("Invalid mapping value at %d: %c\n", i, *paramStr);
            return -3;
        }

        opusConfig->mapping[i] = CHAR_TO_INT(*paramStr);
        paramStr++;
    }

    return 0;
}

// Parse the server port from the Transport header
// Example: unicast;server_port=48000-48001;source=192.168.35.177
static bool parseServerPortFromTransport(PRTSP_MESSAGE response, uint16_t* port) {
    char* transport;
    char* portStart;

    transport = getOptionContent(response->options, "Transport");
    if (transport == NULL) {
        return false;
    }

    // Look for the server_port= entry in the Transport option
    portStart = strstr(transport, "server_port=");
    if (portStart == NULL) {
        return false;
    }

    // Skip the prefix
    portStart += strlen("server_port=");

    // Validate the port number
    long int rawPort = strtol(portStart, NULL, 10);
    if (rawPort <= 0 || rawPort > 65535) {
        return false;
    }

    *port = (uint16_t)rawPort;
    return true;
}

// Parses the Opus configuration from an RTSP DESCRIBE response
static int parseOpusConfigurations(PRTSP_MESSAGE response) {
    HighQualitySurroundSupported = false;
    memset(&NormalQualityOpusConfig, 0, sizeof(NormalQualityOpusConfig));
    memset(&HighQualityOpusConfig, 0, sizeof(HighQualityOpusConfig));

    // Sample rate is always 48 KHz
    HighQualityOpusConfig.sampleRate = NormalQualityOpusConfig.sampleRate = 48000;

    // Stereo doesn't have any surround-params elements in the RTSP data
    if (CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(StreamConfig.audioConfiguration) == 2) {
        NormalQualityOpusConfig.channelCount = 2;
        NormalQualityOpusConfig.streams = 1;
        NormalQualityOpusConfig.coupledStreams = 1;
        NormalQualityOpusConfig.mapping[0] = 0;
        NormalQualityOpusConfig.mapping[1] = 1;
    }
    else {
        char paramsPrefix[128];
        char* paramStart;
        int err;
        int channelCount;

        channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(StreamConfig.audioConfiguration);

        // Find the correct audio parameter value
        snprintf(paramsPrefix, sizeof(paramsPrefix), "a=fmtp:97 surround-params=%d", channelCount);
        paramStart = strstr(response->payload, paramsPrefix);
        if (paramStart) {
            // Skip the prefix
            paramStart += strlen(paramsPrefix);

            // Parse the normal quality Opus config
            err = parseOpusConfigFromParamString(paramStart, channelCount, &NormalQualityOpusConfig);
            if (err != 0) {
                // §REVIEW-1215 R081：拿掉 LC_ASSERT(err == 0)——server 的 SDP 是網路輸入，格式不對照常回錯誤即可
                //（帶 LC_DEBUG 的建置——例如 Android 的 debug 版——assert 會直接中止）
                return err;
            }

            // GFE's normal-quality channel mapping differs from the one our clients use.
            // They use FL FR C RL RR SL SR LFE, but we use FL FR C LFE RL RR SL SR. We'll need
            // to swap the mappings to match the expected values.
            if (channelCount == 6 || channelCount == 8) {
                OPUS_MULTISTREAM_CONFIGURATION originalMapping = NormalQualityOpusConfig;

                // LFE comes after C
                NormalQualityOpusConfig.mapping[3] = originalMapping.mapping[channelCount - 1];

                // Slide everything else up
                memcpy(&NormalQualityOpusConfig.mapping[4],
                       &originalMapping.mapping[3],
                       channelCount - 4);
            }

            // If this configuration is compatible with high quality mode, we may have another
            // matching surround-params value for high quality mode.
            paramStart = strstr(paramStart, paramsPrefix);
            if (paramStart) {
                // Skip the prefix
                paramStart += strlen(paramsPrefix);

                // Parse the high quality Opus config
                err = parseOpusConfigFromParamString(paramStart, channelCount, &HighQualityOpusConfig);
                if (err != 0) {
                    // §REVIEW-1215 R081：同上，拿掉 LC_ASSERT(err == 0)
                    return err;
                }

                // We can request high quality audio
                HighQualitySurroundSupported = true;
            }
        }
        else {
            Limelog("No surround parameters found for channel count: %d\n", channelCount);

            // It's unknown whether all GFE versions that supported surround sound included these
            // surround sound parameters. In case they didn't, we'll specifically handle 5.1 surround
            // sound using a hardcoded configuration like we used to before this parsing code existed.
            //
            // It is not necessary to provide HighQualityOpusConfig here because high quality mode
            // can only be enabled from seeing the required "surround-params=" value, so there's no
            // chance it could regress from implementing this parser.
            if (channelCount == 6) {
                NormalQualityOpusConfig.channelCount = 6;
                NormalQualityOpusConfig.streams = 4;
                NormalQualityOpusConfig.coupledStreams = 2;
                NormalQualityOpusConfig.mapping[0] = 0;
                NormalQualityOpusConfig.mapping[1] = 4;
                NormalQualityOpusConfig.mapping[2] = 1;
                NormalQualityOpusConfig.mapping[3] = 5;
                NormalQualityOpusConfig.mapping[4] = 2;
                NormalQualityOpusConfig.mapping[5] = 3;
            }
            else {
                // We don't have a hardcoded fallback mapping, so we have no choice but to fail.
                return -4;
            }
        }
    }

    return 0;
}

static bool parseUrlAddrFromRtspUrlString(const char* rtspUrlString, char* destination, size_t destinationLength) {
    char* rtspUrlScratchBuffer;
    char* portSeparator;
    char* v6EscapeEndChar;
    char* urlPathSeparator;
    int prefixLen;

    // Create a copy that we can modify
    rtspUrlScratchBuffer = strdup(rtspUrlString);
    if (rtspUrlScratchBuffer == NULL) {
        return false;
    }

    // If we have a v6 address, we want to stop one character after the closing ]
    // If we have a v4 address, we want to stop at the port separator
    portSeparator = strrchr(rtspUrlScratchBuffer, ':');
    v6EscapeEndChar = strchr(rtspUrlScratchBuffer, ']');

    // Count the prefix length to skip past the initial rtsp:// or rtspru:// part
    for (prefixLen = 2; rtspUrlScratchBuffer[prefixLen - 2] != 0 && (rtspUrlScratchBuffer[prefixLen - 2] != '/' || rtspUrlScratchBuffer[prefixLen - 1] != '/'); prefixLen++);

    // If we hit the end of the string prior to parsing the prefix, we cannot proceed
    if (rtspUrlScratchBuffer[prefixLen - 2] == 0) {
        free(rtspUrlScratchBuffer);
        return false;
    }

    // Look for a slash at the end of the host portion of the URL (may not be present)
    urlPathSeparator = strchr(rtspUrlScratchBuffer + prefixLen, '/');

    // Check for a v6 address first since they also have colons
    if (v6EscapeEndChar) {
        // Terminate the string at the next character
        *(v6EscapeEndChar + 1) = 0;
    }
    else if (portSeparator) {
        // Terminate the string prior to the port separator
        *portSeparator = 0;
    }
    else if (urlPathSeparator) {
        // Terminate the string prior to the path separator
        *urlPathSeparator = 0;
    }

    if (!PltSafeStrcpy(destination, destinationLength, rtspUrlScratchBuffer + prefixLen)) {
        free(rtspUrlScratchBuffer);
        return false;
    }

    free(rtspUrlScratchBuffer);
    return true;
}

// SDP attributes are in the form:
// a=x-nv-bwe.bwuSafeZoneLowLimit:70\r\n
bool parseSdpAttributeToUInt(const char* payload, const char* name, unsigned int* val) {
    // Find the entry for the specified attribute name
    char* attribute = strstr(payload, name);
    if (!attribute) {
        return false;
    }

    // Locate the start of the value
    char* valst = strstr(attribute, ":");
    if (!valst) {
        return false;
    }

    // Read the integer up to the newline at the end of the SDP attribute
    char* lineEnd = strpbrk(attribute, "\r\n");
    if (lineEnd && valst > lineEnd) { return false; }
    // §REVIEW-1223 U1（上游 10f876b）：不是數字或超出範圍就當作沒有這個屬性，兩種平台的 long 寬度不同也得到一樣的結果
    char* endPtr;
    errno = 0;
    unsigned long long parsedVal = strtoull(valst + 1, &endPtr, 0);
    if (endPtr == valst + 1 || errno == ERANGE || parsedVal > UINT32_MAX) {
        return false;
    }

    *val = (unsigned int)parsedVal;
    return true;
}

bool parseSdpAttributeToInt(const char* payload, const char* name, int* val) {
    // Find the entry for the specified attribute name
    char* attribute = strstr(payload, name);
    if (!attribute) {
        return false;
    }

    // Locate the start of the value
    char* valst = strstr(attribute, ":");
    if (!valst) {
        return false;
    }

    // Read the integer up to the newline at the end of the SDP attribute
    char* lineEnd = strpbrk(attribute, "\r\n");
    if (lineEnd && valst > lineEnd) { return false; }
    // §REVIEW-1223 U1：同上
    char* endPtr;
    errno = 0;
    long long parsedVal = strtoll(valst + 1, &endPtr, 0);
    if (endPtr == valst + 1 || errno == ERANGE || parsedVal < INT_MIN || parsedVal > INT_MAX) {
        return false;
    }

    *val = (int)parsedVal;
    return true;
}

static bool hostAdvertisesMultilinkRebind(const char* sdp) {
    uint32_t value = 0;
    return parseSdpAttributeToUInt(sdp, "x-viple-multilink-rebind", &value) && value != 0;
}

static bool hostAdvertisesSetupsWithoutSession(const char* sdp) {
    unsigned int value = 0;
    return parseSdpAttributeToUInt(sdp, "x-ss-general.setupWithoutSession", &value) && value != 0;
}

static int processVideoSetupResponse(PRTSP_MESSAGE response) {
    char* pingPayload;

    if (response->message.response.statusCode != 200) {
        Limelog("RTSP SETUP streamid=video request failed: %d\n",
            response->message.response.statusCode);
        return response->message.response.statusCode;
    }

    // Parse the Sunshine ping payload protocol extension if present
    memset(&VideoPingPayload, 0, sizeof(VideoPingPayload));
    pingPayload = getOptionContent(response->options, "X-SS-Ping-Payload");
    if (pingPayload != NULL && strlen(pingPayload) == sizeof(VideoPingPayload.payload)) {
        memcpy(VideoPingPayload.payload, pingPayload, sizeof(VideoPingPayload.payload));
    }

    // Parse the video port out of the RTSP SETUP response
    LC_ASSERT(VideoPortNumber == 0);
    if (!parseServerPortFromTransport(response, &VideoPortNumber)) {
        // Use the well known port if parsing fails
        VideoPortNumber = 47998;

        Limelog("Video port: %u (RTSP parsing failed)\n", VideoPortNumber);
    }
    else {
        Limelog("Video port: %u\n", VideoPortNumber);
    }
    // VipleStream: caller-supplied override for local UDP proxies.
    if (OverrideVideoPort != 0) {
        Limelog("Video port override: %u -> %u\n", VideoPortNumber, OverrideVideoPort);
        VideoPortNumber = OverrideVideoPort;
    }

    return 0;
}

static int processControlSetupResponse(PRTSP_MESSAGE response) {
    char* connectData;

    if (response->message.response.statusCode != 200) {
        Limelog("RTSP SETUP streamid=control request failed: %d\n",
            response->message.response.statusCode);
        return response->message.response.statusCode;
    }

    // Parse the Sunshine control connect data extension if present
    connectData = getOptionContent(response->options, "X-SS-Connect-Data");
    if (connectData != NULL) {
        ControlConnectData = (uint32_t)strtoul(connectData, NULL, 0);
    }
    else {
        ControlConnectData = 0;
    }

    // Parse the control port out of the RTSP SETUP response
    LC_ASSERT(ControlPortNumber == 0);
    if (!parseServerPortFromTransport(response, &ControlPortNumber)) {
        // Use the well known port if parsing fails
        ControlPortNumber = 47999;

        Limelog("Control port: %u (RTSP parsing failed)\n", ControlPortNumber);
    }
    else {
        Limelog("Control port: %u\n", ControlPortNumber);
    }
    // VipleStream: caller-supplied override for local UDP proxies.
    if (OverrideControlPort != 0) {
        Limelog("Control port override: %u -> %u\n", ControlPortNumber, OverrideControlPort);
        ControlPortNumber = OverrideControlPort;
    }

    return 0;
}

static int processAudioSetupResponse(PRTSP_MESSAGE response) {
    char* sessionId;
    char* pingPayload;
    char* strtokCtx = NULL;

    if (response->message.response.statusCode != 200) {
        Limelog("RTSP SETUP streamid=audio request failed: %d\n",
            response->message.response.statusCode);
        return response->message.response.statusCode;
    }

    // Parse the audio port out of the RTSP SETUP response
    LC_ASSERT(AudioPortNumber == 0);
    if (!parseServerPortFromTransport(response, &AudioPortNumber)) {
        // Use the well known port if parsing fails
        AudioPortNumber = 48000;

        Limelog("Audio port: %u (RTSP parsing failed)\n", AudioPortNumber);
    }
    else {
        Limelog("Audio port: %u\n", AudioPortNumber);
    }
    // VipleStream: caller-supplied override for local UDP proxies.
    if (OverrideAudioPort != 0) {
        Limelog("Audio port override: %u -> %u\n", AudioPortNumber, OverrideAudioPort);
        AudioPortNumber = OverrideAudioPort;
    }

    // Parse the Sunshine ping payload protocol extension if present
    memset(&AudioPingPayload, 0, sizeof(AudioPingPayload));
    pingPayload = getOptionContent(response->options, "X-SS-Ping-Payload");
    if (pingPayload != NULL && strlen(pingPayload) == sizeof(AudioPingPayload.payload)) {
        memcpy(AudioPingPayload.payload, pingPayload, sizeof(AudioPingPayload.payload));
    }

    // Let the audio stream know the port number is now finalized.
    // NB: This is needed because audio stream init happens before RTSP,
    // which is not the case for the video stream.
    notifyAudioPortNegotiationComplete();

    sessionId = getOptionContent(response->options, "Session");
    if (sessionId == NULL) {
        Limelog("RTSP SETUP streamid=audio is missing session attribute\n");
        return -1;
    }

    // Given there is a non-null session id, get the
    // first token of the session until ";", which
    // resolves any 454 session not found errors on
    // standard RTSP server implementations.
    // (i.e - sessionId = "DEADBEEFCAFE;timeout = 90")
    char* sessionToken = strtok_r(sessionId, ";", &strtokCtx);
    if (sessionToken == NULL) {
        Limelog("RTSP SETUP streamid=audio session attribute is empty\n");
        return -1;
    }
    sessionIdString = strdup(sessionToken);
    if (sessionIdString == NULL) {
        Limelog("Failed to duplicate session ID string\n");
        return -1;
    }

    hasSessionId = true;
    return 0;
}

// SETUP video and, for AppVersion >= 5, control. When two preconnected
// sockets are ready, send both requests before reading either response;
// the host handles them serially, so reversed processing order is fine.
// Otherwise fall back to the original one-request-at-a-time path.
static int performVideoAndControlSetups(void) {
    const bool hasControl = AppVersionQuad[0] >= 5;
    char* videoTarget = hasControl ? "streamid=video/0/0" : "streamid=video";

    if (hasControl) {
        SOCKET videoSock = INVALID_SOCKET;
        SOCKET controlSock = INVALID_SOCKET;

        if (takePreconnectPair(&videoSock, &controlSock)) {
            RTSP_MESSAGE videoRequest;
            RTSP_MESSAGE controlRequest;
            RTSP_MESSAGE videoResponse;
            RTSP_MESSAGE controlResponse;
            int error = -1;
            int controlError = -1;
            int videoSend;
            int controlSend = -1;
            int status;

            if (!createSetupRequest(&videoRequest, videoTarget)) {
                closeSocket(videoSock);
                closeSocket(controlSock);
                Limelog("RTSP SETUP streamid=video request failed: -1\n");
                return -1;
            }
            if (!createSetupRequest(&controlRequest, controlStreamId)) {
                freeMessage(&videoRequest);
                closeSocket(videoSock);
                closeSocket(controlSock);
                Limelog("RTSP SETUP streamid=control request failed: -1\n");
                return -1;
            }

            videoSend = sendRtspRequestTcp(videoSock, &videoRequest, &error);
            if (videoSend > 0) {
                controlSend = sendRtspRequestTcp(controlSock, &controlRequest, &controlError);
            }

            if (videoSend == 0) {
                Limelog("Failed to send RTSP message: %d\n", error);
            }
            if (videoSend <= 0) {
                Limelog("RTSP SETUP streamid=video request failed: %d\n", error);
                status = error;
                goto PairCleanup;
            }

            if (!receiveRtspResponseTcp(videoSock, &videoResponse, &error)) {
                Limelog("RTSP SETUP streamid=video request failed: %d\n", error);
                status = error;
                goto PairCleanup;
            }
            closeSocket(videoSock);
            videoSock = INVALID_SOCKET;

            status = processVideoSetupResponse(&videoResponse);
            freeMessage(&videoResponse);
            if (status != 0) {
                goto PairCleanup;
            }

            if (controlSend == 0) {
                Limelog("Failed to send RTSP message: %d\n", controlError);
            }
            if (controlSend <= 0) {
                Limelog("RTSP SETUP streamid=control request failed: %d\n", controlError);
                status = controlError;
                goto PairCleanup;
            }

            if (!receiveRtspResponseTcp(controlSock, &controlResponse, &controlError)) {
                Limelog("RTSP SETUP streamid=control request failed: %d\n", controlError);
                status = controlError;
                goto PairCleanup;
            }
            closeSocket(controlSock);
            controlSock = INVALID_SOCKET;

            status = processControlSetupResponse(&controlResponse);
            freeMessage(&controlResponse);

        PairCleanup:
            if (videoSock != INVALID_SOCKET) {
                closeSocket(videoSock);
            }
            if (controlSock != INVALID_SOCKET) {
                closeSocket(controlSock);
            }
            freeMessage(&videoRequest);
            freeMessage(&controlRequest);
            return status;
        }
    }

    {
        RTSP_MESSAGE response;
        int error = -1;
        int status;

        if (!setupStream(&response, videoTarget, &error)) {
            Limelog("RTSP SETUP streamid=video request failed: %d\n", error);
            return error;
        }

        status = processVideoSetupResponse(&response);
        freeMessage(&response);
        if (status != 0) {
            return status;
        }
    }

    if (hasControl) {
        RTSP_MESSAGE response;
        int error = -1;
        int status;

        if (!setupStream(&response, controlStreamId, &error)) {
            Limelog("RTSP SETUP streamid=control request failed: %d\n", error);
            return error;
        }

        status = processControlSetupResponse(&response);
        freeMessage(&response);
        if (status != 0) {
            return status;
        }
    }

    return 0;
}

// Send audio, video and control SETUPs together when the host advertised that
// SETUP does not need the Session header returned by the audio SETUP. If the
// host still rejects video or control, retry those streams with the Session.
// *attempted is false when fewer than three preconnected sockets are ready.
static int performSetupsWithoutSession(bool* attempted) {
    SOCKET audioSock = INVALID_SOCKET;
    SOCKET videoSock = INVALID_SOCKET;
    SOCKET controlSock = INVALID_SOCKET;
    RTSP_MESSAGE audioRequest;
    RTSP_MESSAGE videoRequest;
    RTSP_MESSAGE controlRequest;
    RTSP_MESSAGE audioResponse;
    RTSP_MESSAGE videoResponse;
    RTSP_MESSAGE controlResponse;
    int audioError = -1;
    int videoError = -1;
    int controlError = -1;
    int audioSend;
    int videoSend = 0;
    int controlSend = 0;
    int status = -1;
    int retryMode = 0;

    *attempted = false;

    if (!takePreconnectTriple(&audioSock, &videoSock, &controlSock)) {
        return 0;
    }
    *attempted = true;

    if (!createSetupRequest(&audioRequest, "streamid=audio/0/0")) {
        closeSocket(audioSock);
        closeSocket(videoSock);
        closeSocket(controlSock);
        Limelog("RTSP SETUP streamid=audio request failed: -1\n");
        return -1;
    }
    if (!createSetupRequest(&videoRequest, "streamid=video/0/0")) {
        freeMessage(&audioRequest);
        closeSocket(audioSock);
        closeSocket(videoSock);
        closeSocket(controlSock);
        Limelog("RTSP SETUP streamid=video request failed: -1\n");
        return -1;
    }
    if (!createSetupRequest(&controlRequest, controlStreamId)) {
        freeMessage(&audioRequest);
        freeMessage(&videoRequest);
        closeSocket(audioSock);
        closeSocket(videoSock);
        closeSocket(controlSock);
        Limelog("RTSP SETUP streamid=control request failed: -1\n");
        return -1;
    }

    audioSend = sendRtspRequestTcp(audioSock, &audioRequest, &audioError);
    if (audioSend > 0) {
        videoSend = sendRtspRequestTcp(videoSock, &videoRequest, &videoError);
        if (videoSend > 0) {
            controlSend = sendRtspRequestTcp(controlSock, &controlRequest, &controlError);
        }
    }

    if (audioSend == 0) {
        Limelog("Failed to send RTSP message: %d\n", audioError);
    }
    if (audioSend <= 0) {
        Limelog("RTSP SETUP streamid=audio request failed: %d\n", audioError);
        status = audioError;
        goto Cleanup;
    }

    if (!receiveRtspResponseTcp(audioSock, &audioResponse, &audioError)) {
        Limelog("RTSP SETUP streamid=audio request failed: %d\n", audioError);
        status = audioError;
        goto Cleanup;
    }
    closeSocket(audioSock);
    audioSock = INVALID_SOCKET;

    status = processAudioSetupResponse(&audioResponse);
    freeMessage(&audioResponse);
    if (status != 0) {
        goto Cleanup;
    }

    if (videoSend == 0) {
        Limelog("Failed to send RTSP message: %d\n", videoError);
    }
    if (videoSend <= 0) {
        Limelog("RTSP SETUP streamid=video request failed: %d\n", videoError);
        status = videoError;
        goto Cleanup;
    }

    if (!receiveRtspResponseTcp(videoSock, &videoResponse, &videoError)) {
        Limelog("RTSP SETUP streamid=video request failed: %d\n", videoError);
        status = videoError;
        goto Cleanup;
    }
    closeSocket(videoSock);
    videoSock = INVALID_SOCKET;

    if (videoResponse.message.response.statusCode != 200) {
        status = videoResponse.message.response.statusCode;
        freeMessage(&videoResponse);
        Limelog("RTSP SETUP streamid=video rejected without Session (%d); retrying with Session\n", status);
        retryMode = 1;
        goto Cleanup;
    }
    status = processVideoSetupResponse(&videoResponse);
    freeMessage(&videoResponse);
    if (status != 0) {
        goto Cleanup;
    }

    if (controlSend == 0) {
        Limelog("Failed to send RTSP message: %d\n", controlError);
    }
    if (controlSend <= 0) {
        Limelog("RTSP SETUP streamid=control request failed: %d\n", controlError);
        status = controlError;
        goto Cleanup;
    }

    if (!receiveRtspResponseTcp(controlSock, &controlResponse, &controlError)) {
        Limelog("RTSP SETUP streamid=control request failed: %d\n", controlError);
        status = controlError;
        goto Cleanup;
    }
    closeSocket(controlSock);
    controlSock = INVALID_SOCKET;

    if (controlResponse.message.response.statusCode != 200) {
        status = controlResponse.message.response.statusCode;
        freeMessage(&controlResponse);
        Limelog("RTSP SETUP streamid=control rejected without Session (%d); retrying with Session\n", status);
        retryMode = 2;
        goto Cleanup;
    }
    status = processControlSetupResponse(&controlResponse);
    freeMessage(&controlResponse);

Cleanup:
    if (audioSock != INVALID_SOCKET) {
        closeSocket(audioSock);
    }
    if (videoSock != INVALID_SOCKET) {
        closeSocket(videoSock);
    }
    if (controlSock != INVALID_SOCKET) {
        closeSocket(controlSock);
    }
    freeMessage(&audioRequest);
    freeMessage(&videoRequest);
    freeMessage(&controlRequest);

    if (retryMode == 1) {
        return performVideoAndControlSetups();
    }
    if (retryMode == 2) {
        RTSP_MESSAGE retryResponse;
        int retryError = -1;

        if (!setupStream(&retryResponse, controlStreamId, &retryError)) {
            Limelog("RTSP SETUP streamid=control request failed: %d\n", retryError);
            return retryError;
        }
        status = processControlSetupResponse(&retryResponse);
        freeMessage(&retryResponse);
        return status;
    }

    return status;
}

// Perform RTSP Handshake with the streaming server machine as part of the connection process
int performRtspHandshake(PSERVER_INFORMATION serverInfo) {
    int ret;
    bool overlappedSetups;

    LC_ASSERT(RtspPortNumber != 0);

    // Initialize global state
    useEnet = (AppVersionQuad[0] >= 5) && (AppVersionQuad[0] <= 7) && (AppVersionQuad[2] < 404);
    currentSeqNumber = 1;
    hasSessionId = false;
    setupsWithoutSessionSupported = false;
    HostMultilinkRebind = false;
    RtpaSetAudioFecDelayNegotiated(false);  // §AUDIO-FEC-DELAY：還沒收到主機確認
    controlStreamId = APP_VERSION_AT_LEAST(7, 1, 431) ? "streamid=control/13/0" : "streamid=control/1/0";
    AudioEncryptionEnabled = false;
    encryptedRtspEnabled = serverInfo->rtspSessionUrl && strstr(serverInfo->rtspSessionUrl, "rtspenc://");
    encryptionCtx = PltCreateCryptoContext();
    decryptionCtx = PltCreateCryptoContext();
#ifdef VIPLE_MPQUIC
    quicSessionProofSetNonce(NULL);  // §Q-SESSION-TOKEN：不可沿用上一場的 nonce
#endif

    // HACK: In order to get GFE to respect our request for a lower audio bitrate, we must
    // fake our target address so it doesn't match any of the PC's local interfaces. It seems
    // that the only way to get it to give you "low quality" stereo audio nowadays is if it
    // thinks you are remote (target address != any local address).
    //
    // We will enable high quality audio if the following are all true:
    // 1. Video bitrate is higher than 15 Mbps (to ensure most bandwidth is reserved for video)
    // 2. The audio decoder has not declared that it is slow
    // 3. The stream is either local or not surround sound (to prevent MTU issues over the Internet)
    LC_ASSERT(StreamConfig.streamingRemotely != STREAM_CFG_AUTO);
    if (StreamConfig.bitrate >= HIGH_AUDIO_BITRATE_THRESHOLD &&
            (AudioCallbacks.capabilities & CAPABILITY_SLOW_OPUS_DECODER) == 0 &&
            (StreamConfig.streamingRemotely != STREAM_CFG_REMOTE || CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(StreamConfig.audioConfiguration) <= 2)) {
        // If we have an RTSP URL string and it was successfully parsed and copied, use that string
        if (serverInfo->rtspSessionUrl == NULL ||
                !parseUrlAddrFromRtspUrlString(serverInfo->rtspSessionUrl, urlAddr, sizeof(urlAddr)) ||
                !PltSafeStrcpy(rtspTargetUrl, sizeof(rtspTargetUrl), serverInfo->rtspSessionUrl)) {
            // If an RTSP URL string was not provided or failed to parse, we will construct one now as best we can.
            //
            // NB: If the remote address is not a LAN address, the host will likely not enable high quality
            // audio since it only does that for local streaming normally. We can avoid this limitation,
            // but only if the caller gave us the RTSP session URL that it received from the host during launch.
            addrToUrlSafeString(&RemoteAddr, urlAddr, sizeof(urlAddr));
            snprintf(rtspTargetUrl, sizeof(rtspTargetUrl), "rtsp%s://%s:%u", useEnet ? "ru" : "", urlAddr, RtspPortNumber);
        }
    }
    else {
        PltSafeStrcpy(urlAddr, sizeof(urlAddr), "0.0.0.0");
        snprintf(rtspTargetUrl, sizeof(rtspTargetUrl), "rtsp%s://%s:%u", useEnet ? "ru" : "", urlAddr, RtspPortNumber);
    }

    switch (AppVersionQuad[0]) {
        case 3:
            rtspClientVersion = 10;
            break;
        case 4:
            rtspClientVersion = 11;
            break;
        case 5:
            rtspClientVersion = 12;
            break;
        case 6:
            // Gen 6 has never been seen in the wild
            rtspClientVersion = 13;
            break;
        case 7:
        default:
            rtspClientVersion = 14;
            break;
    }

    // Setup ENet if required by this GFE version
    if (useEnet) {
        ENetAddress address;
        ENetEvent event;

        enet_address_set_address(&address, (struct sockaddr *)&RemoteAddr, AddrLen);
        enet_address_set_port(&address, RtspPortNumber);

        // Create a client that can use 1 outgoing connection and 1 channel
        client = enet_host_create(RemoteAddr.ss_family, NULL, 1, 1, 0, 0);
        if (client == NULL) {
            ret = -1; goto Exit; // §REVIEW-1103：走 Exit 才會釋放 crypto context
        }

        // Connect to the host
        peer = enet_host_connect(client, &address, 1, 0);
        if (peer == NULL) {
            enet_host_destroy(client);
            client = NULL;
            ret = -1; goto Exit; // §REVIEW-1103：走 Exit 才會釋放 crypto context
        }

        // Wait for the connect to complete
        if (serviceEnetHost(client, &event, RTSP_CONNECT_TIMEOUT_SEC * 1000) <= 0 ||
            event.type != ENET_EVENT_TYPE_CONNECT) {
            Limelog("RTSP: Failed to connect to UDP port %u: error %d\n", RtspPortNumber, LastSocketFail());
            enet_peer_reset(peer);
            peer = NULL;
            enet_host_destroy(client);
            client = NULL;
            ret = -1; goto Exit; // §REVIEW-1103：走 Exit 才會釋放 crypto context
        }

        // Ensure the connect verify ACK is sent immediately
        enet_host_flush(client);
    }

    openPreconnects();

    // §PERF-1113 A19：每個 RTSP 請求各開一條 TCP（約 2 RTT；relay 更久）。Sunshine 系 host 的
    // OPTIONS 與 PLAY 只回 200、不帶任何狀態（session 在 ANNOUNCE 就啟動），略過這兩個；GFE 照舊。
    if (IS_SUNSHINE()) {
        Limelog("[VIPLE-RTSP] Sunshine host: skipping OPTIONS and PLAY\n");
    }
    else {
        RTSP_MESSAGE response;
        int error = -1;

        if (!requestOptions(&response, &error)) {
            Limelog("RTSP OPTIONS request failed: %d\n", error);
            ret = error;
            goto Exit;
        }

        if (response.message.response.statusCode != 200) {
            Limelog("RTSP OPTIONS request failed: %d\n",
                response.message.response.statusCode);
            ret = response.message.response.statusCode;
            freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
            goto Exit;
        }

        freeMessage(&response);
    }

    {
        RTSP_MESSAGE response;
        int error = -1;

        if (!requestDescribe(&response, &error)) {
            Limelog("RTSP DESCRIBE request failed: %d\n", error);
            ret = error;
            goto Exit;
        }

        if (response.message.response.statusCode != 200) {
            Limelog("RTSP DESCRIBE request failed: %d\n",
                response.message.response.statusCode);
            ret = response.message.response.statusCode;
            freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
            goto Exit;
        }

        if (!response.payload) {
            Limelog("RTSP DESCRIBE no content in response\n");
            ret = -1;
            freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
            goto Exit;
        }

        if ((StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) && strstr(response.payload, "PYROWAVE/90000")) {
            if ((serverInfo->serverCodecModeSupport & SCM_PYROWAVE_444_10) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_PYROWAVE_444_10)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_PYROWAVE_444_10;
            }
            else if ((serverInfo->serverCodecModeSupport & SCM_PYROWAVE_MAIN10) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_PYROWAVE_MAIN10)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_PYROWAVE_MAIN10;
            }
            else if ((serverInfo->serverCodecModeSupport & SCM_PYROWAVE_444_8) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_PYROWAVE_444_8)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_PYROWAVE_444_8;
            }
            else {
                NegotiatedVideoFormat = VIDEO_FORMAT_PYROWAVE_MAIN8;
            }
        }
        else if ((StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_AV1) && strstr(response.payload, "AV1/90000")) {
            if ((serverInfo->serverCodecModeSupport & SCM_AV1_HIGH10_444) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_AV1_HIGH10_444)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_AV1_HIGH10_444;
            }
            else if ((serverInfo->serverCodecModeSupport & SCM_AV1_MAIN10) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_AV1_MAIN10)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_AV1_MAIN10;
            }
            else if ((serverInfo->serverCodecModeSupport & SCM_AV1_HIGH8_444) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_AV1_HIGH8_444)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_AV1_HIGH8_444;
            }
            else {
                NegotiatedVideoFormat = VIDEO_FORMAT_AV1_MAIN8;
            }
        }
        else if ((StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_H265) && strstr(response.payload, "sprop-parameter-sets=AAAAAU")) {
            // The RTSP DESCRIBE reply will contain a collection of SDP media attributes that
            // describe the various supported video stream formats and include the SPS, PPS,
            // and VPS (if applicable). We will use this information to determine whether the
            // server can support HEVC. For some reason, they still set the MIME type of the HEVC
            // format to H264, so we can't just look for the HEVC MIME type. What we'll do instead is
            // look for the base 64 encoded VPS NALU prefix that is unique to the HEVC bitstream.
            if ((serverInfo->serverCodecModeSupport & SCM_HEVC_REXT10_444) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H265_REXT10_444)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_H265_REXT10_444;
            }
            else if ((serverInfo->serverCodecModeSupport & SCM_HEVC_MAIN10) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H265_MAIN10)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_H265_MAIN10;
            }
            else if ((serverInfo->serverCodecModeSupport & SCM_HEVC_REXT8_444) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H265_REXT8_444)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_H265_REXT8_444;
            }
            else {
                NegotiatedVideoFormat = VIDEO_FORMAT_H265;
            }
        }
        else {
            if ((serverInfo->serverCodecModeSupport & SCM_H264_HIGH8_444) && (StreamConfig.supportedVideoFormats & VIDEO_FORMAT_H264_HIGH8_444)) {
                NegotiatedVideoFormat = VIDEO_FORMAT_H264_HIGH8_444;
            }
            else {
                NegotiatedVideoFormat = VIDEO_FORMAT_H264;
            }

            // Dimensions over 4096 are only supported with HEVC on NVENC
            if (StreamConfig.width > 4096 || StreamConfig.height > 4096) {
                Limelog("WARNING: Host PC doesn't support HEVC. Streaming at resolutions above 4K using H.264 will likely fail!\n");
            }
        }

        // Look for the SDP attribute that indicates we're dealing with a server that supports RFI
        ReferenceFrameInvalidationSupported = strstr(response.payload, "x-nv-video[0].refPicInvalidation") != NULL;
        if (!ReferenceFrameInvalidationSupported) {
            Limelog("Reference frame invalidation is not supported by this host\n");
        }

        // Look for the Sunshine feature flags in the SDP attributes
        if (!parseSdpAttributeToUInt(response.payload, "x-ss-general.featureFlags", &SunshineFeatureFlags)) {
            SunshineFeatureFlags = 0;
        }

        // Sunshine hosts that accept SETUP before the Session header is known
        // advertise it in DESCRIBE; old hosts keep the original SETUP order.
        setupsWithoutSessionSupported = hostAdvertisesSetupsWithoutSession(response.payload);
        HostMultilinkRebind = hostAdvertisesMultilinkRebind(response.payload);

        // Look for the Sunshine encryption flags in the SDP attributes
        if (!parseSdpAttributeToUInt(response.payload, "x-ss-general.encryptionSupported", &EncryptionFeaturesSupported)) {
            EncryptionFeaturesSupported = 0;
        }
        if (!parseSdpAttributeToUInt(response.payload, "x-ss-general.encryptionRequested", &EncryptionFeaturesRequested)) {
            EncryptionFeaturesRequested = 0;
        }
        EncryptionFeaturesEnabled = 0;

#ifdef VIPLE_MPQUIC
        // §Q-SESSION-TOKEN（R020）：server 給了 nonce＝它會驗 MP-QUIC 的場次證明（舊 server 沒有這一行）
        {
            unsigned char proofNonce[QUIC_SESSION_NONCE_LEN];
            int proofCertBound = 0;
            if (quicProofParseSdpEx(response.payload, proofNonce, &proofCertBound)) {
                quicSessionProofSetOffer(proofNonce, proofCertBound);
                Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: host offers QUIC session proof%s\n",
                        proofCertBound ? " (certificate-bound v2)" : "");
            }
        }
#endif

        // Parse the Opus surround parameters out of the RTSP DESCRIBE response.
        ret = parseOpusConfigurations(&response);
        if (ret != 0) {
            freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
            goto Exit;
        }

        freeMessage(&response);
    }

    overlappedSetups = false;
    if (setupsWithoutSessionSupported && AppVersionQuad[0] >= 5) {
        ret = performSetupsWithoutSession(&overlappedSetups);
        if (overlappedSetups && ret != 0) {
            goto Exit;
        }
    }

    if (!overlappedSetups) {
        {
            RTSP_MESSAGE response;
            int error = -1;

            if (!setupStream(&response,
                             AppVersionQuad[0] >= 5 ? "streamid=audio/0/0" : "streamid=audio",
                             &error)) {
                Limelog("RTSP SETUP streamid=audio request failed: %d\n", error);
                ret = error;
                goto Exit;
            }

            ret = processAudioSetupResponse(&response);
            freeMessage(&response);
            if (ret != 0) {
                goto Exit;
            }
        }

        ret = performVideoAndControlSetups();
        if (ret != 0) {
            goto Exit;
        }
    }

    {
        RTSP_MESSAGE response;
        int error = -1;

        if (!sendVideoAnnounce(&response, &error)) {
            Limelog("RTSP ANNOUNCE request failed: %d\n", error);
            ret = error;
            goto Exit;
        }

        if (response.message.response.statusCode != 200) {
            Limelog("RTSP ANNOUNCE request failed: %d\n",
                response.message.response.statusCode);
            ret = response.message.response.statusCode;
            freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
            goto Exit;
        }

        // §AUDIO-FEC-DELAY：只有主機在 ANNOUNCE 200 OK 明確回 X-Viple-Audio-Fec-Delay: 1
        // 才代表這場真的會延後送同位包；舊 host 沒有這個標頭，維持原本的等待規則（不多等）。
        {
            char* fecDelayHeader = getOptionContent(response.options, "X-Viple-Audio-Fec-Delay");
            RtpaSetAudioFecDelayNegotiated(fecDelayHeader != NULL && strcmp(fecDelayHeader, "1") == 0);
        }

        freeMessage(&response);
    }

    if (IS_SUNSHINE()) {
        // §PERF-1113 A19：不送 PLAY（理由見上面略過 OPTIONS 的地方）
    }
    // GFE 3.22 uses a single PLAY message
    else if (APP_VERSION_AT_LEAST(7, 1, 431)) {
        RTSP_MESSAGE response;
        int error = -1;

        if (!playStream(&response, "/", &error)) {
            Limelog("RTSP PLAY request failed: %d\n", error);
            ret = error;
            goto Exit;
        }

        if (response.message.response.statusCode != 200) {
            Limelog("RTSP PLAY failed: %d\n",
                response.message.response.statusCode);
            ret = response.message.response.statusCode;
            freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
            goto Exit;
        }

        freeMessage(&response);
    }
    else {
        {
            RTSP_MESSAGE response;
            int error = -1;

            if (!playStream(&response, "streamid=video", &error)) {
                Limelog("RTSP PLAY streamid=video request failed: %d\n", error);
                ret = error;
                goto Exit;
            }

            if (response.message.response.statusCode != 200) {
                Limelog("RTSP PLAY streamid=video failed: %d\n",
                    response.message.response.statusCode);
                ret = response.message.response.statusCode;
                freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
                goto Exit;
            }

            freeMessage(&response);
        }

        {
            RTSP_MESSAGE response;
            int error = -1;

            if (!playStream(&response, "streamid=audio", &error)) {
                Limelog("RTSP PLAY streamid=audio request failed: %d\n", error);
                ret = error;
                goto Exit;
            }

            if (response.message.response.statusCode != 200) {
                Limelog("RTSP PLAY streamid=audio failed: %d\n",
                    response.message.response.statusCode);
                ret = response.message.response.statusCode;
                freeMessage(&response); // §REVIEW-1103：已解析的回應在錯誤路徑也要釋放
                goto Exit;
            }

            freeMessage(&response);
        }
    }


    ret = 0;
    Limelog("[VIPLE-RTSP] handshake took %d ms (first connection %d ms, %d request(s) on connections opened in advance)\n",
            (int)(PltGetMillis() - preconnect.startMs), preconnect.firstConnectMs, preconnect.used);

Exit:
    closePreconnects();

    // Cleanup the ENet stuff
    if (useEnet) {
        if (peer != NULL) {
            enet_peer_disconnect_now(peer, 0);
            peer = NULL;
        }

        if (client != NULL) {
            enet_host_destroy(client);
            client = NULL;
        }
    }

    if (sessionIdString != NULL) {
        free(sessionIdString);
        sessionIdString = NULL;
    }

    PltDestroyCryptoContext(encryptionCtx);
    PltDestroyCryptoContext(decryptionCtx);
    decryptionCtx = encryptionCtx = NULL;

    return ret;
}
