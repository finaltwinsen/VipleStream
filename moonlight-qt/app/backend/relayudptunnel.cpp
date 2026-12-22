/**
 * VipleStream: UDP Tunnel through Relay (client side)
 * See relayudptunnel.h for the design overview.
 */
#include "relayudptunnel.h"
#include "relaytls.h"
#include "relaytunnelpeers.h"
#include "relaywsio.h"  // §REVIEW-1213 H22

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <QSslSocket>
#include <QTcpSocket>
#include <QUrl>

#include <SDL_log.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int socklen_t;
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define closesocket close
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
typedef int SOCKET;
#endif

extern "C" {
#include "UdpTunnel.h"
}

/* --------------------------------------------------------------
 * WebSocket frame helpers (reuse the same masking pattern as
 * relaytcptunnel.cpp). Client→server frames MUST be masked per
 * RFC 6455 §5.3.
 * -------------------------------------------------------------- */

static QByteArray wsFrame(const QByteArray &payload) {
    // §REVIEW-1213 M6：改用共用的編碼（長度 ≥ 65536 時原本的 int 右移 32～56 位元是未定義行為／被截斷成 16 位元）
    return RelayWs::clientFrame(payload);
}

// §REVIEW-1213 H22／M6：WS 訊框改由 relaywsio.h 的 RelayWs::readFrame 讀（跨呼叫保留半個訊框；len＝127 檢查短讀）

/* --------------------------------------------------------------
 * Lifecycle glue
 * -------------------------------------------------------------- */

RelayUdpTunnel::RelayUdpTunnel(const QString &relayUrl,
                               const QString &relayPsk,
                               const QString &serverUuid,
                               const QVector<uint16_t> &serverPorts,
                               const QString &peerUuid)
    : m_RelayUrl(relayUrl),
      m_RelayPsk(relayPsk),
      m_ServerUuid(serverUuid),
      m_ServerPorts(serverPorts),
      m_PeerUuid(peerUuid) {}

RelayUdpTunnel::~RelayUdpTunnel() {
    stop();
    // §REVIEW-1104：限時 wait 結束時執行緒可能還在寫成員；要等 isFinished 再讓 QThread 解構
    wait();
}

void RelayUdpTunnel::stop() {
    m_Stop = true;
    // §REVIEW-1104：只設旗標不會打斷 waitForEncrypted／wsReadFrame，關掉 socket 阻塞呼叫才會返回
    QMutexLocker lk(&m_SockMutex);
    if (m_WsFd != -1) {
#ifdef _WIN32
        ::shutdown((SOCKET)m_WsFd, SD_BOTH);
#else
        ::shutdown((int)m_WsFd, SHUT_RDWR);
#endif
    }
    // §REVIEW-1215 R048：不要在 stop() 關掉 tunnel UDP socket；run() 還在用區域變數 tunnelSock，
    // 這個 fd 被關後可能立刻被別處重用。只設 m_Stop，select() 最多 2 ms 就會返回，讓 run() 自己收尾關閉。
}

bool RelayUdpTunnel::startAndWaitReady(int timeoutMs) {
    QThread::start();
    int waited = 0;
    while (waited < timeoutMs && !m_Ready.load() && !m_AllocFailed.load() && !m_Stop.load()) {
        QThread::msleep(50);
        waited += 50;
    }
    return m_Ready.load();
}

/* --------------------------------------------------------------
 * Worker thread — owns the WS control channel, the tunnel UDP
 * socket, and all the local proxy sockets.
 *
 * This code intentionally uses raw Berkeley sockets instead of
 * QUdpSocket because the proxy loop needs blocking select/poll
 * semantics on three or more file descriptors in a single thread,
 * which QUdpSocket's signal/slot API doesn't express cleanly.
 * -------------------------------------------------------------- */

