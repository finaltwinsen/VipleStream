/**
 * VipleStream: TCP Tunnel through Relay
 * Tunnels local TCP connections through the relay WebSocket to a remote server.
 *
 * IMPORTANT: moonlight-common-c's RTSP client opens a NEW TCP connection for each
 * request-response exchange (OPTIONS, DESCRIBE, SETUP×3, PLAY). The server closes
 * the TCP connection after sending the response (recv returns 0 = EOF).
 * Therefore this tunnel must accept MULTIPLE sequential TCP connections over the
 * same WebSocket relay channel.
 *
 * Protocol: sends "tcp_tunnel_data" messages with base64-encoded TCP data.
 * Per-request flow:
 *   1. RTSP client connects to our local port
 *   2. Client sends request → we forward as tcp_tunnel_data
 *   3. Sunshine relays back response as tcp_tunnel_data
 *   4. Sunshine sends tcp_tunnel_closed (RTSP server closed TCP)
 *   5. We close local client socket (EOF for RTSP client)
 *   6. Go back to step 1 for the next RTSP request
 */

#include "relaytcptunnel.h"
#include "relaylookup.h"
#include "relaytls.h"
#include "relaytunnelpeers.h"
#include "relaywsio.h"  // §REVIEW-1213 H22
#include <QMutexLocker>

#include <QUrl>
#include <QList>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <SDL_log.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#endif

// Reuse WS frame helpers (client→server must be masked per RFC 6455)
static QByteArray tunWsFrame(const QByteArray &payload) {
    // §REVIEW-1213 M6：改用共用的編碼（長度 ≥ 65536 時原本的 int 右移 32～56 位元是未定義行為／被截斷成 16 位元）
    return RelayWs::clientFrame(payload);
}

// §REVIEW-1215 R047：精確要求 status line 的 101；不驗 Sec-WebSocket-Accept 是同 §REVIEW-1215 R020 的理由
// （現行已部署 relay 的 WS_MAGIC 不是 RFC 6455 的 GUID，照 RFC 驗會連不上）
static bool tunWsHandshakeOk(const QByteArray &resp) {
    const int lineEnd = resp.indexOf("\r\n");
    const QByteArray statusLine = lineEnd >= 0 ? resp.left(lineEnd) : resp;
    const QList<QByteArray> parts = statusLine.split(' ');
    return parts.size() >= 2 &&
           (parts.at(0) == "HTTP/1.1" || parts.at(0) == "HTTP/1.0") &&
           parts.at(1) == "101";
}

// §REVIEW-1213 H22／M6：WS 訊框改由 relaywsio.h 的 RelayWs::readFrame 讀。原本 tunWsRead 用 50／100 ms 的逾時讀訊框，
// 讀到一半就把已讀的部分丟掉、之後整條隧道錯位（RTSP 交握卡住）；len＝127 也沒檢查短讀

RelayTcpTunnel::RelayTcpTunnel(const QString &relayUrl, const QString &relayPsk,
                                 const QString &serverUuid, uint16_t targetPort,
                                 const QString &tunnelUuid)
    : m_RelayUrl(relayUrl), m_RelayPsk(relayPsk),
      m_ServerUuid(serverUuid), m_TargetPort(targetPort),
      m_TunnelUuid(tunnelUuid) {}

RelayTcpTunnel::~RelayTcpTunnel() {
    stop();
    // §REVIEW-1213 M18：原本 wait(10000) 逾時後照樣解構還在跑的 QThread＝qFatal（行程直接結束）。
    // stop() 現在會 shutdown relay socket，阻塞中的 waitFor* 立刻返回，一般在幾百毫秒內結束；
    // 真的等不到就繼續等（卡住比整個行程被 qFatal 掉好，而且 log 留得下來）
    if (!wait(10000)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TUNNEL] worker did not stop within 10 s - still waiting");
        wait();
    }
}

