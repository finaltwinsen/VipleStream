/**
 * VipleStream §RELAY-TLS：relay 的 wss 連線驗證（Qt client）。規則說明在 relaytls.h。
 */

#include "relaytls.h"

#include <QCryptographicHash>
#include <QMutex>
#include <QMutexLocker>
#include <QSettings>
#include <QSslConfiguration>
#include <QSslError>
#include <SDL_log.h>

#include <memory>

namespace RelayTls {

namespace {

const char kPinGroup[] = "relaytlspins";
const char kSystemMarker[] = "system";

QMutex &pinMutex() {
    static QMutex m;
    return m;
}

QList<QSslCertificate> &extraCas() {
    static QList<QSslCertificate> list;
    return list;
}

bool isSha256Hex(const QString &s) {
    if (s.size() != 64) {
        return false;
    }
    for (const QChar c : s) {
        const bool digit = c >= QLatin1Char('0') && c <= QLatin1Char('9');
        const bool lowerHex = c >= QLatin1Char('a') && c <= QLatin1Char('f');
        if (!digit && !lowerHex) {
            return false;
        }
    }
    return true;
}

QString settingsKey(const QString &key) {
    // QSettings 的鍵用 '/' 分群組；host:port 裡不會有，保險起見還是換掉
    QString k = key;
    k.replace(QLatin1Char('/'), QLatin1Char('_'));
    k.replace(QLatin1Char('\\'), QLatin1Char('_'));
    return QString::fromLatin1(kPinGroup) + QLatin1Char('/') + k;
}

struct HandshakeState {
    bool sawErrors = false;
};

void logVerdict(Verdict verdict, const QString &key, const QString &fingerprint) {
    const QByteArray k = key.toUtf8();
    const QByteArray fp = (fingerprint.left(16) + QStringLiteral("..")).toUtf8();
    switch (verdict) {
    case Verdict::Trusted:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s certificate verified (system trust store, host name matches)",
                    k.constData());
        break;
    case Verdict::PinnedFirstUse:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s uses a non-public certificate; pinned on first use (sha256 %s)",
                    k.constData(), fp.constData());
        break;
    case Verdict::PinnedMatch:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s certificate matches the pinned fingerprint (sha256 %s)",
                    k.constData(), fp.constData());
        break;
    case Verdict::RejectHostName:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s certificate is not issued for this host name; rejecting",
                    k.constData());
        break;
    case Verdict::RejectPinMismatch:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s certificate changed (sha256 %s does not match the pinned one); rejecting. "
                    "If the relay certificate was replaced on purpose, remove this relay from the '%s' settings group",
                    k.constData(), fp.constData(), kPinGroup);
        break;
    case Verdict::RejectDowngrade:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s used to present a publicly trusted certificate and now presents one that "
                    "cannot be verified (sha256 %s); rejecting. If this is intended, remove this relay from the '%s' settings group",
                    k.constData(), fp.constData(), kPinGroup);
        break;
    case Verdict::RejectNoCert:
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RELAY-TLS] relay %s presented no usable certificate; rejecting",
                    k.constData());
        break;
    }
}

QString fingerprintOf(const QSslCertificate &cert) {
    if (cert.isNull()) {
        return QString();
    }
    return QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex());
}

}  // namespace

bool accepted(Verdict v) {
    return v == Verdict::Trusted || v == Verdict::PinnedFirstUse || v == Verdict::PinnedMatch;
}

QString pinKey(const QString &host, int port) {
    return host.toLower() + QLatin1Char(':') + QString::number(port);
}

