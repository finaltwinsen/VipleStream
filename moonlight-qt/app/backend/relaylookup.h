/**
 * VipleStream: Relay Lookup Utility
 * Queries the signaling relay for a server's current STUN endpoint.
 * Uses a synchronous TCP+WebSocket connection (blocks for up to timeoutMs).
 */
#pragma once

#include <QString>
#include <QHostAddress>

class RelayLookup {
public:
    struct Result {
        bool success = false;
        QString stunIp;
        uint16_t stunPort = 0;
        QString natType;
    };

    /**
     * Query the relay for a server's endpoint.
     * @param relayUrl  "ws://host:port" or "wss://host:port"
     * @param relayPsk  Pre-shared key (empty = no auth)
     * @param serverUuid  Server UUID to look up
     * @param timeoutMs  Timeout in milliseconds
     * @return Result with stunIp/stunPort if found
     */
    static Result lookup(const QString &relayUrl, const QString &relayPsk,
                         const QString &serverUuid, int timeoutMs = 5000);

    /**
     * Proxy an HTTP GET request to a server through the relay.
     * @param relayUrl    "wss://host:port"
     * @param relayPsk    Pre-shared key
     * @param serverUuid  Target server UUID
     * @param path        HTTP path (e.g. "/serverinfo?uniqueid=xxx")
     * @param timeoutMs   Timeout
     * @param relayTlsVerified 選填：回應成功時寫入這條 relay 連線是不是通過 RelayTls 驗證的 wss
     * @return HTTP response body (empty on failure)
     */
    static QString httpProxy(const QString &relayUrl, const QString &relayPsk,
                             const QString &serverUuid, const QString &path,
                             int timeoutMs = 8000, bool *relayTlsVerified = nullptr);

    /**
     * §REVIEW-1213 RELAY-QUIT：經 relay 結束 host 上正在跑的 app（/cancel，再查一次 /serverinfo 確認）。
     * 只能經 relay 連到 host 時，NvHTTP::quitApp() 的直連 HTTPS 只會等到逾時。
     * §T59：relay 代理的 /cancel 可以等 30 秒（主機收遊戲與串流），client 等更久才不會先放棄。
     */
    enum class QuitResult {
        Quit,          // host 回報已經沒有 app 在跑（或 /cancel 成功、確認用的 serverinfo 拿不到）
        StillRunning,  // /cancel 回了，但 app 還在跑（不是這台 client 開的）
        ProxyFailed,   // relay 或 host 沒有回應
    };
    static QuitResult quitApp(const QString &relayUrl, const QString &relayPsk,
                              const QString &serverUuid, int timeoutMs = 35000);
};
