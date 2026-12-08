// §RELAY-TLS：Qt client 連 relay 的憑證驗證（app/backend/relaytls.cpp）。
//
// 兩部分：
//   1. 規則（不連線）：RelayTls::evaluate 的每一種結果。
//   2. 三個假 relay：用 openssl 命令列產生憑證、開 `openssl s_server`，再用跟 app 一樣的方式
//      （RelayTls::install → connectToHostEncrypted → waitForEncrypted，沒有事件迴圈）去連：
//        有效（測試 CA 簽的、名稱相符）→ 通過，記一筆 system
//        主機名不符（CA 簽的、名稱是別台）→ 拒絕，也不會被拿去釘選
//        自簽 → 第一次釘選、第二次比對；同一個 host:port 換了憑證 → 拒絕
//        原本是有效憑證的 host:port 換成自簽 → 拒絕
//
// 用法：test_relay_tls <工作目錄> <openssl 執行檔> [TLS 後端]      （由同目錄的 run_qt_test.ps1／run_tests.sh 呼叫）
// 設定存在 <工作目錄>/settings（INI），不會動到使用者的設定。回傳 0＝全部通過。
// 第三個參數可以指定 Qt 的 TLS 後端（診斷用）。Windows 預設用 schannel（出貨的套件只有這個後端）；
// Windows 上指定 openssl 時最後一項會逾時：那個後端遇到驗不過的憑證鏈會去 Windows 憑證庫找根憑證，
// 這一步要事件迴圈，而這裡（跟 app 的 relay 執行緒一樣）沒有。Linux 的 openssl 後端沒有這一步。

#include "relaytls.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSettings>
#include <QSslCertificate>
#include <QSslSocket>
#include <QTcpServer>
#include <QThread>

#include <SDL_log.h>

#include <cstdio>
#include <memory>