Verdict evaluate(const QString &key, bool systemTrusted, bool hostNameOk, const QString &leafSha256) {
    QMutexLocker lock(&pinMutex());
    QSettings settings;
    const QString sk = settingsKey(key);
    QString stored = settings.value(sk).toString();
    if (stored != QLatin1String(kSystemMarker) && !isSha256Hex(stored)) {
        stored.clear();  // 壞掉的值當成沒有
    }

    if (systemTrusted) {
        if (!hostNameOk) {
            return Verdict::RejectHostName;
        }
        if (stored != QLatin1String(kSystemMarker)) {
            settings.setValue(sk, QString::fromLatin1(kSystemMarker));
        }
        return Verdict::Trusted;
    }

    if (!isSha256Hex(leafSha256)) {
        return Verdict::RejectNoCert;
    }
    if (stored.isEmpty()) {
        settings.setValue(sk, leafSha256);
        return Verdict::PinnedFirstUse;
    }
    if (stored == QLatin1String(kSystemMarker)) {
        return Verdict::RejectDowngrade;
    }
    return stored == leafSha256 ? Verdict::PinnedMatch : Verdict::RejectPinMismatch;
}

void setExtraCaCertificatesForTesting(const QList<QSslCertificate> &certs) {
    QMutexLocker lock(&pinMutex());
    extraCas() = certs;
}

#if defined(Q_OS_WIN)
// §TLS-OPENSSL（2026-12-08）：Windows 改用 OpenSSL 後端之後，Qt 遇到「不認得的 CA 簽的憑證」會在握手中途
// 向 Windows 要那張根憑證（必要時上網下載），找不到也要等到逾時——自架 relay 用私人 CA 簽的憑證就會握手逾時，
// 根本走不到下面的釘選（relay_tls 測試實測：Schannel 67 項全過、OpenSSL 這一項逾時）。明確給 CA 清單
// （系統信任庫一次讀進來）就會關掉這個隨需抓根憑證的行為。代價：本機信任庫裡還沒有、要靠 Windows 線上補的根 CA
// 不會自動補，那種 relay 會被當成不認得的 CA、走釘選。只影響 relay 連線。
static const QList<QSslCertificate> &systemCas() {
    static const QList<QSslCertificate> cas = QSslConfiguration::systemCaCertificates();
    return cas;
}
#endif

void install(QSslSocket *socket, const QString &host, int port) {
    socket->setPeerVerifyMode(QSslSocket::VerifyPeer);
    {
        QMutexLocker lock(&pinMutex());
#if defined(Q_OS_WIN)
        QSslConfiguration cfg = socket->sslConfiguration();
        cfg.setCaCertificates(systemCas() + extraCas());
        socket->setSslConfiguration(cfg);
#else
        if (!extraCas().isEmpty()) {
            QSslConfiguration cfg = socket->sslConfiguration();
            cfg.addCaCertificates(extraCas());
            socket->setSslConfiguration(cfg);
        }
#endif
    }

    const QString key = pinKey(host, port);
    auto state = std::make_shared<HandshakeState>();

    // 驗證有任何問題時 Qt 先發這個訊號；不呼叫 ignoreSslErrors() 握手就失敗（waitForEncrypted 回 false）
    QObject::connect(socket, &QSslSocket::sslErrors, socket,
                     [socket, key, state](const QList<QSslError> &errors) {
        state->sawErrors = true;
        bool hostNameMismatch = false;
        bool chainProblem = false;
        for (const QSslError &e : errors) {
            if (e.error() == QSslError::HostNameMismatch) {
                hostNameMismatch = true;
            } else if (e.error() != QSslError::NoError) {
                chainProblem = true;
            }
        }
        const QString fingerprint = fingerprintOf(socket->peerCertificate());
        const Verdict verdict = evaluate(key, !chainProblem, !hostNameMismatch, fingerprint);
        logVerdict(verdict, key, fingerprint);
        if (!accepted(verdict)) {
            for (const QSslError &e : errors) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RELAY-TLS]   %s",
                            qPrintable(e.errorString()));
            }
            return;
        }
        socket->ignoreSslErrors();
    }, Qt::DirectConnection);

    // 握手完成而且沒有任何驗證問題＝系統信任庫＋主機名稱都過
    QObject::connect(socket, &QSslSocket::encrypted, socket, [socket, key, state]() {
        if (state->sawErrors) {
            return;
        }
        const QString fingerprint = fingerprintOf(socket->peerCertificate());
        logVerdict(evaluate(key, true, true, fingerprint), key, fingerprint);
    }, Qt::DirectConnection);
}

}  // namespace RelayTls