namespace {
struct ProxySock {
    SOCKET fd = INVALID_SOCKET;
    uint16_t serverPort = 0;      // e.g. 47998 / 48000 / 47999
    uint16_t localPort = 0;       // OS-assigned local ephemeral port
    uint16_t clientPort = 0;      // learned on first packet from common-c
};

// Resolve hostname to a single sockaddr_in (IPv4). Returns true on success.
bool resolveIpv4(const QString &host, uint16_t port, sockaddr_in &out) {
    memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(port);

    QByteArray hostBytes = host.toUtf8();
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(hostBytes.constData(), nullptr, &hints, &res) != 0 || !res) {
        return false;
    }
    out.sin_addr = ((sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}
}  // namespace

void RelayUdpTunnel::run() {
    // §REVIEW-1104：stop() 與這裡的 close 共用 m_SockMutex，避免關到已經重用的 fd
    auto publishWs = [this](QAbstractSocket *sock) {
        qintptr fd = sock ? sock->socketDescriptor() : -1;
        QMutexLocker lk(&m_SockMutex);
        m_WsFd = fd;
        if (m_Stop.load() && fd != -1) {
#ifdef _WIN32
            ::shutdown((SOCKET)fd, SD_BOTH);
#else
            ::shutdown((int)fd, SHUT_RDWR);
#endif
        }
    };
    auto releaseWs = [this](QAbstractSocket *sock) {
        if (!sock) {
            return;
        }
        {
            QMutexLocker lk(&m_SockMutex);
            m_WsFd = -1;
        }
        delete sock;
    };
    auto publishTunnel = [this](SOCKET s) -> SOCKET {
        QMutexLocker lk(&m_SockMutex);
        if (s == INVALID_SOCKET) {
            m_TunnelFd = -1;
            return INVALID_SOCKET;
        }
        if (m_Stop.load()) {
            ::closesocket(s);
            m_TunnelFd = -1;
            return INVALID_SOCKET;
        }
        m_TunnelFd = (qintptr)s;
        return s;
    };
    auto releaseTunnel = [this](SOCKET s) -> SOCKET {
        if (s == INVALID_SOCKET) {
            return INVALID_SOCKET;
        }
        QMutexLocker lk(&m_SockMutex);
        if (m_TunnelFd != -1 && m_TunnelFd == (qintptr)s) {
            ::closesocket(s);
            m_TunnelFd = -1;
        }
        return INVALID_SOCKET;
    };

    /* ---------- 1. Connect to relay over WS ---------- */
    QUrl url(m_RelayUrl);
    bool useTls = (url.scheme() == "wss");
    QString host = url.host();
    int wsPort = url.port(useTls ? 443 : 9999);
    if (host.isEmpty()) {
        QString raw = m_RelayUrl;
        if (raw.startsWith("wss://")) { raw = raw.mid(6); useTls = true; }
        else if (raw.startsWith("ws://")) { raw = raw.mid(5); }
        int ci = raw.lastIndexOf(':');
        if (ci > 0) { host = raw.left(ci); wsPort = raw.mid(ci + 1).toInt(); }
        else host = raw;
    }

    // §REVIEW-1213 M7：明文 ws:// 只給本機、私有網段與 Tailscale 位址
    if (!useTls && !RelayWs::plainWsAllowed(host.toStdString())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UDPTUN] refusing plain ws:// to a public address; use wss://");
        m_AllocFailed = true;
        return;
    }

