/**
 * VipleStream: Relay Lookup — synchronous WebSocket client for querying
 * the signaling relay server for a server's STUN endpoint.
 */

#include "relaylookup.h"
#include "relaytls.h"
#include "relaywsio.h"  // §REVIEW-1213 H22／M7

#include <QTcpSocket>
#include <QSslSocket>
#include <QList>
#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <SDL_log.h>

#include "identitymanager.h"
#include "nvhttp.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

// Minimal WebSocket frame helpers
static QByteArray wsFrame(const QByteArray &payload) {
    // §REVIEW-1213 M6：改用共用的編碼（長度 ≥ 65536 時原本的 int 右移 32～56 位元是未定義行為／被截斷成 16 位元）
    return RelayWs::clientFrame(payload);
}

// §REVIEW-1213 H22／M6：改用共用的 decoder（跨呼叫保留半個訊框、len＝127 檢查短讀；原本不支援 64 位元長度、
// 超過 64 KiB 的回應一律當成讀不到）。每條連線一個 decoder
static QByteArray wsRead(QAbstractSocket *sock, RelayWs::FrameDecoder &dec, int timeoutMs) {
    QByteArray data;
    if (RelayWs::readFrame(sock, dec, timeoutMs, &data) != RelayWs::ReadResult::Frame) {
        return QByteArray();
    }
    return data;
}

// §REVIEW-1213 M7：明文 ws:// 只給本機、私有網段與 Tailscale 位址（見 relaywsframe.h 的 plainWsAllowed）
static bool relayTransportAllowed(bool useTls, const QString &host, const char *tag) {
    if (useTls || RelayWs::plainWsAllowed(host.toStdString())) {
        return true;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[%s] refusing plain ws:// to a public address - the launch key would cross the network in clear text; use wss://",
                tag);
    return false;
}

// §REVIEW-1215 R047：原本只用子字串 "101" 比對，任何含 101 的錯誤頁都會被當成升級成功；改解析 status line 精確要求 101。
// 不驗 Sec-WebSocket-Accept：現行已部署 relay（tools/viplestream-relay/relay_server.py 的 WS_MAGIC）不是 RFC 6455 的 GUID，
// 照 RFC 驗會讓 client 連不上（同 Sunshine relay.cpp §REVIEW-1215 R020 的不修決定）
static bool wsHandshakeOk(const QByteArray &resp) {
    const int lineEnd = resp.indexOf("\r\n");
    const QByteArray statusLine = lineEnd >= 0 ? resp.left(lineEnd) : resp;
    const QList<QByteArray> parts = statusLine.split(' ');
    return parts.size() >= 2 &&
           (parts.at(0) == "HTTP/1.1" || parts.at(0) == "HTTP/1.0") &&
           parts.at(1) == "101";
}

// §REVIEW-1215 R047：register 回應改解析 JSON 的 type，不再用子字串 "registered"（含 not registered 的錯誤也會中）
static bool registerResponseOk(const QByteArray &resp) {
    const QJsonDocument doc = QJsonDocument::fromJson(resp);
    return doc.isObject() &&
           doc.object().value(QStringLiteral("type")).toString() == QLatin1String("registered");
}

