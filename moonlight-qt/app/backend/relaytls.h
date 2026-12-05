/**
 * VipleStream §RELAY-TLS：relay 的 wss 連線驗證（Qt client）。
 *
 * 原本 relaylookup／relaytcptunnel／relayudptunnel 都用 QSslSocket::VerifyNone：路徑上的人出示任意憑證
 * 就能冒充 relay，拿到 /launch 的 rikey、竄改 serverinfo／launch 的回應。規則跟 Android 的
 * relay/RelayTls.java、host 的 src/relay_tls.h 一致：
 *   1. 系統信任庫驗得過（公開 CA，例如 Cloudflare 前置的 relay）→ 再驗主機名稱，名稱不符就拒絕。
 *   2. 系統驗不過（自架 relay 的自簽憑證）→ 釘選：第一次連到某個 host:port 記下葉憑證的 SHA-256，
 *      之後必須一模一樣，不同就拒絕（TOFU）。
 *   3. 曾經用系統信任庫驗過的 host:port 會記一筆 `system`；之後同一個 host:port 出示驗不過的憑證
 *      一律拒絕，不會退回釘選。
 *
 * 釘選存在 QSettings 的 `relaytlspins` 群組（鍵是 host:port）。自架 relay 換了自簽憑證時要刪掉那一筆。
 */
#pragma once

#include <QList>
#include <QSslCertificate>
#include <QSslSocket>
#include <QString>

namespace RelayTls {

enum class Verdict {
    Trusted,            // 系統信任庫＋主機名稱都過
    PinnedFirstUse,     // 自簽，第一次連，已記下指紋
    PinnedMatch,        // 自簽，跟記下的指紋相同
    RejectHostName,     // 系統信任，但憑證不是發給這個主機名稱
    RejectPinMismatch,  // 自簽，跟記下的指紋不同
    RejectDowngrade,    // 這個 host:port 以前是系統信任的憑證，現在驗不過
    RejectNoCert,       // 拿不到對方的憑證（算不出指紋）
};

bool accepted(Verdict v);

// 釘選用的鍵：小寫的主機名稱＋連接埠
QString pinKey(const QString &host, int port);

/**
 * 判斷規則＋讀寫釘選（純邏輯，不連線）。
 * hostNameOk 只在 systemTrusted 時有意義：釘選比的是憑證本身，自簽憑證的名稱常常跟連線用的名稱不同。
 * leafSha256 是葉憑證 DER 的 SHA-256（小寫十六進位）。
 */
Verdict evaluate(const QString &key, bool systemTrusted, bool hostNameOk, const QString &leafSha256);

/**
 * 把驗證規則裝到 socket 上。在 connectToHostEncrypted() 之前呼叫；之後照常用 waitForEncrypted()，
 * 驗不過時它會回 false。可以在沒有事件迴圈的執行緒用（訊號是直接呼叫的）。
 */
void install(QSslSocket *socket, const QString &host, int port);

// 測試用：額外信任的根憑證（之後建立的連線才會用到）
void setExtraCaCertificatesForTesting(const QList<QSslCertificate> &certs);

}  // namespace RelayTls