    QAbstractSocket *ws = nullptr;
    if (useTls) {
        auto ssl = new QSslSocket();
        RelayTls::install(ssl, host, wsPort);  // §RELAY-TLS：系統信任＋主機名稱；自簽釘選指紋
        ssl->connectToHostEncrypted(host, wsPort);
        publishWs(ssl);
        if (!ssl->waitForEncrypted(10000)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] TLS connect failed: %s",
                        qPrintable(ssl->errorString()));
            releaseWs(ssl);
            m_AllocFailed = true;
            return;
        }
        ws = ssl;
    } else {
        auto tcp = new QTcpSocket();
        tcp->connectToHost(host, wsPort);
        publishWs(tcp);
        if (!tcp->waitForConnected(10000)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] TCP connect failed");
            releaseWs(tcp);
            m_AllocFailed = true;
            return;
        }
        ws = tcp;
    }
    // §REVIEW-1104：連上之後 fd 才穩定；若 stop() 在這之前跑過，這裡會補 shutdown
    publishWs(ws);
    // Disable Nagle — we're shipping per-packet RTP through this
    // socket and batching inflates latency by hundreds of ms.
    ws->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    // Generous receive buffer so bursty inbound video doesn't hit
    // TCP-level backpressure before the read thread catches up.
    // Intentionally DO NOT enlarge SendBufferSize: with a small OS
    // send buffer, a full kernel buffer makes Qt's bytesToWrite()
    // rise promptly so our backlog-drop gate can fire. A 4 MiB
    // kernel send buffer was silently absorbing 4 MiB of unsent
    // video on mouse movement, making bytesToWrite() stay at 0
    // while latency ballooned past 20 s.
    ws->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption,
                        4 * 1024 * 1024);

    // WS HTTP upgrade
    QByteArray wsKey(16, 0);
    QRandomGenerator::global()->fillRange((quint32 *)wsKey.data(), 4);
    QString httpReq = QString(
        "GET / HTTP/1.1\r\nHost: %1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: %2\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n")
        .arg(host).arg(QString(wsKey.toBase64()));
    ws->write(httpReq.toUtf8());
    ws->waitForBytesWritten(5000);

    QByteArray hsResp;
    // §REVIEW-1104：對端慢慢送、始終沒有結尾時這個迴圈不看 m_Stop，stop 之後要能離開
    while (hsResp.size() < 8192 && !m_Stop.load()) {
        if (ws->bytesAvailable() == 0 && !ws->waitForReadyRead(5000)) break;
        QByteArray chunk = ws->peek(ws->bytesAvailable());
        // §REVIEW-1215 SV-R048：終止符可能被 TCP 切在兩次讀取之間；改在「已讀的＋這次 peek 到的」裡找
        // （從舊資料的最後 3 個位元組起），找到時只從 socket 讀到終止符為止，後面的訊框留給 FrameDecoder
        const int prevLen = hsResp.size();
        int endIdx = QByteArray(hsResp + chunk).indexOf("\r\n\r\n", qMax(0, prevLen - 3));
        if (endIdx >= 0) { hsResp.append(ws->read(endIdx + 4 - prevLen)); break; }
        hsResp.append(ws->readAll());
    }
    // §REVIEW-1215 R048：不修——握手照舊只看回應裡有沒有 101。照 RFC 6455 驗 Sec-WebSocket-Accept 的話，
    // 現行 relay（relay_server.py 的 WS_MAGIC）用的不是 RFC 的 GUID，握手必定失敗（同 §REVIEW-1215 R020 的決定）。
    if (!hsResp.contains("101")) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UDPTUN] WS handshake failed");
        releaseWs(ws); m_AllocFailed = true; return;
    }

    // §REVIEW-1213 H22：這條 WS 連線從頭到尾共用一個 decoder（握手只讀到 \r\n\r\n，後面的位元組留在 socket 裡）
    RelayWs::FrameDecoder wsDec;

    // Register as client。開場前宣告過的 peer UUID 整場沿用；沒給時才退回舊的隨機產生。
    QString clientUuid = m_PeerUuid;
    if (clientUuid.isEmpty()) {
        clientUuid = "udptun-" + m_ServerUuid.left(8) + "-" +
                     QString::number(QRandomGenerator::global()->generate(), 16).left(6);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RELAY-BIND] udp tunnel peer=%s (%s)",
                qPrintable(QString::fromStdString(RelayTunnelPeers::logId(clientUuid.toStdString()))),
                m_PeerUuid.isEmpty() ? "not declared" : "declared");
    QString pskHash;
    if (!m_RelayPsk.isEmpty()) {
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256);
        mac.setKey(m_RelayPsk.toUtf8());
        mac.addData(clientUuid.toUtf8());
        pskHash = mac.result().toHex().left(16);
    }
    {
        QJsonObject reg;
        reg["type"] = "register";
        reg["uuid"] = clientUuid;
        reg["role"] = "client";
        reg["psk_hash"] = pskHash;
        // §RELAY-UDP-V2：只有配置 UDP flow 的這條連線要宣告；舊 relay 會忽略這個欄位
        reg["caps"] = QJsonArray{QStringLiteral(VP_UDPTUNNEL_CAP_V2)};
        ws->write(wsFrame(QJsonDocument(reg).toJson(QJsonDocument::Compact)));
        ws->waitForBytesWritten(5000);
        QByteArray registered;
        RelayWs::readFrame(ws, wsDec, 5000, &registered);  // consume registered
    }

    /* ---------- 2. Request a tunnel flow ---------- */
    QString requestId = QString::number(QRandomGenerator::global()->generate(), 16)
                        + QString::number(QRandomGenerator::global()->generate(), 16);
    {
        QJsonObject req;
        req["type"] = "udp_tunnel_allocate";
        req["request_id"] = requestId;
        req["target_uuid"] = m_ServerUuid;
        ws->write(wsFrame(QJsonDocument(req).toJson(QJsonDocument::Compact)));
        ws->waitForBytesWritten(5000);
    }

    VpTunnelEndpoint flow = {};
    uint16_t flowId = 0;
    QString relayUdpHost;
    uint16_t relayUdpPort = 0;
    {
        QByteArray reply;
        if (RelayWs::readFrame(ws, wsDec, 7000, &reply) != RelayWs::ReadResult::Frame || reply.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] allocate timeout");
            releaseWs(ws); m_AllocFailed = true; return;
        }
        QJsonObject o = QJsonDocument::fromJson(reply).object();
        if (o["type"].toString() != "udp_tunnel_allocated" ||
            o["request_id"].toString() != requestId) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] unexpected reply: %s",
                        qPrintable(o["type"].toString()));
            releaseWs(ws); m_AllocFailed = true; return;
        }
        int fid = o["flow_id"].toInt(0);
        // §RELAY-UDP-V2：沒有 proto 欄位＝v1（舊 relay，或 host 沒宣告能力），兩端共用 token；proto 2 是每一側各兩把
        const int proto = o.contains("proto") ? o["proto"].toInt(0) : 1;
        auto readToken = [&o](const char *key, uint8_t *out) {
            const QByteArray hex = o[QLatin1String(key)].toString().toLatin1();
            return VpTunnel_hex_to_token(hex.constData(), out) != 0;
        };
        bool allocOk = fid > 0 && fid <= 0xFFFF;
        if (allocOk && proto == 2) {
            uint8_t sendToken[VP_UDPTUNNEL_TOKEN_LEN];
            uint8_t recvToken[VP_UDPTUNNEL_TOKEN_LEN];
            allocOk = readToken("send_token", sendToken) && readToken("recv_token", recvToken);
            if (allocOk) {
                VpTunnelEndpoint_initV2(&flow, (uint16_t)fid, sendToken, recvToken);
            }
        }
        else if (allocOk && proto == 1) {
            uint8_t token[VP_UDPTUNNEL_TOKEN_LEN];
            allocOk = readToken("token", token);
            if (allocOk) {
                VpTunnelEndpoint_initV1(&flow, (uint16_t)fid, token);
            }
        }
        else {
            allocOk = false;
        }
        if (!allocOk) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] malformed allocated payload (proto=%d)", proto);
            releaseWs(ws); m_AllocFailed = true; return;
        }
        flowId = (uint16_t)fid;
        relayUdpHost = o["relay_udp_host"].toString();
        relayUdpPort = (uint16_t)o["relay_udp_port"].toInt(0);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UDPTUN] flow_id=%u proto=%d udp=%s:%u",
                    flowId, flow.proto, qPrintable(relayUdpHost), relayUdpPort);
    }

    /* ---------- 3. Pick carrier: UDP if the relay has an advertised
     *                 UDP host we can actually reach, otherwise fall
     *                 back to WS binary frames over the same WSS
     *                 connection we just registered on. The WS carrier
     *                 is slower but works in environments where direct
     *                 UDP to the relay is blocked (e.g. Cloudflare WARP
     *                 or an ISP that drops UDP to public addresses).
     * -------------------------------------------------------------- */
    sockaddr_in relayAddr = {};
    SOCKET tunnelSock = INVALID_SOCKET;
    bool useUdpCarrier = false;
    if (!relayUdpHost.isEmpty() && relayUdpPort > 0 &&
        resolveIpv4(relayUdpHost, relayUdpPort, relayAddr)) {
        tunnelSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (tunnelSock != INVALID_SOCKET) {
            sockaddr_in anyAddr = {};
            anyAddr.sin_family = AF_INET;
            anyAddr.sin_addr.s_addr = htonl(INADDR_ANY);
            bind(tunnelSock, (sockaddr *)&anyAddr, sizeof(anyAddr));
            // §REVIEW-1104：公布 fd，stop() 才能關掉這顆 UDP socket 讓 select 返回
            tunnelSock = publishTunnel(tunnelSock);
            if (tunnelSock != INVALID_SOCKET) {
                useUdpCarrier = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UDPTUN] carrier=UDP_RELAY %s:%u",
                            qPrintable(relayUdpHost), relayUdpPort);
            }
        }
    }
    if (!useUdpCarrier) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UDPTUN] carrier=WS_RELAY (udp_host='%s' unreachable)",
                    qPrintable(relayUdpHost));
    }

    /* ---------- 4. Bind local proxy sockets on 127.0.0.1 ----------
     *
     * We let the OS assign the local port (bind port 0) rather than
     * using the Sunshine logical ports like 47998 verbatim. Windows
     * hosts with Hyper-V / WSL2 running often have stealth UDP port
     * reservations covering the 47xxx-48xxx range (a known
     * Hyper-V / winnat leak), so a deterministic bind fails with
     * WSAEADDRINUSE even though netstat shows the port as free.
     *
     * The ephemeral local port is then published via portMap() so
     * session.cpp can rewrite the RTSP SETUP responses that pass
     * through the TCP tunnel (see RelayTcpTunnel's data rewriter) and
     * moonlight-common-c targets 127.0.0.1:<ephemeral> instead of
     * 127.0.0.1:<server_port>.
     * -------------------------------------------------------------- */
    QVector<ProxySock> proxies;
    proxies.reserve(m_ServerPorts.size());
    bool anyBindFailed = false;
    for (uint16_t p : m_ServerPorts) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] socket() for server port %u failed", p);
            anyBindFailed = true;
            break;
        }
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_port = 0;  // OS-assigned
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (bind(s, (sockaddr *)&a, sizeof(a)) < 0) {
#ifdef _WIN32
            int err = WSAGetLastError();
#else
            int err = errno;
#endif
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] bind 127.0.0.1:0 (for server port %u) "
                        "failed (err=%d)", p, err);
            closesocket(s);
            anyBindFailed = true;
            break;
        }
        // Read back the OS-chosen port.
        sockaddr_in got = {};
        socklen_t gotLen = sizeof(got);
        uint16_t localPort = 0;
        if (getsockname(s, (sockaddr *)&got, &gotLen) != 0 ||
            (localPort = ntohs(got.sin_port)) == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] getsockname failed for server port %u", p);
            closesocket(s);
            anyBindFailed = true;
            break;
        }
        ProxySock ps;
        ps.fd = s;
        ps.serverPort = p;
        ps.localPort = localPort;
        proxies.append(ps);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UDPTUN] proxy bound 127.0.0.1:%u -> server port %u",
                    localPort, p);
    }
    // §REVIEW-1215 R048：任何一個要求的 port 綁不起來就不能回報 ready；否則 portMap 缺項，
    // RTSP rewrite 找不到對應的 local proxy，該通道會直接失敗。
    if (m_ServerPorts.isEmpty() || anyBindFailed || proxies.size() != m_ServerPorts.size()) {
        for (auto &ps : proxies) {
            if (ps.fd != INVALID_SOCKET) closesocket(ps.fd);
        }
        tunnelSock = releaseTunnel(tunnelSock);
        releaseWs(ws); m_AllocFailed = true; return;
    }
    // Publish the port map so RelayTcpTunnel can rewrite RTSP replies.
    {
        QMutexLocker lk(&m_PortMapMutex);
        m_PortMap.clear();
        for (const auto &ps : proxies) {
            m_PortMap.append({ps.serverPort, ps.localPort});
        }
    }

    m_UdpCarrier.store(useUdpCarrier);  // §REVIEW-1213 RELAY-CAP：session.cpp 讀，要在 m_Ready 之前
    m_Ready.store(true);

    /* ---------- 5. Proxy loop ----------
     *
     * Two carrier modes:
     *   - UDP: one select() over proxy sockets + the tunnel UDP socket;
     *     proxy → sendto(tunnel), tunnel → parse → sendto(proxy).
     *   - WS:  select() only over proxy sockets; proxy → encode →
     *     ws_send_binary. A dedicated reader thread drains inbound WS
     *     binary frames (the shared WS socket is already open and
     *     registered on the relay; the relay routes WS binary frames
     *     between peers when we're on flow N).
     *
     * The proxies vector is captured by the WS reader thread by
     * reference because clientPort is learned lazily on the main
     * thread; the mutex `proxy_mtx` guards those reads.
     * -------------------------------------------------------------- */
    // 隧道封包總長上限 2048（relay 與 host 相同）；標頭 v1 24、v2 32 bytes，所以 payload 上限是 2024／2016，
    // 影像、音訊、ENet 封包都低於此（使用者自訂的 packetSize 由 session.cpp 用 RelayStreamPlan::tunnelPacketSize 壓過）。
    // 塞不下的由 encode 回 0 丟掉
    uint8_t rxbuf[2048];
    uint8_t txbuf[2048];
    quint64 txOversize = 0;
    // §REVIEW-1104：UDP carrier 視訊封包可到 packetSize+40，2048 會截斷；改 64KB，塞不下就丟並只記一次
    uint8_t tunnelRx[65536];
    bool tunnelRxTruncLogged = false;

    auto deliver_to_proxy = [&](uint16_t srcPort,
                                const uint8_t *payload, size_t payloadLen) {
        for (const auto &ps : proxies) {
            if (ps.serverPort != srcPort) continue;
            if (ps.clientPort == 0) return;   // not learned yet
            sockaddr_in dst = {};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(ps.clientPort);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            sendto(ps.fd, (const char *)payload, (int)payloadLen, 0,
                   (sockaddr *)&dst, sizeof(dst));
            return;
        }
    };

    // §RELAY-UDP-V2：UDP 與 WS 兩種 carrier 共用的收包處理：依 flow 的版本驗章，v2 再過重放視窗。
    // 丟棄只在第一次與之後每 500 個記一行。
    quint64 rxReplayDrops = 0;
    quint64 rxInvalidDrops = 0;
    quint64 rxProtoDrops = 0;
    auto handle_tunnel_packet = [&](const uint8_t *data, size_t len) {
        uint16_t srcPort = 0, dstPort = 0;
        const uint8_t *payload = nullptr;
        size_t payloadLen = 0;
        quint64 *drops = nullptr;
        const char *reason = nullptr;
        switch (VpTunnelEndpoint_parse(&flow, data, len, &srcPort, &dstPort, &payload, &payloadLen)) {
        case VP_TUNNEL_RX_OK:
            deliver_to_proxy(srcPort, payload, payloadLen);
            return;
        case VP_TUNNEL_RX_NOT_TUNNEL:
            // Might be a stray text control frame (e.g.
            // udp_tunnel_closed) — silently ignore.
            return;
        case VP_TUNNEL_RX_REPLAY:
            drops = &rxReplayDrops;
            reason = "replayed or too old";
            break;
        case VP_TUNNEL_RX_WRONG_PROTO:
            drops = &rxProtoDrops;
            reason = "wrong packet version";
            break;
        case VP_TUNNEL_RX_INVALID:
            drops = &rxInvalidDrops;
            reason = "bad header or tag";
            break;
        }
        if (drops == nullptr) {
            return;
        }
        ++*drops;
        if (*drops == 1 || (*drops % 500) == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UDPTUN] dropped inbound packet: %s (flow_id=%u proto=%d count=%llu)",
                        reason, flowId, flow.proto, (unsigned long long)*drops);
        }
    };

    // One helper for the send side — picks the active carrier.
    auto send_carrier = [&](const uint8_t *data, size_t len) {
        if (useUdpCarrier) {
            sendto(tunnelSock, (const char *)data, (int)len, 0,
                   (sockaddr *)&relayAddr, sizeof(relayAddr));
            return;
        }
        // WS binary frame (opcode 0x2), masked per RFC 6455 §5.3.
        QByteArray frame;
        frame.append((char)0x82);   // FIN + binary
        if (len < 126) {
            frame.append((char)(0x80 | len));
        } else if (len < 65536) {
            frame.append((char)(0x80 | 126));
            frame.append((char)(len >> 8));
            frame.append((char)(len & 0xFF));
        } else {
            frame.append((char)(0x80 | 127));
            for (int i = 7; i >= 0; i--) {
                frame.append((char)((len >> (i * 8)) & 0xFF));
            }
        }
        quint32 maskVal = QRandomGenerator::global()->generate();
        QByteArray mask((const char *)&maskVal, 4);
        frame.append(mask);
        for (size_t i = 0; i < len; i++) {
            frame.append((char)(data[i] ^ (uint8_t)mask[i % 4]));
        }
        // Bufferbloat gate: Qt's internal write buffer is unbounded
        // by default. When TCP can't drain fast enough (e.g. the
        // Cloudflare Tunnel path saturates on a 20 Mbps video burst)
        // write() keeps appending bytes; we measured 23 s of
        // accumulated latency that way on continuous mouse movement.
        //
        // RTP video / audio / ENet control are all loss-tolerant
        // (RTP recovers via FEC + NACK; ENet retransmits), so when
        // the outgoing backlog exceeds the threshold we drop the
        // frame instead of queuing it. Keeps end-to-end latency
        // bounded by roughly THRESHOLD / throughput.
        // 32 KB ≈ 175 ms of one-way latency at 1.5 Mbps (the tunnel
        // bitrate cap). At 64 KB we saw mouse-move bursts produce
        // multi-second queue build-up that visibly froze the picture
        // before a decoder-queue-overflow storm crashed the client.
        // Smaller threshold = more drops on bursts, but RTP/ENet both
        // recover from loss far better than they recover from latency.
        constexpr qint64 BACKLOG_DROP_THRESHOLD = 32 * 1024;
        qint64 backlog = ws->bytesToWrite();
        if (backlog > BACKLOG_DROP_THRESHOLD) {
            static std::atomic<int> drops{0};
            int n = drops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1 || (n % 200) == 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UDPTUN] backlog drop #%d "
                            "(bytesToWrite=%lld)",
                            n, (long long)backlog);
            }
            return;  // silently drop
        }
        ws->write(frame);
        ws->flush();
    };

    // §REVIEW-1213 RELAY-KEEPALIVE：UDP carrier 時這條 WS 原本註冊完就不再送任何訊框，relay 對每條 WS 有 120 秒的
    // 閒置逾時，到時把這個 client 登出、連同它的 UDP flow 一起關掉——走 UDP 中繼的串流約 2 分鐘就斷。
    // 每 20 秒送一次 ping，順便把 relay 回的 pong（與其他文字訊框）讀掉，免得堆在接收緩衝區。
    QElapsedTimer wsKeepalive;
    wsKeepalive.start();
    qint64 wsLastDrainMs = 0;
    qint64 wsLastPingMs = 0;
    bool wsKeepaliveLost = false;
    bool flowClosed = false;

    // Single-threaded loop. We can't use a separate reader thread on
    // the WS socket because QAbstractSocket is thread-affined — the
    // write side on this thread would race with reads on another.
    // Instead, each iteration: poll proxies with select (short timeout)
    // and additionally drain any pending WS frames (only in WS mode).
    while (!m_Stop.load() && !flowClosed) {
        if (useUdpCarrier && !wsKeepaliveLost && wsKeepalive.elapsed() - wsLastDrainMs >= 1000) {
            wsLastDrainMs = wsKeepalive.elapsed();
            if (wsLastDrainMs - wsLastPingMs >= 20000) {
                wsLastPingMs = wsLastDrainMs;
                ws->write(wsFrame(QByteArrayLiteral("{\"type\":\"ping\"}")));
            }
            // 同下面 WS carrier 的做法：這個 QThread 沒有事件迴圈，wss（QSslSocket）的加解密要靠 processEvents／waitFor* 推進
            QCoreApplication::processEvents(QEventLoop::AllEvents, 0);
            ws->flush();
            if (ws->bytesToWrite() > 0) {
                ws->waitForBytesWritten(0);
            }
            if (ws->bytesAvailable() == 0) {
                ws->waitForReadyRead(0);
            }
            for (;;) {
                QByteArray frame;
                const RelayWs::ReadResult rr = RelayWs::readFrame(ws, wsDec, 0, &frame);
                if (rr == RelayWs::ReadResult::Closed) {
                    // relay 那邊斷了：flow 已經被 relay 收掉，影像也會停；只記一次，串流由上層的逾時處理
                    wsKeepaliveLost = true;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UDPTUN] relay WS closed while streaming over the UDP carrier (socket state %d)",
                                (int)ws->state());
                    break;
                }
                if (rr != RelayWs::ReadResult::Frame) {
                    break;
                }
                // §REVIEW-1215 R048：relay 關掉 flow 時只送 udp_tunnel_closed 文字訊框（WS 仍開著），
                // 不處理的話會繼續把封包送往已失效的 flow；收到本 flow 的通知就收尾。
                const QJsonObject msg = QJsonDocument::fromJson(frame).object();
                if (msg.value(QStringLiteral("type")).toString() == QLatin1String("udp_tunnel_closed") &&
                    msg.value(QStringLiteral("flow_id")).toInt(-1) == (int)flowId) {
                    flowClosed = true;
                    wsKeepaliveLost = true;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UDPTUN] relay closed flow_id=%u while streaming over the UDP carrier",
                                flowId);
                    break;
                }
            }
        }

        fd_set rset;
        FD_ZERO(&rset);
        SOCKET nfds = 0;
        if (useUdpCarrier) {
            FD_SET(tunnelSock, &rset);
            if (tunnelSock > nfds) nfds = tunnelSock;
        }
        for (const auto &ps : proxies) {
            FD_SET(ps.fd, &rset);
            if (ps.fd > nfds) nfds = ps.fd;
        }
        // Short timeout so the WS drain below runs frequently. 2 ms
        // keeps RTP latency low; CPU cost is negligible at streaming
        // bitrates.
        struct timeval tv = {0, 2000};
        int sel = select((int)nfds + 1, &rset, nullptr, nullptr, &tv);
        if (sel < 0) break;

        if (sel > 0) {
            // ----- Outbound: common-c → tunnel -----
            for (auto &ps : proxies) {
                if (!FD_ISSET(ps.fd, &rset)) continue;
                sockaddr_in from = {};
                socklen_t fromLen = sizeof(from);
                int n = recvfrom(ps.fd, (char *)rxbuf, sizeof(rxbuf), 0,
                                 (sockaddr *)&from, &fromLen);
                if (n <= 0) continue;
                uint16_t clientPort = ntohs(from.sin_port);
                if (ps.clientPort == 0) {
                    ps.clientPort = clientPort;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UDPTUN] learned client port %u for server port %u",
                                clientPort, ps.serverPort);
                }
                size_t enc = VpTunnelEndpoint_encode(&flow, clientPort, ps.serverPort,
                                                     rxbuf, (size_t)n, txbuf, sizeof(txbuf));
                if (enc > 0) {
                    send_carrier(txbuf, enc);
                }
                else if (++txOversize == 1 || (txOversize % 500) == 0) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UDPTUN] dropped outbound packet: %d bytes does not fit the tunnel packet (count=%llu)",
                                n, (unsigned long long)txOversize);
                }
            }

            // ----- Inbound (UDP carrier only): tunnel → common-c -----
            if (useUdpCarrier && FD_ISSET(tunnelSock, &rset)) {
                sockaddr_in from = {};
                socklen_t fromLen = sizeof(from);
                int n = recvfrom(tunnelSock, (char *)tunnelRx, sizeof(tunnelRx), 0,
                                 (sockaddr *)&from, &fromLen);
                bool truncated = false;
#ifdef _WIN32
                if (n < 0 && WSAGetLastError() == WSAEMSGSIZE) {
                    truncated = true;
                }
#else
                if (n == (int)sizeof(tunnelRx)) {
                    truncated = true;
                }
#endif
                if (truncated) {
                    if (!tunnelRxTruncLogged) {
                        tunnelRxTruncLogged = true;
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-UDPTUN] UDP carrier datagram exceeds %d bytes, dropped",
                                    (int)sizeof(tunnelRx));
                    }
                    n = -1;
                }
                if (n > 0 &&
                    from.sin_addr.s_addr == relayAddr.sin_addr.s_addr &&
                    from.sin_port == relayAddr.sin_port) {
                    handle_tunnel_packet(tunnelRx, (size_t)n);
                }
            }
        }

        // ----- Inbound (WS carrier): drain any WS binary frames -----
        // QSslSocket's TLS state machine is driven by Qt's event loop.
        // We're in a raw QThread::run() with no event loop, so SSL
        // reads/writes only advance when *something* kicks Qt. Run
        // a zero-timeout processEvents pass every iteration so
        // outbound flushes complete and inbound TCP bytes get decoded
        // into bytesAvailable promptly.
        if (!useUdpCarrier) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 0);
            if (ws->bytesAvailable() == 0) {
                ws->waitForReadyRead(0);
            }
            // §REVIEW-1213 H22：原本 wsReadFrame(ws, 200) 讀到一半逾時就丟掉已讀的部分，之後每個訊框都錯位、整場凍結。
            // 改成 decoder 跨輪保留半個訊框，這一輪只處理已經湊滿的（timeout 0＝不等）
            bool wsClosed = false;
            while (!m_Stop.load()) {
                QByteArray frame;
                const RelayWs::ReadResult rr = RelayWs::readFrame(ws, wsDec, 0, &frame);
                if (rr == RelayWs::ReadResult::Closed) {
                    wsClosed = true;
                    break;
                }
                if (rr != RelayWs::ReadResult::Frame) {
                    break;
                }
                if (frame.isEmpty()) {
                    continue;
                }
                handle_tunnel_packet((const uint8_t *)frame.constData(), (size_t)frame.size());
            }
            if (wsClosed) {
                // 對端關了或位元組已經無法對齊：繼續跑只會讓畫面永久凍結。結束這條隧道
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UDPTUN] WS carrier closed or out of sync (socket state %d, %u bytes buffered) - closing the tunnel",
                            (int)ws->state(), (unsigned)wsDec.buffered());
                break;
            }
        }
    }

    /* ---------- 6. Teardown ---------- */
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-UDPTUN] closing (flow_id=%u proto=%d, inbound drops: replay=%llu invalid=%llu wrong-version=%llu)",
                flowId, flow.proto, (unsigned long long)rxReplayDrops,
                (unsigned long long)rxInvalidDrops, (unsigned long long)rxProtoDrops);

    // Best-effort close_flow on the WS (fire and forget)。stop() 已經把 WS shutdown 時不送：送不出去，而且明文 ws:// 的
    // waitForBytesWritten 在 shutdown 過的 socket 上會一直空轉、不理逾時，解構時的 wait() 就永遠等不到（relay 看到 WS 斷線自己會關 flow）。
    // 其他情況也只 flush 不等，免得 stop() 剛好在這時進來。
    if (!m_Stop.load()) {
        QJsonObject msg;
        msg["type"] = "udp_tunnel_close";
        msg["flow_id"] = (int)flowId;
        ws->write(wsFrame(QJsonDocument(msg).toJson(QJsonDocument::Compact)));
        ws->flush();
    }

    for (auto &ps : proxies) {
        if (ps.fd != INVALID_SOCKET) closesocket(ps.fd);
    }
    tunnelSock = releaseTunnel(tunnelSock);
    releaseWs(ws);
    m_Ready.store(false);
}