RelayLookup::Result RelayLookup::lookup(const QString &relayUrl, const QString &relayPsk,
                                         const QString &serverUuid, int timeoutMs) {
    Result result;

    if (relayUrl.isEmpty() || serverUuid.isEmpty()) return result;

    // Parse URL
    QUrl url(relayUrl);
    bool useTls = (url.scheme() == "wss");
    QString host = url.host();
    int port = url.port(useTls ? 443 : 9999);

    if (host.isEmpty()) {
        // Fallback: parse manually for formats like "wss://host:port" without scheme parsing
        QString raw = relayUrl;
        if (raw.startsWith("wss://")) { raw = raw.mid(6); useTls = true; }
        else if (raw.startsWith("ws://")) { raw = raw.mid(5); useTls = false; }

        int colonIdx = raw.lastIndexOf(':');
        if (colonIdx > 0) {
            host = raw.left(colonIdx);
            port = raw.mid(colonIdx + 1).toInt();
        } else {
            host = raw;
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RELAY] Looking up server %s via %s://%s:%d",
                qPrintable(serverUuid.left(8) + ".."),
                useTls ? "wss" : "ws", qPrintable(host), port);

    // §REVIEW-1213 M7
    if (!relayTransportAllowed(useTls, host, "VIPLE-RELAY")) {
        return result;
    }
    RelayWs::FrameDecoder wsDec;  // §REVIEW-1213 H22

    // Connect
    QAbstractSocket *sock;
    if (useTls) {
        QSslSocket *sslSock = new QSslSocket();
        RelayTls::install(sslSock, host, port);  // §RELAY-TLS：系統信任＋主機名稱；自簽釘選指紋
        sslSock->connectToHostEncrypted(host, port);
        if (!sslSock->waitForEncrypted(timeoutMs)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RELAY] TLS connect failed: %s", qPrintable(sslSock->errorString()));
            delete sslSock;
            return result;
        }
        sock = sslSock;
    } else {
        QTcpSocket *tcpSock = new QTcpSocket();
        tcpSock->connectToHost(host, port);
        if (!tcpSock->waitForConnected(timeoutMs)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RELAY] TCP connect failed: %s", qPrintable(tcpSock->errorString()));
            delete tcpSock;
            return result;
        }
        sock = tcpSock;
    }

    // WebSocket handshake
    QByteArray wsKey = QByteArray(16, 0);
    QRandomGenerator::global()->fillRange((quint32 *)wsKey.data(), 4);
    QString keyB64 = wsKey.toBase64();

    QString httpReq = QString(
        "GET / HTTP/1.1\r\n"
        "Host: %1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %2\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n"
    ).arg(host).arg(keyB64);

    sock->write(httpReq.toUtf8());
    sock->waitForBytesWritten(timeoutMs);

    if (!sock->waitForReadyRead(timeoutMs)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] WS handshake timeout");
        delete sock;
        return result;
    }

    // Read HTTP handshake response — accumulate until \r\n\r\n, don't over-read
    QByteArray handshakeResp;
    while (handshakeResp.size() < 8192) {
        if (sock->bytesAvailable() == 0) {
            if (!sock->waitForReadyRead(qMin(timeoutMs, 5000))) break;
        }
        // Read available data in chunks, but stop at \r\n\r\n boundary
        QByteArray chunk = sock->peek(sock->bytesAvailable());
        int endIdx = chunk.indexOf("\r\n\r\n");
        if (endIdx >= 0) {
            // Found end of headers — read exactly up to and including \r\n\r\n
            handshakeResp.append(sock->read(endIdx + 4));
            break;
        } else {
            // Haven't found end yet, consume all available
            handshakeResp.append(sock->readAll());
        }
    }
    if (!wsHandshakeOk(handshakeResp)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] WS handshake failed (%d bytes): %s",
                    handshakeResp.size(), handshakeResp.left(120).constData());
        delete sock;
        return result;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] WS handshake OK (%d bytes)", handshakeResp.size());

    // Register UUID — unique per connection to avoid collision
    QString clientUuid = "client-" + serverUuid.left(8) + "-" +
                         QString::number(QRandomGenerator::global()->generate(), 16).left(6);

    // Compute PSK hash using the SAME uuid that goes in the register message
    QString pskHash;
    if (!relayPsk.isEmpty()) {
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256);
        mac.setKey(relayPsk.toUtf8());
        mac.addData(clientUuid.toUtf8());
        pskHash = mac.result().toHex().left(16);
    }

    // Register as client
    QJsonObject regMsg;
    regMsg["type"] = "register";
    regMsg["uuid"] = clientUuid;
    regMsg["role"] = "client";
    regMsg["psk_hash"] = pskHash;
    sock->write(wsFrame(QJsonDocument(regMsg).toJson(QJsonDocument::Compact)));
    sock->waitForBytesWritten(timeoutMs);

    // Read register response
    QByteArray regResp = wsRead(sock, wsDec, timeoutMs);
    const bool regOk = registerResponseOk(regResp);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] Register response (%d bytes): %s",
                regResp.size(), regOk ? "registered" : "not registered");
    if (!regOk) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] Registration failed (empty=%d)",
                    regResp.isEmpty());
        delete sock;
        return result;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] Registered OK, sending lookup");

    // Lookup server
    QJsonObject lookupMsg;
    lookupMsg["type"] = "lookup";
    lookupMsg["target_uuid"] = serverUuid;
    sock->write(wsFrame(QJsonDocument(lookupMsg).toJson(QJsonDocument::Compact)));
    sock->waitForBytesWritten(timeoutMs);

    // Read lookup response (skip non-lookup messages that may arrive in between)
    QJsonObject obj;
    for (int attempt = 0; attempt < 5; attempt++) {
        QByteArray lookupResp = wsRead(sock, wsDec, timeoutMs);
        if (lookupResp.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY] Lookup timeout");
            delete sock;
            return result;
        }

        QJsonDocument doc = QJsonDocument::fromJson(lookupResp);
        obj = doc.object();
        QString msgType = obj["type"].toString();

        if (msgType == "lookup_result") {
            break; // Got what we want
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY] Skipping non-lookup message: %s", qPrintable(msgType));
    }
    delete sock;

    if (obj["type"].toString() == "lookup_result" && !obj.contains("error")) {
        // Server is online (connected to relay). May or may not have a STUN endpoint.
        result.success = true;
        result.stunIp = obj["stun_ip"].toString();
        // §REVIEW-1111：超出範圍的值原本被截成別的埠（-1 → 65535）；不合法就當成沒給
        const int stunPort = obj["stun_port"].toInt();
        result.stunPort = (stunPort >= 1 && stunPort <= 65535) ? (uint16_t)stunPort : 0;
        result.natType = obj["nat_type"].toString();

        if (!result.stunIp.isEmpty()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RELAY] Found server: %s:%d (NAT: %s)",
                        qPrintable(result.stunIp), result.stunPort, qPrintable(result.natType));
        } else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RELAY] Server online (no STUN endpoint, relay-only mode)");
        }
    } else {
        QString error = obj["error"].toString();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY] Server not found: %s", qPrintable(error));
    }

    return result;
}

