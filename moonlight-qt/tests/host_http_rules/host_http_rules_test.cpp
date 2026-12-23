// §REVIEW-1224 S3-8、S3-9：連主機的 HTTP 請求不跟隨轉址、回應有上限（app/backend/hosthttprules.h）。伺服器都只在 127.0.0.1。
// 用法：host_http_rules_test.cmd [輸出目錄]
#include "backend/hosthttprules.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <cstdio>

static int g_Fails = 0;
static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_Fails += ok ? 0 : 1;
}

// 收到任何請求都回同一份內容，並計次
class FixedServer : public QTcpServer
{
public:
    explicit FixedServer(const QByteArray& response) : m_Response(response)
    {
        listen(QHostAddress::LocalHost, 0);
        connect(this, &QTcpServer::newConnection, this, [this]() {
            QTcpSocket* s = nextPendingConnection();
            connect(s, &QTcpSocket::readyRead, s, [this, s]() {
                if (s->readAll().contains("\r\n\r\n")) {
                    hits++;
                    s->write(m_Response);
                    s->disconnectFromHost();
                }
            });
        });
    }
    int hits = 0;

private:
    QByteArray m_Response;
};

static QNetworkReply* fetch(QNetworkAccessManager& nam, const QNetworkRequest& req, qint64 limit = 0)
{
    QNetworkReply* reply = nam.get(req);
    if (limit > 0) {
        HostHttp::limitReply(reply, limit);
    }
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    loop.exec();
    return reply;
}

// 不說長度、一直送的主機；client 斷線就停
class EndlessServer : public QTcpServer
{
public:
    EndlessServer()
    {
        listen(QHostAddress::LocalHost, 0);
        connect(this, &QTcpServer::newConnection, this, [this]() {
            QTcpSocket* s = nextPendingConnection();
            connect(s, &QTcpSocket::readyRead, s, [this, s]() {
                if (s->readAll().contains("\r\n\r\n")) {
                    s->write("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
                    more(s);
                }
            });
            connect(s, &QTcpSocket::bytesWritten, s, [this, s]() { more(s); });
        });
    }
    qint64 sent = 0;

private:
    void more(QTcpSocket* s)
    {
        if (s->state() == QAbstractSocket::ConnectedState && s->bytesToWrite() < 65536 && sent < 64 * 1024 * 1024) {
            sent += s->write(QByteArray(65536, 'x'));
        }
    }
};

static void testLimit(QNetworkAccessManager& nam)
{
    constexpr qint64 kLimit = 1024 * 1024;
    const auto respond = [&nam](qint64 size) {
        FixedServer host("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(size) + "\r\nConnection: close\r\n\r\n" +
                         QByteArray(size, 'x'));
        return fetch(nam, QNetworkRequest(QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(host.serverPort()))), kLimit);
    };
    QNetworkReply* reply = respond(kLimit);
    check(!HostHttp::isTooLarge(reply) && reply->error() == QNetworkReply::NoError && reply->readAll().size() == kLimit,
          "a response at the limit is read in full");
    delete reply;
    reply = respond(kLimit + 1);
    check(HostHttp::isTooLarge(reply) && reply->isFinished() && reply->error() != QNetworkReply::NoError, "one byte more is aborted");
    delete reply;

    EndlessServer endless;
    reply = fetch(nam, QNetworkRequest(QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(endless.serverPort()))), kLimit);
    check(HostHttp::isTooLarge(reply) && reply->isFinished(), "a response without a length is aborted too");
    check(endless.sent < 16 * kLimit, "soon after the limit");
    std::printf("     (%lld bytes sent)\n", static_cast<long long>(endless.sent));
    delete reply;
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    FixedServer target("HTTP/1.1 200 OK\r\nContent-Length: 7\r\nConnection: close\r\n\r\n<root/>");
    const QByteArray location = "http://127.0.0.1:" + QByteArray::number(target.serverPort()) + "/elsewhere";
    QNetworkAccessManager nam;

    for (const QByteArray& status : {QByteArray("301 Moved"), QByteArray("302 Found"), QByteArray("307 Temporary Redirect")}) {
        FixedServer host("HTTP/1.1 " + status + "\r\nLocation: " + location + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/serverinfo").arg(host.serverPort())));

        // 對照組：沒有套規則時 Qt 6 預設會跟著走，證明下面的檢查量得到東西
        target.hits = 0;
        delete fetch(nam, req);
        check(target.hits == 1, "without the rules the redirect is followed (control)");

        HostHttp::applyRules(req);
        target.hits = 0;
        QNetworkReply* reply = fetch(nam, req);
        check(target.hits == 0, "with the rules the redirect is not followed");
        check(reply->isFinished() && reply->error() == QNetworkReply::NoError, "Qt reports the 3xx itself as success");
        check(HostHttp::isRedirect(reply), "isRedirect() catches it");
        delete reply;
    }

    // 一般回應不受影響
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/serverinfo").arg(target.serverPort())));
    HostHttp::applyRules(req);
    QNetworkReply* reply = fetch(nam, req);
    check(reply->error() == QNetworkReply::NoError && !HostHttp::isRedirect(reply) && reply->readAll() == "<root/>",
          "a normal response is unchanged");
    delete reply;

    testLimit(nam);

    std::printf("%s\n", g_Fails == 0 ? "host_http_rules: PASS" : "host_http_rules: FAIL");
    return g_Fails == 0 ? 0 : 1;
}
