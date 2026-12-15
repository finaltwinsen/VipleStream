#include "identitymanager.h"
#include "utils.h"

#include <QDebug>
#include <QFile>
#include <QRandomGenerator>

#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/rand.h>

#define SER_UNIQUEID "uniqueid"
#define SER_CERT "certificate"
#define SER_KEY "key"

IdentityManager* IdentityManager::s_Im = nullptr;

IdentityManager*
IdentityManager::get()
{
    // This will always be called first on the main thread,
    // so it's safe to initialize without locks.
    if (s_Im == nullptr) {
        s_Im = new IdentityManager();
    }

    return s_Im;
}

void IdentityManager::createCredentials(QSettings& settings)
{
    X509* cert = X509_new();
    THROW_BAD_ALLOC_IF_NULL(cert);

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    EVP_PKEY* pk = EVP_RSA_gen(2048);
    THROW_BAD_ALLOC_IF_NULL(pk);
#else
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    THROW_BAD_ALLOC_IF_NULL(ctx);

    EVP_PKEY_keygen_init(ctx);
    EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048);

    // pk must be initialized on input
    EVP_PKEY* pk = NULL;
    EVP_PKEY_keygen(ctx, &pk);

    EVP_PKEY_CTX_free(ctx);
    THROW_BAD_ALLOC_IF_NULL(pk);
#endif

    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 0);
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    X509_gmtime_adj(X509_get_notBefore(cert), 0);
    X509_gmtime_adj(X509_get_notAfter(cert), 60 * 60 * 24 * 365 * 20); // 20 yrs
#else
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 60 * 60 * 24 * 365 * 20); // 20 yrs
#endif

    X509_set_pubkey(cert, pk);

    X509_NAME* name = X509_NAME_new();
    THROW_BAD_ALLOC_IF_NULL(name);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<unsigned char *>(const_cast<char*>("NVIDIA GameStream Client")),
                               -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_set_issuer_name(cert, name);
    X509_NAME_free(name);

    X509_sign(cert, pk, EVP_sha256());

    BIO* biokey = BIO_new(BIO_s_mem());
    THROW_BAD_ALLOC_IF_NULL(biokey);
    PEM_write_bio_PrivateKey(biokey, pk, NULL, NULL, 0, NULL, NULL);

    BIO* biocert = BIO_new(BIO_s_mem());
    THROW_BAD_ALLOC_IF_NULL(biocert);
    PEM_write_bio_X509(biocert, cert);

    BUF_MEM* mem;
    BIO_get_mem_ptr(biokey, &mem);
    m_CachedPrivateKey = QByteArray(mem->data, (int)mem->length);

    BIO_get_mem_ptr(biocert, &mem);
    m_CachedPemCert = QByteArray(mem->data, (int)mem->length);

    // §REVIEW-1213 M12：解析過的快取一併作廢。原本「憑證讀得到、私鑰讀不到」時，建構子先 getSslCertificate() 把舊憑證
    // 存進 m_CachedSslCert，重建金鑰後 getSslCertificate() 仍回舊憑證，與新私鑰不成對，所有 TLS 與配對失敗到重啟為止。
    // §TLS-IDENTITY-LOCK 的 m_CachedSslConfig 也要重組（目前只在建構子裡呼叫，那時還沒組過，保守起見一併清）
    m_CachedSslCert = QSslCertificate();
    m_CachedSslKey = QSslKey();
    {
        QMutexLocker lock(&m_SslMutex);
        m_CachedSslConfig = QSslConfiguration();
        m_SslConfigReady = false;
    }

    X509_free(cert);
    EVP_PKEY_free(pk);
    BIO_free(biokey);
    BIO_free(biocert);

    // Check that the new keypair is valid before persisting it
    if (getSslCertificate().isNull()) {
        qFatal("Newly generated certificate is unreadable");
    }
    if (getSslKey().isNull()) {
        qFatal("Newly generated private key is unreadable");
    }

    settings.setValue(SER_CERT, m_CachedPemCert);
    settings.setValue(SER_KEY, m_CachedPrivateKey);

    qInfo() << "Wrote new identity credentials to settings";
}

IdentityManager::IdentityManager()
{
    QSettings settings;

    m_CachedPemCert = settings.value(SER_CERT).toByteArray();
    m_CachedPrivateKey = settings.value(SER_KEY).toByteArray();

    if (m_CachedPemCert.isEmpty() || m_CachedPrivateKey.isEmpty()) {
        qInfo() << "No existing credentials found";
        createCredentials(settings);
    }
    else if (getSslCertificate().isNull()) {
        qWarning() << "Certificate is unreadable";
        createCredentials(settings);
    }
    else if (getSslKey().isNull()) {
        qWarning() << "Private key is unreadable";
        createCredentials(settings);
    }

    // We should have valid credentials now. If not, we're screwed
    if (getSslCertificate().isNull()) {
        qFatal("Certificate is unreadable");
    }
    if (getSslKey().isNull()) {
        qFatal("Private key is unreadable");
    }

#ifndef Q_OS_WIN
    // §REVIEW-1127 qt_ui #8：設定檔裡有未加密的私鑰（對所有已配對 host 的身分）與 relay PSK。家目錄權限寬鬆
    // （0755 的舊系統、多人共用機器）時其他使用者讀得到，所以設成只有自己能讀寫。只在檔案存在時做；
    // 之後 QSettings 存檔（QSaveFile）會沿用既有檔案的權限
    settings.sync();
    const QString settingsPath = settings.fileName();
    if (!settingsPath.isEmpty()) {
        if (QFile::exists(settingsPath)) {
            const QFileDevice::Permissions want = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
            if (QFile::permissions(settingsPath) != want && !QFile::setPermissions(settingsPath, want)) {
                qWarning() << "[VIPLE-IDENTITY] could not restrict settings file permissions:" << settingsPath;
            }
        }
    }
#endif
}