// §RELAY-AUTH：經 relay 的請求要附上自己配對私鑰的簽章（server 端說明見 Sunshine/src/relay_auth.h）。
// 回傳要加在路徑後面的三個參數（不含開頭的 '?' 或 '&'）；讀不到配對憑證或私鑰時回空字串。
static QString relayAuthSuffix(const QString &serverUuid, const QString &nonce, const QString &target)
{
    const QByteArray certPem = IdentityManager::get()->getCertificate();
    const QByteArray keyPem = IdentityManager::get()->getPrivateKey();
    if (certPem.isEmpty() || keyPem.isEmpty()) {
        return QString();
    }

    QByteArray certFingerprint;
    {
        BIO *bio = BIO_new_mem_buf(certPem.data(), (int)certPem.size());
        X509 *cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
        if (bio) {
            BIO_free_all(bio);
        }
        if (!cert) {
            return QString();
        }
        unsigned char *der = nullptr;
        const int derLen = i2d_X509(cert, &der);
        X509_free(cert);
        if (derLen <= 0 || !der) {
            return QString();
        }
        certFingerprint = QCryptographicHash::hash(QByteArray(reinterpret_cast<const char *>(der), derLen),
                                                   QCryptographicHash::Sha256).toHex();
        OPENSSL_free(der);
    }

    const QByteArray message = "VIPLE-RELAY-AUTH-1\n" + serverUuid.toUtf8() + "\n" + nonce.toUtf8() + "\n" + target.toUtf8();
    QByteArray signature;
    {
        BIO *bio = BIO_new_mem_buf(keyPem.data(), (int)keyPem.size());
        EVP_PKEY *key = bio ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr) : nullptr;
        if (bio) {
            BIO_free_all(bio);
        }
        if (!key) {
            return QString();
        }
        EVP_MD_CTX *ctx = EVP_MD_CTX_create();
        size_t sigLen = 0;
        bool ok = ctx &&
                  EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
                  EVP_DigestSignUpdate(ctx, message.constData(), (size_t)message.size()) == 1 &&
                  EVP_DigestSignFinal(ctx, nullptr, &sigLen) == 1 && sigLen > 0;
        if (ok) {
            signature.resize((int)sigLen);
            ok = EVP_DigestSignFinal(ctx, reinterpret_cast<unsigned char *>(signature.data()), &sigLen) == 1;
            signature.resize((int)sigLen);
        }
        if (ctx) {
            EVP_MD_CTX_destroy(ctx);
        }
        EVP_PKEY_free(key);
        if (!ok) {
            return QString();
        }
    }

    return QStringLiteral("viplerelay_nonce=") + nonce +
           QStringLiteral("&viplerelay_cert=") + QString::fromLatin1(certFingerprint) +
           QStringLiteral("&viplerelay_sig=") + QString::fromLatin1(signature.toHex());
}

