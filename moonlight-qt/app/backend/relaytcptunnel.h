/**
 * VipleStream: TCP Tunnel through Relay
 * Creates a local TCP listener that tunnels connections through
 * the relay WebSocket to a target server's TCP port.
 * Used for RTSP handshake when server is behind double NAT.
 */
#pragma once

#include <QThread>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSslSocket>
#include <QString>
#include <QMutex>
#include <atomic>
#include <functional>

class RelayTcpTunnel : public QThread {
    Q_OBJECT

public:
    /**
     * @param relayUrl    "wss://relay.example.com"
     * @param relayPsk    Pre-shared key
     * @param serverUuid  Target server UUID
     * @param targetPort  Server-side TCP port (e.g. 48010 for RTSP)
     */
    RelayTcpTunnel(const QString &relayUrl, const QString &relayPsk,
                   const QString &serverUuid, uint16_t targetPort,
                   const QString &tunnelUuid = QString());
    ~RelayTcpTunnel();

    /** Start listening. Returns the local port to connect to. */
    uint16_t startAndGetPort();

    /** Stop the tunnel. */
    void stop();

    /**
     * Install a byte-level rewriter applied to every chunk coming
     * from the relay on its way to the local RTSP client. Used to
     * patch `server_port=47998` etc. in the RTSP SETUP responses so
     * moonlight-common-c targets our relay UDP tunnel's ephemeral
     * loopback ports instead of the literal Sunshine port numbers
     * (which can be blocked by Hyper-V / winnat reservations).
     *
     * Must be set before startAndGetPort() — the worker thread
     * snapshots it at start.
     */
    void setRelayToLocalRewriter(std::function<QByteArray(const QByteArray &)> rw) {
        m_Rewriter = std::move(rw);
    }

private:
    void run() override;
    void publishRelaySocket(qintptr fd);  // §REVIEW-1213 M18

    QString m_RelayUrl, m_RelayPsk, m_ServerUuid;
    QString m_TunnelUuid;  ///< /launch、/resume 先宣告好的中繼 peer UUID（整場重用）
    uint16_t m_TargetPort;
    std::atomic<uint16_t> m_LocalPort{0};
    std::atomic<bool> m_Stop{false};
    std::function<QByteArray(const QByteArray &)> m_Rewriter;
    // §REVIEW-1213 M18：stop() 用來 shutdown relay socket（同 RelayUdpTunnel）
    QMutex m_SockMutex;
    qintptr m_RelayFd = -1;
};
