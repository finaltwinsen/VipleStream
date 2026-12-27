// §REVIEW-1213 M10：LogRedactor 的 IPv4 句尾句點（backend/logredactor.cpp 的 matchIpv4）。
// §LOG-KEYFIELD：請求網址裡的金鑰欄位（redactKeyFields）。
// 需要 QtCore；由 run_tests.ps1 跟 logredactor.cpp 一起編。
#include "logredactor.h"

#include <cstdio>

static int g_fail = 0;
static int g_checks = 0;

static void check(bool ok, const char* what, const QString& got)
{
    ++g_checks;
    if (!ok) {
        ++g_fail;
        std::printf("FAIL: %s -> \"%s\"\n", what, got.toUtf8().constData());
    }
}

static QString hexOf(const char* unit, int repeat)
{
    return QString::fromLatin1(unit).repeated(repeat);
}

// §LOG-KEYFIELD：樣本照 NvHTTP::openConnection／NvPairingManager::pair 實際寫進 log 的樣子（qInfo 會幫字串加引號）
static void keyFields()
{
    const QStringList none;
    const QString key = hexOf("0badbeef", 4);          // rikey：16 bytes 的十六進位
    const QString longHex = hexOf("2d2d2d2d2d424547", 40);  // clientcert：整份 PEM 的十六進位

    QString r = LogRedactor::redact(
        QStringLiteral("00:00:02 - Qt Info: Executing request: \"https://203.0.113.5:47984/launch?uniqueid=0123456789ABCDEF"
                       "&appid=881448767&mode=3840x2160x60&sops=1&rikey=%1&rikeyid=-1840215203&localAudioPlayMode=0"
                       "&corever=1&vipleStreamId=VZU4VZM3XVNX\"\n").arg(key), none);
    check(!r.contains(key), "launch URL: the session key is masked", r);
    check(!r.contains(QStringLiteral("1840215203")), "launch URL: the key id (negative number) is masked", r);
    check(r.contains(QStringLiteral("&rikey=<redacted>&rikeyid=<redacted>&localAudioPlayMode=0&corever=1")),
          "launch URL: the parameters after the key stay readable", r);
    check(r.contains(QStringLiteral("appid=881448767&mode=3840x2160x60&sops=1")) &&
              r.contains(QStringLiteral("vipleStreamId=VZU4VZM3XVNX\"\n")),
          "launch URL: mode, app and stream id are untouched", r);

    r = LogRedactor::redact(
        QStringLiteral("Aborting unfinished request (timed out or app quitting) for \"https://203.0.113.5:47984/resume"
                       "?rikey=%1&rikeyid=77\"").arg(key.toUpper()), none);
    check(!r.contains(key, Qt::CaseInsensitive) && r.contains(QStringLiteral("?rikey=<redacted>&rikeyid=<redacted>\"")),
          "resume URL: key as the first parameter, upper-case hex", r);

    // 中繼隧道的識別碼是主機認人的依據，跟金鑰一樣不上傳；後面的參數要看得到
    r = LogRedactor::redact(
        QStringLiteral("Executing request: \"https://203.0.113.5:47984/launch?appid=1"
                       "&viplerelay_tunnels=tunnel-12345678-0011223344556677,udptun-12345678-8899aabbccddeeff&corever=1\""), none);
    check(!r.contains(QStringLiteral("0011223344556677")) && !r.contains(QStringLiteral("8899aabbccddeeff")) &&
              r.contains(QStringLiteral("viplerelay_tunnels=<redacted>&corever=1")),
          "launch URL: relay tunnel ids are masked", r);

    // Qt 的錯誤字串把整個網址帶在句子中間；使用者會把它貼進問題回報
    r = LogRedactor::redact(
        QStringLiteral("Error transferring https://host.example:47984/launch?appid=1&rikeyid=5&rikey=%1 - server replied: Bad Gateway")
            .arg(key), none);
    check(!r.contains(key) && r.endsWith(QStringLiteral("rikey=<redacted> - server replied: Bad Gateway")),
          "network error text: key at the end of the URL, the sentence continues", r);

    r = LogRedactor::redact(
        QStringLiteral("Executing request: \"http://203.0.113.5:47989/pair?uniqueid=0123456789ABCDEF&devicename=roth&updateState=1"
                       "&phrase=getservercert&salt=%1&clientcert=%2\"").arg(key, longHex), none);
    check(!r.contains(key) && !r.contains(QStringLiteral("2d2d2d")), "pair stage 1: salt and client certificate are masked", r);
    check(r.contains(QStringLiteral("phrase=getservercert&salt=<redacted>&clientcert=<redacted>\"")),
          "pair stage 1: the stage is still visible", r);

    const char* const stages[] = {"clientchallenge", "serverchallengeresp", "clientpairingsecret"};
    for (const char* stage : stages) {
        r = LogRedactor::redact(QStringLiteral("/pair?devicename=roth&updateState=1&%1=%2\"").arg(QString::fromLatin1(stage), longHex), none);
        check(!r.contains(QStringLiteral("2d2d2d")) && r.contains(QString::fromLatin1(stage) + QStringLiteral("=<redacted>\"")), stage, r);
    }

    r = LogRedactor::redact(QStringLiteral("{\"rikey\": \"%1\", \"rikeyid\":12, \"mode\":\"x\"}").arg(key), none);
    check(!r.contains(key) && r.contains(QStringLiteral("\"mode\":\"x\"")), "JSON form is masked", r);
    r = LogRedactor::redact(QStringLiteral("url=https%3A%2F%2Fh%2Flaunch%3Fappid%3D1%26rikey%3D%1 end").arg(key), none);
    check(!r.contains(key) && r.endsWith(QStringLiteral(" end")), "percent-encoded URL is masked", r);

    // 電腦名稱剛好是金鑰的一小段：名稱先遮會把值切開，後半段留在 log
    r = LogRedactor::redact(QStringLiteral("x?rikey=%1&a=beef").arg(key), QStringList {QStringLiteral("beef")});
    check(r == QStringLiteral("x?rikey=<redacted>&a=<redacted>"), "a secret name inside the key does not split it", r);

    // 寫檔端已經換成 REDACTED 的、再遮一次的，都維持同一個樣子
    const QString once = LogRedactor::redact(QStringLiteral("&rikey=REDACTED&rikeyid=REDACTED&x=1"), none);
    check(once == QStringLiteral("&rikey=<redacted>&rikeyid=<redacted>&x=1"), "already masked by the log writer", once);
    check(LogRedactor::redact(once, none) == once, "masking twice changes nothing", LogRedactor::redact(once, none));

    // 不該動的：別的字裡剛好有這幾個字母、空的欄位（不可以吃到下一行）
    const QString keep = QStringLiteral("basalt=5 rikeys=1 strikey=2 clientcertificate=3 salted water\n");
    check(LogRedactor::redact(keep, none) == keep, "longer words are left alone", LogRedactor::redact(keep, none));
    const QString empty = QStringLiteral("pair?salt=\n00:00:03 - next line\n");
    check(LogRedactor::redact(empty, none) == empty, "an empty field does not reach into the next line", LogRedactor::redact(empty, none));
}