uint16_t RelayTcpTunnel::startAndGetPort() {
    QThread::start();
    // §REVIEW-1215 R047：不修——維持「port 一 listen 好就回傳」。改成等 relay 握手完成的話，握手超過這裡的 3 秒
    //（worker 自己的逾時是 10 秒）就回 0，呼叫端會組出 127.0.0.1:0；原本先連上本機 port 等 worker accept 是連得上的。
    // Wait for the port to be assigned by the thread
    for (int i = 0; i < 300 && m_LocalPort == 0 && !m_Stop; i++) {
        QThread::msleep(10);
    }
    return m_LocalPort;
}

void RelayTcpTunnel::stop() {
    m_Stop = true;
    // §REVIEW-1213 M18：只設旗標打斷不了 waitForEncrypted／waitForReadyRead／waitForBytesWritten（最長 10 秒）。
    // 照 RelayUdpTunnel 的做法 shutdown relay socket，阻塞呼叫才會馬上返回
    QMutexLocker lk(&m_SockMutex);
    if (m_RelayFd != -1) {
#ifdef _WIN32
        ::shutdown((SOCKET)m_RelayFd, SD_BOTH);
#else
        ::shutdown((int)m_RelayFd, SHUT_RDWR);
#endif
    }
}

void RelayTcpTunnel::publishRelaySocket(qintptr fd) {
    QMutexLocker lk(&m_SockMutex);
    m_RelayFd = fd;
    if (fd != -1 && m_Stop.load()) {
#ifdef _WIN32
        ::shutdown((SOCKET)fd, SD_BOTH);
#else
        ::shutdown((int)fd, SHUT_RDWR);
#endif
    }
}