QString RelayLookup::httpProxy(const QString &relayUrl, const QString &relayPsk,
                                const QString &serverUuid, const QString &path,
                                int timeoutMs, bool *relayTlsVerified) {
    if (relayTlsVerified) *relayTlsVerified = false;
    if (relayUrl.isEmpty() || serverUuid.isEmpty()) return QString();

    // Reuse the same connection setup as lookup()
    QUrl url(relayUrl);
    bool useTls = (url.scheme() == "wss");
    QString host = url.host();
    int port = url.port(useTls ? 443 : 9999);

    if (host.isEmpty()) {
        QString raw = relayUrl;
        if (raw.startsWith("wss://")) { raw = raw.mid(6); useTls = true; }
        else if (raw.startsWith("ws://")) { raw = raw.mid(5); useTls = false; }
        int colonIdx = raw.lastIndexOf(':');
        if (colonIdx > 0) { host = raw.left(colonIdx); port = raw.mid(colonIdx + 1).toInt(); }
        else host = raw;
    }

    // §REVIEW-1213 M7
    if (!relayTransportAllowed(useTls, host, "VIPLE-RELAY")) {
        return QString();
    }
    RelayWs::FrameDecoder wsDec;  // §REVIEW-1213 H22

    // Connect
    QAbstractSocket *sock;
    if (useTls) {
        QSslSocket *sslSock = new QSslSocket();
        RelayTls::install(sslSock, host, port);  // §RELAY-TLS
        sslSock->connectToHostEncrypted(host, port);
        if (!sslSock->waitForEncrypted(timeoutMs)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PROXY] TLS connect failed: %s", qPrintable(sslSock->errorString()));
            delete sslSock;
            return QString();
        }
        sock = sslSock;
    } else {
        QTcpSocket *tcpSock = new QTcpSocket();
        tcpSock->connectToHost(host, port);
        if (!tcpSock->waitForConnected(timeoutMs)) { delete tcpSock; return QString(); }
        sock = tcpSock;
    }

    // WS handshake (byte-by-byte to avoid consuming frames)
    QByteArray wsKey = QByteArray(16, 0);
    QRandomGenerator::global()->fillRange((quint32 *)wsKey.data(), 4);
    QString httpReq = QString("GET / HTTP/1.1\r\nHost: %1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %2\r\nSec-WebSocket-Version: 13\r\n\r\n")
        .arg(host).arg(QString(wsKey.toBase64()));
    sock->write(httpReq.toUtf8());
    sock->waitForBytesWritten(timeoutMs);

    QByteArray hsResp;
    while (hsResp.size() < 8192) {
        if (sock->bytesAvailable() == 0 && !sock->waitForReadyRead(qMin(timeoutMs, 5000))) break;
        QByteArray chunk = sock->peek(sock->bytesAvailable());
        int endIdx = chunk.indexOf("\r\n\r\n");
        if (endIdx >= 0) { hsResp.append(sock->read(endIdx + 4)); break; }
        else hsResp.append(sock->readAll());
    }
    if (!wsHandshakeOk(hsResp)) { delete sock; return QString(); }

    // Register with UNIQUE UUID (avoid collision with concurrent connections)
    QString clientUuid = "proxy-" + serverUuid.left(8) + "-" +
                         QString::number(QRandomGenerator::global()->generate(), 16).left(6);
    QString pskHash;
    if (!relayPsk.isEmpty()) {
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256);
        mac.setKey(relayPsk.toUtf8());
        mac.addData(clientUuid.toUtf8());
        pskHash = mac.result().toHex().left(16);
    }

    QJsonObject regMsg;
    regMsg["type"] = "register";
    regMsg["uuid"] = clientUuid;
    regMsg["role"] = "client";
    regMsg["psk_hash"] = pskHash;
    sock->write(wsFrame(QJsonDocument(regMsg).toJson(QJsonDocument::Compact)));
    sock->waitForBytesWritten(timeoutMs);

    QByteArray regResp = wsRead(sock, wsDec, timeoutMs);
    // §REVIEW-1215 R047：register 回應要看 JSON type，不可只比對子字串
    if (!registerResponseOk(regResp)) { delete sock; return QString(); }

    // §RELAY-AUTH：同一條 relay 連線上依序送請求，等回應時比對 request_id
    auto sendProxy = [&](const QString &reqPath, int waitMs, int &status) -> QString {
        status = 0;
        QString reqId = QString::number(QRandomGenerator::global()->generate());
        QJsonObject proxyMsg;
        proxyMsg["type"] = "http_proxy";
        proxyMsg["target_uuid"] = serverUuid;
        proxyMsg["request_id"] = reqId;
        proxyMsg["method"] = "GET";
        proxyMsg["path"] = reqPath;
        sock->write(wsFrame(QJsonDocument(proxyMsg).toJson(QJsonDocument::Compact)));
        sock->waitForBytesWritten(waitMs);

        // 查詢字串可能帶 rikey 與簽章，log 只記端點
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PROXY] Sent: %s -> %s",
                    qPrintable(serverUuid.left(8)), qPrintable(reqPath.section('?', 0, 0)));

        for (int attempt = 0; attempt < 10; attempt++) {
            QByteArray proxyResp = wsRead(sock, wsDec, waitMs);
            if (proxyResp.isEmpty()) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PROXY] Timeout waiting for response");
                return QString();
            }
            QJsonObject respObj = QJsonDocument::fromJson(proxyResp).object();
            if (respObj["type"].toString() != "http_proxy_response") {
                continue;
            }
            // 舊版 relay 不一定把 request_id 帶回來：有帶才比對
            if (respObj.contains("request_id") && respObj["request_id"].toString() != reqId) {
                continue;
            }
            status = respObj["status"].toInt();
            QString body = respObj["body"].toString();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PROXY] Response: %d (%d bytes)",
                        status, (int)body.size());
            return body;
        }
        return QString();
    };

    // §RELAY-AUTH：先拿 server 發的一次性 nonce（未簽章的 /serverinfo 精簡版裡的 VipleRelayNonce），
    // 再用自己的配對私鑰對要送的請求簽章。舊版 server 不發 nonce：照舊送不簽章的請求。
    int status = 0;
    const int infoWaitMs = qMin(timeoutMs, 10000);
    QString info = sendProxy(QStringLiteral("/serverinfo?uniqueid=0123456789ABCDEF"), infoWaitMs, status);
    if (info.isEmpty() || status != 200) {
        delete sock;
        return QString();
    }
    QString nonce = NvHTTP::getXmlString(info, "VipleRelayNonce");
    if (!nonce.isEmpty() && (nonce.size() != 64 || !QRegularExpression(QStringLiteral("^[0-9a-f]+$")).match(nonce).hasMatch())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY-AUTH] host sent a malformed relay nonce");
        delete sock;
        return QString();
    }
    QString finalPath = path;
    if (nonce.isEmpty()) {
        // §REVIEW-1215 R047：已核對新 server（Sunshine nvhttp.cpp）：/applist、/launch、/resume、/cancel 與完整 /serverinfo
        // 都要求已配對簽章，未簽章只回精簡版；剝掉 nonce 無法降級取得權限，只有舊 host 才走這條
        if (path.startsWith("/serverinfo")) {
            if (relayTlsVerified) *relayTlsVerified = useTls;
            delete sock;
            return info;  // 舊版 server：這份就是完整版
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-AUTH] host did not offer a relay nonce (older host); sending the request unsigned");
    } else {
        QString suffix = relayAuthSuffix(serverUuid, nonce, path);
        if (suffix.isEmpty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY-AUTH] unable to sign the relay request");
            delete sock;
            return QString();
        }
        finalPath = path + (path.contains('?') ? "&" : "?") + suffix;
    }

    QString body = sendProxy(finalPath, timeoutMs, status);
    delete sock;
    if (status == 401) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY-AUTH] host rejected the relay request signature");
    }
    if (status == 200) {
        if (relayTlsVerified) *relayTlsVerified = useTls;  // §T59：wss 走 RelayTls 驗過（系統信任或釘選）
        return body;
    }
    return QString();
}