using RelayTls::Verdict;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) \
    do { \
        ++g_checks; \
        if (!(cond)) { \
            ++g_failures; \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

static QString g_workDir;
static QString g_openssl;

static QString pinValue(const QString &key) {
    QSettings settings;
    settings.sync();
    return settings.value(QStringLiteral("relaytlspins/") + key).toString();
}

static void clearPins() {
    QSettings settings;
    settings.remove(QStringLiteral("relaytlspins"));
    settings.sync();
}

static bool logHas(const char *text) {
    return relayTlsTestLog().find(text) != std::string::npos;
}

// ---------------------------------------------------------------- 規則

static void testRules() {
    std::fprintf(stderr, "rules\n");
    const QString a(64, QLatin1Char('a'));
    const QString b(64, QLatin1Char('b'));

    clearPins();
    CHECK(RelayTls::pinKey(QStringLiteral("Relay.TEST"), 8443) == QStringLiteral("relay.test:8443"));

    // 系統信任的要名稱相符；名稱不符的不留記錄
    CHECK(RelayTls::evaluate(QStringLiteral("relay.test:443"), true, false, a) == Verdict::RejectHostName);
    CHECK(pinValue(QStringLiteral("relay.test:443")).isEmpty());
    CHECK(RelayTls::evaluate(QStringLiteral("relay.test:443"), true, true, a) == Verdict::Trusted);
    CHECK(pinValue(QStringLiteral("relay.test:443")) == QStringLiteral("system"));
    // 之後不能退回自簽
    CHECK(RelayTls::evaluate(QStringLiteral("relay.test:443"), false, true, b) == Verdict::RejectDowngrade);
    CHECK(pinValue(QStringLiteral("relay.test:443")) == QStringLiteral("system"));

    // 自簽：第一次釘選、之後要相同；名稱符不符合都不影響
    CHECK(RelayTls::evaluate(QStringLiteral("self.test:443"), false, false, a) == Verdict::PinnedFirstUse);
    CHECK(pinValue(QStringLiteral("self.test:443")) == a);
    CHECK(RelayTls::evaluate(QStringLiteral("self.test:443"), false, true, a) == Verdict::PinnedMatch);
    CHECK(RelayTls::evaluate(QStringLiteral("self.test:443"), false, false, b) == Verdict::RejectPinMismatch);
    CHECK(pinValue(QStringLiteral("self.test:443")) == a);
    // 別的埠各自獨立
    CHECK(RelayTls::evaluate(QStringLiteral("self.test:8443"), false, false, b) == Verdict::PinnedFirstUse);
    // 自簽換成公開憑證可以
    CHECK(RelayTls::evaluate(QStringLiteral("self.test:443"), true, true, b) == Verdict::Trusted);
    CHECK(pinValue(QStringLiteral("self.test:443")) == QStringLiteral("system"));

    // 拿不到憑證（指紋是空的）不會被釘選
    CHECK(RelayTls::evaluate(QStringLiteral("nocert.test:443"), false, true, QString()) == Verdict::RejectNoCert);
    CHECK(pinValue(QStringLiteral("nocert.test:443")).isEmpty());

    // 存的值壞掉＝當成沒有
    {
        QSettings settings;
        settings.setValue(QStringLiteral("relaytlspins/broken.test:443"), QStringLiteral("not-a-fingerprint"));
    }
    CHECK(RelayTls::evaluate(QStringLiteral("broken.test:443"), false, false, a) == Verdict::PinnedFirstUse);

    CHECK(RelayTls::accepted(Verdict::Trusted));
    CHECK(RelayTls::accepted(Verdict::PinnedFirstUse));
    CHECK(RelayTls::accepted(Verdict::PinnedMatch));
    CHECK(!RelayTls::accepted(Verdict::RejectHostName));
    CHECK(!RelayTls::accepted(Verdict::RejectPinMismatch));
    CHECK(!RelayTls::accepted(Verdict::RejectDowngrade));
    CHECK(!RelayTls::accepted(Verdict::RejectNoCert));
    clearPins();
}

// ---------------------------------------------------------------- 憑證與假 relay

static bool runOpenssl(const QStringList &args) {
    QProcess p;
    p.setWorkingDirectory(g_workDir);
    p.start(g_openssl, args);
    if (!p.waitForFinished(30000) || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
        std::fprintf(stderr, "  openssl %s failed: %s\n", qPrintable(args.join(QLatin1Char(' '))),
                     p.readAllStandardError().constData());
        return false;
    }
    return true;
}

static const QStringList kEcKey = {QStringLiteral("-newkey"), QStringLiteral("ec"), QStringLiteral("-pkeyopt"),
                                   QStringLiteral("ec_paramgen_curve:P-256"), QStringLiteral("-nodes")};

static bool makeCa() {
    QStringList args = {QStringLiteral("req"), QStringLiteral("-x509")};
    args += kEcKey;
    args += {QStringLiteral("-keyout"), QStringLiteral("ca.key"), QStringLiteral("-out"), QStringLiteral("ca.pem"),
             QStringLiteral("-subj"), QStringLiteral("/CN=Viple Test CA"), QStringLiteral("-days"), QStringLiteral("2"),
             QStringLiteral("-addext"), QStringLiteral("basicConstraints=critical,CA:TRUE"),
             QStringLiteral("-addext"), QStringLiteral("keyUsage=critical,keyCertSign,cRLSign")};
    return runOpenssl(args);
}

// san 例如 "IP:127.0.0.1"；signedByCa=false＝自簽
static bool makeLeaf(const QString &name, const QString &san, bool signedByCa) {
    const QString key = name + QStringLiteral(".key");
    const QString pem = name + QStringLiteral(".pem");
    if (!signedByCa) {
        QStringList args = {QStringLiteral("req"), QStringLiteral("-x509")};
        args += kEcKey;
        args += {QStringLiteral("-keyout"), key, QStringLiteral("-out"), pem,
                 QStringLiteral("-subj"), QStringLiteral("/CN=") + name, QStringLiteral("-days"), QStringLiteral("2"),
                 QStringLiteral("-addext"), QStringLiteral("subjectAltName=") + san};
        return runOpenssl(args);
    }
    const QString csr = name + QStringLiteral(".csr");
    QStringList req = {QStringLiteral("req")};
    req += kEcKey;
    req += {QStringLiteral("-keyout"), key, QStringLiteral("-out"), csr,
            QStringLiteral("-subj"), QStringLiteral("/CN=") + name,
            QStringLiteral("-addext"), QStringLiteral("subjectAltName=") + san,
            QStringLiteral("-addext"), QStringLiteral("extendedKeyUsage=serverAuth")};
    if (!runOpenssl(req)) {
        return false;
    }
    return runOpenssl({QStringLiteral("x509"), QStringLiteral("-req"), QStringLiteral("-in"), csr,
                       QStringLiteral("-CA"), QStringLiteral("ca.pem"), QStringLiteral("-CAkey"), QStringLiteral("ca.key"),
                       QStringLiteral("-CAcreateserial"), QStringLiteral("-out"), pem, QStringLiteral("-days"), QStringLiteral("2"),
                       QStringLiteral("-copy_extensions"), QStringLiteral("copyall")});
}

static QString fingerprintOfFile(const QString &name) {
    const QList<QSslCertificate> certs = QSslCertificate::fromPath(g_workDir + QLatin1Char('/') + name + QStringLiteral(".pem"));
    if (certs.isEmpty()) {
        return QString();
    }
    return QString::fromLatin1(certs.first().digest(QCryptographicHash::Sha256).toHex());
}

static int freePort() {
    QTcpServer probe;
    probe.listen(QHostAddress::LocalHost, 0);
    return probe.serverPort();
}

// 一個 `openssl s_server`；解構時結束它（只結束自己開的行程）
class FakeRelay {
public:
    FakeRelay(const QString &certName, int port) {
        m_Proc.setWorkingDirectory(g_workDir);
        m_Proc.setProcessChannelMode(QProcess::MergedChannels);
        m_Proc.start(g_openssl, {QStringLiteral("s_server"), QStringLiteral("-accept"),
                                 QStringLiteral("127.0.0.1:%1").arg(port),
                                 QStringLiteral("-cert"), certName + QStringLiteral(".pem"),
                                 QStringLiteral("-key"), certName + QStringLiteral(".key"),
                                 // -www：不讀 stdin（預設模式在 Windows 上會卡在讀 stdin 的管線，握手不會動）
                                 QStringLiteral("-www")});
        m_Proc.waitForStarted(10000);
        // 等它印出 ACCEPT（開始聽了）。不用「連連看」來探：s_server 一次只服務一條連線，探測的那條會卡住它。
        QByteArray out;
        for (int i = 0; i < 100 && !out.contains("ACCEPT"); i++) {
            if (m_Proc.waitForReadyRead(100)) {
                out += m_Proc.readAll();
            }
            if (m_Proc.state() == QProcess::NotRunning) {
                break;
            }
        }
        m_Ready = out.contains("ACCEPT");
        if (!m_Ready) {
            std::fprintf(stderr, "    s_server did not start: %s\n", out.constData());
        }
    }

    ~FakeRelay() {
        m_Proc.kill();
        m_Proc.waitForFinished(5000);
    }

    bool ready() const { return m_Ready; }

private:
    QProcess m_Proc;
    bool m_Ready = false;
};

// 跟 app 一樣的連法；回握手（含驗證）是否成功
static bool tryConnect(const QString &host, int port) {
    relayTlsTestLog().clear();
    QSslSocket sock;
    RelayTls::install(&sock, host, port);
    sock.connectToHostEncrypted(host, static_cast<quint16>(port));
    const bool ok = sock.waitForEncrypted(10000);
    if (ok) {
        CHECK(sock.isEncrypted());
        CHECK(!sock.peerCertificate().isNull());
    } else {
        std::fprintf(stderr, "    (handshake refused: %s)\n", qPrintable(sock.errorString()));
    }
    sock.abort();
    return ok;
}

static void testFakeRelays() {
    const QString host = QStringLiteral("127.0.0.1");
    const QString ipSan = QStringLiteral("IP:127.0.0.1");

    if (!makeCa() ||
        !makeLeaf(QStringLiteral("valid"), ipSan, true) ||
        !makeLeaf(QStringLiteral("mismatch"), QStringLiteral("DNS:other.test"), true) ||
        !makeLeaf(QStringLiteral("selfa"), ipSan, false) ||
        !makeLeaf(QStringLiteral("selfb"), ipSan, false)) {
        ++g_failures;
        std::fprintf(stderr, "  FAIL: could not create the test certificates\n");
        return;
    }
    RelayTls::setExtraCaCertificatesForTesting(QSslCertificate::fromPath(g_workDir + QStringLiteral("/ca.pem")));
    clearPins();

    {
        std::fprintf(stderr, "fake relay: valid certificate\n");
        const int port = freePort();
        const QString key = RelayTls::pinKey(host, port);
        {
            FakeRelay relay(QStringLiteral("valid"), port);
            CHECK(relay.ready());
            CHECK(tryConnect(host, port));
            CHECK(logHas("certificate verified"));
            CHECK(pinValue(key) == QStringLiteral("system"));
            CHECK(tryConnect(host, port));
        }
        std::fprintf(stderr, "fake relay: trusted relay replaced by a self-signed one\n");
        {
            FakeRelay imposter(QStringLiteral("selfa"), port);
            CHECK(imposter.ready());
            CHECK(!tryConnect(host, port));
            CHECK(logHas("used to present a publicly trusted certificate"));
            CHECK(pinValue(key) == QStringLiteral("system"));
        }
    }

    {
        std::fprintf(stderr, "fake relay: host name mismatch\n");
        const int port = freePort();
        FakeRelay relay(QStringLiteral("mismatch"), port);
        CHECK(relay.ready());
        CHECK(!tryConnect(host, port));
        CHECK(logHas("not issued for this host name"));
        CHECK(pinValue(RelayTls::pinKey(host, port)).isEmpty());
        CHECK(!tryConnect(host, port));  // 重連也不會變成通過
    }

    {
        std::fprintf(stderr, "fake relay: self-signed certificate\n");
        const int port = freePort();
        const QString key = RelayTls::pinKey(host, port);
        const QString fpA = fingerprintOfFile(QStringLiteral("selfa"));
        CHECK(fpA.size() == 64);
        {
            FakeRelay relay(QStringLiteral("selfa"), port);
            CHECK(relay.ready());
            CHECK(tryConnect(host, port));
            CHECK(logHas("pinned on first use"));
            CHECK(pinValue(key) == fpA);
            CHECK(tryConnect(host, port));
            CHECK(logHas("matches the pinned fingerprint"));
        }
        std::fprintf(stderr, "fake relay: self-signed certificate replaced\n");
        {
            FakeRelay imposter(QStringLiteral("selfb"), port);
            CHECK(imposter.ready());
            CHECK(!tryConnect(host, port));
            CHECK(logHas("certificate changed"));
            CHECK(pinValue(key) == fpA);
        }
        {
            FakeRelay relay(QStringLiteral("selfa"), port);  // 原本的回來還是可以連
            CHECK(relay.ready());
            CHECK(tryConnect(host, port));
        }
    }

    {
        // 沒有額外信任的 CA 時，同一張 CA 簽的憑證＝系統驗不過，走釘選（名稱不符也不影響，跟 Android 相同）
        std::fprintf(stderr, "fake relay: certificate from an unknown CA is pinned like a self-signed one\n");
        RelayTls::setExtraCaCertificatesForTesting({});
        const int port = freePort();
        FakeRelay relay(QStringLiteral("mismatch"), port);
        CHECK(relay.ready());
        CHECK(tryConnect(host, port));
        CHECK(pinValue(RelayTls::pinKey(host, port)) == fingerprintOfFile(QStringLiteral("mismatch")));
    }
    clearPins();
}

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        std::fprintf(stderr, "usage: test_relay_tls <work dir> <openssl executable>\n");
        return 2;
    }
    g_workDir = QDir(QString::fromLocal8Bit(argv[1])).absolutePath();
    g_openssl = QString::fromLocal8Bit(argv[2]);
    QDir().mkpath(g_workDir + QStringLiteral("/settings"));

    QCoreApplication::setOrganizationName(QStringLiteral("VipleStreamTest"));
    QCoreApplication::setApplicationName(QStringLiteral("relay_tls"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, g_workDir + QStringLiteral("/settings"));

    if (argc >= 4) {
        QSslSocket::setActiveBackend(QString::fromLocal8Bit(argv[3]));  // 例如 openssl（要找得到 libssl）
    } else {
#ifdef Q_OS_WIN
        // §TLS-OPENSSL（2026-12-08）起 Windows 版 client 也用 OpenSSL 後端（套件帶 tls/qopensslbackend.dll，
        // main.cpp 啟動時選它）；要測舊的 Schannel 就在第三個參數帶 schannel
        QSslSocket::setActiveBackend(QStringLiteral("openssl"));
#endif
    }
    std::fprintf(stderr, "TLS backend: %s (available: %s)\n", qPrintable(QSslSocket::activeBackend()),
                 qPrintable(QSslSocket::availableBackends().join(QStringLiteral(","))));
    if (argc >= 4 && QSslSocket::activeBackend() != QString::fromLocal8Bit(argv[3])) {
        std::fprintf(stderr, "requested TLS backend %s is not available\n", argv[3]);
        return 3;
    }

    testRules();
    testFakeRelays();

    std::fprintf(stderr, "%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