void RelayTcpTunnel::run() {
    // Create TCP server INSIDE the thread (Qt objects must be used in their own thread)
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost, 0)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TUNNEL] cannot listen on localhost");
        return;
    }
    m_LocalPort.store(server.serverPort(), std::memory_order_release);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-TUNNEL] Listening on localhost:%d -> server %s port %d",
                m_LocalPort.load(), qPrintable(m_ServerUuid.left(8)), m_TargetPort);

    // --- Connect to relay via WebSocket (persistent for entire tunnel lifetime) ---
    QUrl url(m_RelayUrl);
    bool useTls = (url.scheme() == "wss");
    QString host = url.host();
    int port = url.port(useTls ? 443 : 9999);
    if (host.isEmpty()) {
        QString raw = m_RelayUrl;
        if (raw.startsWith("wss://")) { raw = raw.mid(6); useTls = true; }
        else if (raw.startsWith("ws://")) { raw = raw.mid(5); }
        int ci = raw.lastIndexOf(':');
        if (ci > 0) { host = raw.left(ci); port = raw.mid(ci + 1).toInt(); }
        else host = raw;
    }

    // §REVIEW-1213 M7：明文 ws:// 只給本機、私有網段與 Tailscale 位址（RTSP 交握帶著 launch 之後的場次資訊）
    if (!useTls && !RelayWs::plainWsAllowed(host.toStdString())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-TUNNEL] refusing plain ws:// to a public address; use wss://");
        return;
    }

    QAbstractSocket *relaySock;
    if (useTls) {
        QSslSocket *ssl = new QSslSocket();
        RelayTls::install(ssl, host, port);  // §RELAY-TLS：系統信任＋主機名稱；自簽釘選指紋
        ssl->connectToHostEncrypted(host, port);
        publishRelaySocket(ssl->socketDescriptor());  // §REVIEW-1213 M18
        if (!ssl->waitForEncrypted(10000)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TUNNEL] TLS connect failed: %s",
                        qPrintable(ssl->errorString()));
            publishRelaySocket(-1);
            delete ssl;
            return;
        }
        relaySock = ssl;
    } else {
        QTcpSocket *tcp = new QTcpSocket();
        tcp->connectToHost(host, port);
        publishRelaySocket(tcp->socketDescriptor());
        if (!tcp->waitForConnected(10000)) {
            publishRelaySocket(-1);
            delete tcp;
            return;
        }
        relaySock = tcp;
    }
    // §REVIEW-1213 M18：連上之後 fd 才穩定；stop() 若在這之前跑過，這裡會補 shutdown
    publishRelaySocket(relaySock->socketDescriptor());
    // §REVIEW-1213：之後所有提前 return 都要先撤掉公布的 fd 再 delete（stop() 不能 shutdown 已經被重用的 fd）
    auto releaseRelay = [this](QAbstractSocket *sock) {
        publishRelaySocket(-1);
        delete sock;
    };

    // WS handshake
    QByteArray wsKey = QByteArray(16, 0);
    QRandomGenerator::global()->fillRange((quint32 *)wsKey.data(), 4);
    QString httpReq = QString("GET / HTTP/1.1\r\nHost: %1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %2\r\nSec-WebSocket-Version: 13\r\n\r\n")
        .arg(host).arg(QString(wsKey.toBase64()));
    relaySock->write(httpReq.toUtf8());
    relaySock->waitForBytesWritten(5000);

    QByteArray hsResp;
    // §REVIEW-1213 M18：對端慢慢送、始終沒有結尾時也要看 m_Stop
    while (hsResp.size() < 8192 && !m_Stop) {
        if (relaySock->bytesAvailable() == 0 && !relaySock->waitForReadyRead(5000)) break;
        QByteArray chunk = relaySock->peek(relaySock->bytesAvailable());
        int endIdx = chunk.indexOf("\r\n\r\n");
        if (endIdx >= 0) { hsResp.append(relaySock->read(endIdx + 4)); break; }
        else hsResp.append(relaySock->readAll());
    }
    if (!tunWsHandshakeOk(hsResp)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TUNNEL] WS handshake failed");
        releaseRelay(relaySock); return;
    }

    // §REVIEW-1213 H22：整條 WS 連線共用一個 decoder，逾時時半個訊框留著下次接著湊
    RelayWs::FrameDecoder wsDec;
    bool relayClosed = false;

    // Register with relay。開場前已宣告的 peer UUID 整場沿用（重連訊息也用同一個）；
    // 沒給時才退回舊的連線時隨機產生。
    QString tunnelUuid = m_TunnelUuid;
    if (tunnelUuid.isEmpty()) {
        tunnelUuid = "tunnel-" + m_ServerUuid.left(8) + "-" +
                     QString::number(QRandomGenerator::global()->generate(), 16).left(6);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RELAY-BIND] tcp tunnel peer=%s (%s)",
                qPrintable(QString::fromStdString(RelayTunnelPeers::logId(tunnelUuid.toStdString()))),
                m_TunnelUuid.isEmpty() ? "not declared" : "declared");
    QString pskHash;
    if (!m_RelayPsk.isEmpty()) {
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256);
        mac.setKey(m_RelayPsk.toUtf8());
        mac.addData(tunnelUuid.toUtf8());
        pskHash = mac.result().toHex().left(16);
    }
    QJsonObject regMsg;
    regMsg["type"] = "register";
    regMsg["uuid"] = tunnelUuid;
    regMsg["role"] = "client";
    regMsg["psk_hash"] = pskHash;
    relaySock->write(tunWsFrame(QJsonDocument(regMsg).toJson(QJsonDocument::Compact)));
    relaySock->waitForBytesWritten(5000);
    {
        QByteArray regResp;
        const RelayWs::ReadResult rr = RelayWs::readFrame(relaySock, wsDec, 5000, &regResp);
        // §REVIEW-1215 R047：原本讀完 register 回應就丟棄，認證失敗也照樣繼續；改要求在時間內收到 JSON type=registered
        const QJsonObject regObj = QJsonDocument::fromJson(regResp).object();
        if (rr != RelayWs::ReadResult::Frame
            || regObj.value(QStringLiteral("type")).toString() != QLatin1String("registered")) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-TUNNEL] relay register failed");
            releaseRelay(relaySock);
            return;
        }
    }

    // Request TCP tunnel to server (once, for the whole session)
    QJsonObject tunnelReq;
    tunnelReq["type"] = "tcp_tunnel_open";
    tunnelReq["target_uuid"] = m_ServerUuid;
    tunnelReq["target_port"] = m_TargetPort;
    tunnelReq["tunnel_id"] = tunnelUuid;
    relaySock->write(tunWsFrame(QJsonDocument(tunnelReq).toJson(QJsonDocument::Compact)));
    relaySock->waitForBytesWritten(5000);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-TUNNEL] TCP tunnel registered (uuid=%s), accepting connections",
                RelayTunnelPeers::logId(tunnelUuid.toStdString()).c_str());

    // ===================================================================
    // Main loop: accept multiple sequential RTSP connections
    // Each RTSP request is a new TCP connection (connect → send → recv → close)
    // ===================================================================
    int connectionCount = 0;
    while (!m_Stop && !relayClosed) {
        // Wait for an incoming connection (short timeout so we can check m_Stop)
        if (!server.waitForNewConnection(1000)) {
            // Drain any WS messages while waiting (keep-alive, endpoint updates, etc.)
            QByteArray wsData;
            const RelayWs::ReadResult rr = RelayWs::readFrame(relaySock, wsDec, 50, &wsData);
            if (rr == RelayWs::ReadResult::Closed) {
                relayClosed = true;
                continue;
            }
            if (rr == RelayWs::ReadResult::Frame && !wsData.isEmpty()) {
                QJsonDocument doc = QJsonDocument::fromJson(wsData);
                QString msgType = doc.object()["type"].toString();
                if (msgType == "ping") {
                    // Respond to keep-alive
                    QJsonObject pong;
                    pong["type"] = "pong";
                    relaySock->write(tunWsFrame(QJsonDocument(pong).toJson(QJsonDocument::Compact)));
                    relaySock->waitForBytesWritten(1000);
                }
            }
            continue;
        }

        connectionCount++;
        QTcpSocket *localClient = server.nextPendingConnection();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-TUNNEL] Connection #%d from RTSP client", connectionCount);

        // Signal Sunshine to open a new TCP connection to RTSP server
        // (for connections after the first one)
        if (connectionCount > 1) {
            QJsonObject reopenReq;
            reopenReq["type"] = "tcp_tunnel_reconnect";
            reopenReq["target_uuid"] = m_ServerUuid;
            reopenReq["target_port"] = m_TargetPort;
            reopenReq["tunnel_id"] = tunnelUuid;
            relaySock->write(tunWsFrame(QJsonDocument(reopenReq).toJson(QJsonDocument::Compact)));
            relaySock->waitForBytesWritten(5000);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-TUNNEL] Sent reconnect request for connection #%d", connectionCount);
        }

        // Relay data for this connection until it closes
        // Use native socket descriptor for reliable I/O in non-event-loop thread
        qintptr localFd = localClient->socketDescriptor();
        bool tunnelClosed = false;
        while (!m_Stop && !tunnelClosed && !relayClosed && localFd != -1 &&
               localClient->state() == QAbstractSocket::ConnectedState) {
            bool activity = false;

            // Local → Relay: poll local socket for incoming data (50ms)
            {
#ifdef _WIN32
                fd_set readSet;
                FD_ZERO(&readSet);
                FD_SET((SOCKET)localFd, &readSet);
                struct timeval tv = {0, 50000}; // 50ms
                int sel = ::select(0, &readSet, nullptr, nullptr, &tv);
#else
                struct pollfd pfd = { (int)localFd, POLLIN, 0 };
                int sel = ::poll(&pfd, 1, 50);
#endif
                if (sel > 0) {
                    char buf[65536];
#ifdef _WIN32
                    int n = ::recv((SOCKET)localFd, buf, sizeof(buf), 0);
#else
                    int n = ::recv((int)localFd, buf, sizeof(buf), 0);
#endif
                    if (n > 0) {
                        QJsonObject dataMsg;
                        dataMsg["type"] = "tcp_tunnel_data";
                        dataMsg["tunnel_id"] = tunnelUuid;
                        dataMsg["target_uuid"] = m_ServerUuid;
                        dataMsg["data"] = QString(QByteArray(buf, n).toBase64());
                        QByteArray frame = tunWsFrame(QJsonDocument(dataMsg).toJson(QJsonDocument::Compact));
                        relaySock->write(frame);
                        relaySock->waitForBytesWritten(5000);
                        activity = true;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-TUNNEL] #%d Local→Relay: %d bytes", connectionCount, n);
                    } else if (n == 0) {
                        // Client disconnected
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-TUNNEL] #%d Local client disconnected", connectionCount);
                        break;
                    }
                }
            }

            // Relay → Local: read WS frames, write to local client
            {
                QByteArray wsData;
                const RelayWs::ReadResult rr = RelayWs::readFrame(relaySock, wsDec, 100, &wsData);
                if (rr == RelayWs::ReadResult::Closed) {
                    relayClosed = true;
                }
                else if (rr == RelayWs::ReadResult::Frame && !wsData.isEmpty()) {
                    QJsonDocument doc = QJsonDocument::fromJson(wsData);
                    QJsonObject obj = doc.object();
                    QString msgType = obj["type"].toString();
                    if (msgType == "tcp_tunnel_data") {
                        QByteArray decoded = QByteArray::fromBase64(obj["data"].toString().toUtf8());
                        // VipleStream: let the caller rewrite bytes
                        // on their way back to the local RTSP client
                        // (used to patch RTSP Transport server_port
                        // entries when the UDP tunnel is on ephemeral
                        // loopback ports).
                        if (m_Rewriter) {
                            QByteArray rewritten = m_Rewriter(decoded);
                            if (rewritten.size() != decoded.size()) {
                                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                            "[VIPLE-TUNNEL] rewriter changed size %d -> %d",
                                            decoded.size(), rewritten.size());
                            }
                            decoded = std::move(rewritten);
                        }
                        // §REVIEW-1215 R047：不修——維持直接 ::send。這條連線的讀取是對同一個 fd 直接 ::recv，
                        // 改用 QTcpSocket::write＋waitForBytesWritten 可能把還沒讀的資料收進 Qt 的緩衝、::recv 就讀不到；沒有實測不換。
                        // Write directly to socket fd for reliability
#ifdef _WIN32
                        ::send((SOCKET)localFd, decoded.constData(), decoded.size(), 0);
#else
                        ::send((int)localFd, decoded.constData(), decoded.size(), 0);
#endif
                        activity = true;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-TUNNEL] #%d Relay→Local: %d bytes", connectionCount, decoded.size());
                    } else if (msgType == "tcp_tunnel_closed") {
                        // Server-side RTSP closed TCP — this is NORMAL for per-request connections
                        // Close local socket so RTSP client sees EOF (recv returns 0)
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-TUNNEL] #%d Server closed TCP (normal per-request close)",
                                    connectionCount);
                        localClient->disconnectFromHost();
                        tunnelClosed = true;
                    } else if (msgType == "ping") {
                        QJsonObject pong;
                        pong["type"] = "pong";
                        relaySock->write(tunWsFrame(QJsonDocument(pong).toJson(QJsonDocument::Compact)));
                        relaySock->waitForBytesWritten(1000);
                    } else {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-TUNNEL] #%d Got msg: %s (ignored)", connectionCount,
                                    qPrintable(msgType));
                    }
                }
            }

            if (!activity && !tunnelClosed) {
                QThread::msleep(5);
            }
        }

        // Wait for local client to fully close
        if (localClient->state() != QAbstractSocket::UnconnectedState) {
            localClient->waitForDisconnected(2000);
        }
        delete localClient;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-TUNNEL] Connection #%d completed", connectionCount);
    }

    if (relayClosed) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-TUNNEL] relay WS closed or out of sync (%u bytes buffered)", (unsigned)wsDec.buffered());
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-TUNNEL] Tunnel closed after %d connections", connectionCount);
    releaseRelay(relaySock);
}