int main()
{
    const QStringList none;

    QString r = LogRedactor::redact(QStringLiteral("connected to 203.0.113.5."), none);
    check(!r.contains(QStringLiteral("203.0.113.5")), "address before a sentence-ending period is masked", r);

    r = LogRedactor::redact(QStringLiteral("peer 203.0.113.5. Retrying"), none);
    check(!r.contains(QStringLiteral("203.0.113.5")), "address followed by period and space is masked", r);

    r = LogRedactor::redact(QStringLiteral("peer 203.0.113.5:47989 ok"), none);
    check(!r.contains(QStringLiteral("203.0.113.5")), "address with port is masked", r);

    r = LogRedactor::redact(QStringLiteral("version 1.2.3.4.5 build"), none);
    check(r.contains(QStringLiteral("1.2.3.4.5")), "five-part version number is left alone", r);

    r = LogRedactor::redact(QStringLiteral("value 203.0.113.5.7 end"), none);
    check(r.contains(QStringLiteral("203.0.113.5.7")), "dotted run with a digit after the period is not an address", r);

    keyFields();

    // §LOG-SHORT-NAME：短名稱只遮整詞；中文與底線相連照樣遮
    const QStringList shortName{QStringLiteral("essio")};
    r = LogRedactor::redact(QStringLiteral("session=3 essio-pc essio_x \u4f7f\u7528\u8005essio\u767b\u5165"), shortName);
    check(r == QStringLiteral("session=3 <redacted>-pc <redacted>_x \u4f7f\u7528\u8005<redacted>\u767b\u5165"), "short name only as a whole word", r);
    r = LogRedactor::redact(QStringLiteral("johnny2 host"), QStringList{QStringLiteral("johnny")});
    check(r == QStringLiteral("<redacted>2 host"), "longer name also inside a word", r);

    // §LOG-OWNER
    r = LogRedactor::redact(QStringLiteral("Request failed: 403 \"Cannot resume session owned by Living Room TV\""), none);
    check(r == QStringLiteral("Request failed: 403 \"Cannot resume session owned by <device>\""), "owner device name", r);
    r = LogRedactor::redact(QStringLiteral("status_message=\\\"Server in use by Bob's phone. Confirm takeover\\\" x=1"), none);
    check(r == QStringLiteral("status_message=\\\"Server in use by <device>. Confirm takeover\\\" x=1"), "busy device name", r);

    std::printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
