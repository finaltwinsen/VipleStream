#pragma once

#include <QSslConfiguration>
#include <QSslCertificate>
#include <QSslKey>
#include <QSettings>
#include <QMutex>

class IdentityManager
{
public:
    QString
    getUniqueId();

    QByteArray
    getCertificate();

    QByteArray
    getPrivateKey();

    QSslConfiguration
    getSslConfig();

    static
    IdentityManager*
    get();

private:
    IdentityManager();

    QSslCertificate
    getSslCertificate();

    QSslKey
    getSslKey();

    void
    createCredentials(QSettings& settings);

    // Initialized in constructor
    QByteArray m_CachedPrivateKey;
    QByteArray m_CachedPemCert;

    // Lazy initialized
    QString m_CachedUniqueId;
    QSslCertificate m_CachedSslCert;
    QSslKey m_CachedSslKey;

    // §TLS-IDENTITY-LOCK（2026-12-13）：NvHTTP 在很多執行緒上建立（輪詢、封面、媒體庫、串流），
    // 各自第一次呼叫 getSslConfig() 時會同時做上面兩個 lazy init——沒有鎖時兩條執行緒同時寫
    // m_CachedSslKey／m_CachedSslCert（隱式共享指標的指派不是原子的），引用計數可能壞掉，
    // 之後握手用到被提早釋放的金鑰。設定一次組好、之後只回傳複本。
    QMutex m_SslMutex;
    QSslConfiguration m_CachedSslConfig;
    bool m_SslConfigReady = false;

    static IdentityManager* s_Im;
};
