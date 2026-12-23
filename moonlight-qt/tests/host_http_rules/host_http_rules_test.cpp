// §REVIEW-1224 S3-8：連主機的 HTTP 請求不跟隨轉址（app/backend/hosthttprules.h）。兩個伺服器都只在 127.0.0.1。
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

static QNetworkReply* fetch(QNetworkAccessManager& nam, const QNetworkRequest& req)
{
    QNetworkReply* reply = nam.get(req);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    loop.exec();
    return reply;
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

    std::printf("%s\n", g_Fails == 0 ? "host_http_rules: PASS" : "host_http_rules: FAIL");
    return g_Fails == 0 ? 0 : 1;
}