QSslCertificate
IdentityManager::getSslCertificate()
{
    if (m_CachedSslCert.isNull()) {
        m_CachedSslCert = QSslCertificate(m_CachedPemCert);
    }
    return m_CachedSslCert;
}

QSslKey
IdentityManager::getSslKey()
{
    if (m_CachedSslKey.isNull()) {
        // This seemingly useless const_cast is required for old OpenSSL headers
        // where BIO_new_mem_buf's parameter is not declared const like those on
        // the Steam Link hardware.
        BIO* bio = BIO_new_mem_buf(const_cast<char*>(m_CachedPrivateKey.constData()), -1);
        THROW_BAD_ALLOC_IF_NULL(bio);

        EVP_PKEY* pk = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        // §REVIEW-1215 R046：解析失敗時 pk 是 nullptr，原本照樣傳進 PEM_write_bio_*，損壞但非空的私鑰會踩空指標
        if (pk == nullptr) {
            qWarning() << "[VIPLE-IDENTITY] failed to parse private key";
            return QSslKey();
        }

        bio = BIO_new(BIO_s_mem());
        THROW_BAD_ALLOC_IF_NULL(bio);

        // We must write out our PEM in the old PKCS1 format for SecureTransport
        // on macOS/iOS to be able to read it.
#ifdef Q_OS_DARWIN
        PEM_write_bio_PrivateKey_traditional(bio, pk, nullptr, nullptr, 0, nullptr, 0);
#else
        PEM_write_bio_PrivateKey(bio, pk, nullptr, nullptr, 0, nullptr, 0);
#endif

        BUF_MEM* mem;
        BIO_get_mem_ptr(bio, &mem);
        // §TLS-IDENTITY-LOCK：保守起見深複製。fromRawData 只借用 BIO 的緩衝區，下一行 BIO_free 就把它釋放了；
        // QSslKey 建構時已經解析完，目前的後端不會再讀它，但不要依賴這一點
        m_CachedSslKey = QSslKey(QByteArray(mem->data, (int)mem->length), QSsl::Rsa);

        BIO_free(bio);
        EVP_PKEY_free(pk);
    }
    return m_CachedSslKey;
}

QSslConfiguration
IdentityManager::getSslConfig()
{
    // §TLS-IDENTITY-LOCK：任何執行緒都會呼叫。第一次在鎖內組好，之後回傳複本（隱式共享，複製本身是執行緒安全的）
    QMutexLocker lock(&m_SslMutex);
    if (!m_SslConfigReady) {
        QSslConfiguration sslConfig(QSslConfiguration::defaultConfiguration());
        sslConfig.setLocalCertificate(getSslCertificate());
        sslConfig.setPrivateKey(getSslKey());
        m_CachedSslConfig = sslConfig;
        m_SslConfigReady = true;
    }
    return m_CachedSslConfig;
}

QString
IdentityManager::getUniqueId()
{
    if (m_CachedUniqueId.isEmpty()) {
        QSettings settings;

        // Load the unique ID from settings
        m_CachedUniqueId = settings.value(SER_UNIQUEID).toString();
        if (!m_CachedUniqueId.isEmpty()) {
            qInfo() << "Loaded unique ID from settings:" << m_CachedUniqueId;
        }
        else {
            // Generate a new unique ID in base 16
            // §REVIEW-1215 R046：檢查 RAND_bytes 回傳值並先初始化 uid；失敗才退回 QRandomGenerator::system()
            uint64_t uid = 0;
            if (RAND_bytes(reinterpret_cast<unsigned char*>(&uid), sizeof(uid)) != 1) {
                qWarning() << "[VIPLE-IDENTITY] RAND_bytes failed; using QRandomGenerator::system()";
                uid = QRandomGenerator::system()->generate64();
            }
            m_CachedUniqueId = QString::number(uid, 16);

            qInfo() << "Generated new unique ID:" << m_CachedUniqueId;

            settings.setValue(SER_UNIQUEID, m_CachedUniqueId);
        }
    }
    return m_CachedUniqueId;
}

QByteArray
IdentityManager::getCertificate()
{
    return m_CachedPemCert;
}

QByteArray
IdentityManager::getPrivateKey()
{
    return m_CachedPrivateKey;
}