// §REVIEW-1213 RELAY-QUIT：只能經 relay 連到 host 時的「結束 app」。命令列 quit 原本走 NvHTTP::quitApp()（直連 HTTPS），
// 位址連不到，/cancel 一失敗就回報 quitAppFailed；命令列的 quit 畫面這時開錯誤對話框等人按掉，行程不會自己結束
// （12-13 實測：只能經 relay 時 400 秒內沒有結束，host 上的 app 也沒關）。串流結束時的 /cancel（session.cpp）
// 早就改走 relay，這裡用同一條路。
RelayLookup::QuitResult RelayLookup::quitApp(const QString &relayUrl, const QString &relayPsk,
                                             const QString &serverUuid, int timeoutMs) {
    const QString cancelResp = httpProxy(relayUrl, relayPsk, serverUuid,
                                         QStringLiteral("/cancel?uniqueid=0123456789ABCDEF"), timeoutMs);
    if (cancelResp.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUIT] /cancel via relay got no response");
        return QuitResult::ProxyFailed;
    }
    const QRegularExpressionMatch sm = QRegularExpression(QStringLiteral("status_code=\"(\\d+)\"")).match(cancelResp);
    const QString status = sm.hasMatch() ? sm.captured(1) : QString();
    // 同 NvHTTP::quitApp()：新版 host 不是開 app 的那台 client 也回成功，要再查一次 serverinfo 才知道結果
    const QString info = httpProxy(relayUrl, relayPsk, serverUuid,
                                   QStringLiteral("/serverinfo?uniqueid=0123456789ABCDEF"), timeoutMs);
    const int current = info.isEmpty() ? 0 : NvHTTP::getCurrentGame(info);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-QUIT] /cancel via relay: status=%s, serverinfo %s, current game %d",
                qPrintable(status.isEmpty() ? QStringLiteral("?") : status),
                info.isEmpty() ? "unavailable" : "ok", current);
    return current != 0 ? QuitResult::StillRunning : QuitResult::Quit;
}
