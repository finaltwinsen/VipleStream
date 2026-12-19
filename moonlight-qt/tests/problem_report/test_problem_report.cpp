// 桌面版問題回報（§VIPLE-REPORT）的離線測試：
//   - §REPORT-TOKEN：LogRedactor 的 token 欄位、Authorization／Bearer（backend/logredactor.cpp）
//   - IssueSanitizer（backend/issuesanitizer.cpp，原 ProblemReporter::sanitizeForIssue）與 §REPORT-OWNER
//   - QR 產生器（backend/qrcodegen.cpp）：版本選擇、格式資訊、影像的整數倍與白邊、黃金樣本
// 需要 QtCore 與 QtGui（QImage）；由 run_tests.ps1 跟上面三個 .cpp 一起編，不開視窗。
#include "issuesanitizer.h"
#include "logredactor.h"
#include "qrcodegen.h"

#include <QDebug>
#include <QImage>

#include <cstdint>
#include <cstdio>

static int g_fail = 0;
static int g_checks = 0;

static void check(bool ok, const char* what, const QString& got = QString())
{
    ++g_checks;
    if (!ok) {
        ++g_fail;
        std::printf("FAIL: %s -> \"%s\"\n", what, got.toUtf8().constData());
    }
}

static const QString kTok = QStringLiteral("0123456789abcdef0123456789abcdef");  // 32 字元十六進位，跟主機發的 token 同長度
static const QString kTokPrefix = QStringLiteral("01234567") + QChar(0x2026);

static void tokenFields()
{
    const QStringList none;
    QString r;

    r = LogRedactor::redact(QStringLiteral("queued token=%1 dir=in\n").arg(kTok), none);
    check(r == QStringLiteral("queued token=%1 dir=in\n").arg(kTokPrefix), "token=: keeps the first 8 characters", r);

    r = LogRedactor::redact(QStringLiteral("{\"kind\":\"download\",\"token\":\"%1\",\"size\":5}").arg(kTok), none);
    check(r == QStringLiteral("{\"kind\":\"download\",\"token\":\"%1\",\"size\":5}").arg(kTokPrefix), "JSON token", r);

    r = LogRedactor::redact(QStringLiteral("{\"token\": \"%1\"}").arg(kTok.toUpper()), none);
    check(!r.contains(kTok, Qt::CaseInsensitive) && r.startsWith(QStringLiteral("{\"token\": \"01234567")), "JSON token with a space, upper-case", r);

    // qDebug 印 QByteArray 時會把引號跳脫成 \"（filetransferclient.cpp 的 "[VIPLE-XFER] poll bad JSON body" 那行）
    {
        const QByteArray body = QStringLiteral("{\"cmds\":[{\"kind\":\"download\",\"token\":\"%1\"}] tail").arg(kTok).toUtf8();
        QString line;
        {
            QDebug d(&line);
            d << "[VIPLE-XFER] poll bad JSON body" << body;
        }
        check(line.contains(kTok), "qDebug line carries the full token before masking", line);
        r = LogRedactor::redact(line, none);
        check(!r.contains(kTok) && r.contains(QStringLiteral("\\\"token\\\":\\\"") + kTokPrefix), "qDebug-escaped JSON token", r);
    }
    r = LogRedactor::redact(QStringLiteral("token='%1' next").arg(kTok), none);
    check(r == QStringLiteral("token='%1' next").arg(kTokPrefix), "single-quoted token", r);
    r = LogRedactor::redact(QStringLiteral("hdr \\\"Authorization\\\": \\\"Bearer abcdefghijklmnop\\\""), none);
    check(!r.contains(QStringLiteral("abcdefghijklmnop")), "escaped Authorization header", r);

    r = LogRedactor::redact(QStringLiteral("GET https://h.example:47990/transfer/blob?token=%1&offset=65536 failed").arg(kTok), none);
    check(r == QStringLiteral("GET https://h.example:47990/transfer/blob?token=%1&offset=65536 failed").arg(kTokPrefix), "URL parameter", r);

    r = LogRedactor::redact(QStringLiteral("u=https%3A%2F%2Fh%2Ftransfer%2Fblob%3Ftoken%3D%1 end").arg(kTok), none);
    check(!r.contains(kTok) && r.endsWith(QStringLiteral(" end")), "percent-encoded URL parameter", r);

    r = LogRedactor::redact(QStringLiteral("list_dir query_id=%1").arg(kTok), none);
    check(r == QStringLiteral("list_dir query_id=%1").arg(kTokPrefix), "query_id", r);

    // 已經只剩前 8 碼的（filetransferclient.cpp 的 redactToken 經 qDebug 輸出的樣子）、短值、佔位字：都不變
    const QString already = QStringLiteral("[VIPLE-XFER] download started token= \"%1\" size= 5\n").arg(kTokPrefix);
    check(LogRedactor::redact(already, none) == already, "8-character prefix from redactToken stays", LogRedactor::redact(already, none));
    const QString shortOnes = QStringLiteral("queued token=t file=a.txt token= \"<empty>\" token=<redacted> token=abcd1234\n");
    check(LogRedactor::redact(shortOnes, none) == shortOnes, "short values and placeholders stay", LogRedactor::redact(shortOnes, none));
    const QString once = LogRedactor::redact(QStringLiteral("token=%1").arg(kTok), none);
    check(LogRedactor::redact(once, none) == once, "masking twice changes nothing", LogRedactor::redact(once, none));

    r = LogRedactor::redact(QStringLiteral("curl -H \"Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.c2lnbmF0dXJl\" x"), none);
    check(r == QStringLiteral("curl -H \"Authorization: Bearer <redacted>\" x"), "Authorization: Bearer", r);
    r = LogRedactor::redact(QStringLiteral("authorization=token ghp_abcdefghijklmnopqrstuvwxyz0123"), none);
    check(r == QStringLiteral("authorization=token <redacted>"), "authorization=token", r);
    r = LogRedactor::redact(QStringLiteral("sent Bearer abcdefghijklmnopqrstuv to the server"), none);
    check(r == QStringLiteral("sent Bearer <redacted> to the server"), "bare Bearer", r);

    r = LogRedactor::redact(QStringLiteral("cb?access_token=ya29.a0Af&refresh_token=1//0g&state=ok \"api_key\": \"k1\""), none);
    check(r == QStringLiteral("cb?access_token=<redacted>&refresh_token=<redacted>&state=ok \"api_key\": \"<redacted>\""),
          "access_token, refresh_token and api_key are masked whole", r);

    // 不該動的
    const QString keep = QStringLiteral("error=invalid_token csrf_token=abcdefghijkl tokens=12345678901 the bearer of news "
                                        "[VIPLE-LOGDROP] auto trigger=crash skipped disabled\n");
    check(LogRedactor::redact(keep, none) == keep, "other words are left alone", LogRedactor::redact(keep, none));
    const QString empty = QStringLiteral("token=\n00:00:03 - next line\n");
    check(LogRedactor::redact(empty, none) == empty, "an empty token does not reach into the next line", LogRedactor::redact(empty, none));

    // 名稱剛好是 token 的一小段：token 先處理，完整的值不會因為被名稱切開而留下
    r = LogRedactor::redact(QStringLiteral("token=%1").arg(kTok), QStringList {QStringLiteral("cdef")});
    check(!r.contains(kTok) && !r.contains(QStringLiteral("89abcdef0123")), "a secret name inside the token does not split it", r);
}

static void issueSanitizer()
{
    const QStringList secrets {QStringLiteral("GAMING-RIG"), QStringLiteral("alice")};
    QString r;

    // 使用者把 2.1.37 以前主機的 log 貼進描述
    r = IssueSanitizer::sanitize(QStringLiteral("queued token=%1 owner=Kid's iPad (2) file=a.txt").arg(kTok), secrets);
    check(r == QStringLiteral("queued token=%1 owner=<name> file=a.txt").arg(kTokPrefix), "pasted host line: token and owner", r);
    r = IssueSanitizer::sanitize(QStringLiteral("session prior_owner=Living Room PC  \nnext"), secrets);
    check(r == QStringLiteral("session prior_owner=<name>  \nnext"), "prior_owner to the end of the line", r);
    const QString ownerKeep = QStringLiteral("owner= co_owner=x basowner=y");
    check(IssueSanitizer::sanitize(ownerKeep, secrets) == QStringLiteral("owner= co_owner=x basowner=y"),
          "empty owner and longer keys stay", IssueSanitizer::sanitize(ownerKeep, secrets));

    r = IssueSanitizer::sanitize(QStringLiteral("Authorization: Bearer abcdefghijklmnopqrstuvwxyz"), secrets);
    check(r == QStringLiteral("Authorization: Bearer <redacted>"), "issue text: Bearer", r);

    // 原有的規則（抽出來之前就有，行為不變）
    r = IssueSanitizer::sanitize(QStringLiteral("crash in C:\\Users\\Bob Smith\\AppData\\Local\\VipleStream\\x.log"), secrets);
    check(!r.contains(QStringLiteral("Bob")) && !r.contains(QStringLiteral("Smith")), "Windows profile path", r);
    r = IssueSanitizer::sanitize(QStringLiteral("see /home/carol/.config/VipleStream"), secrets);
    check(!r.contains(QStringLiteral("carol")), "Linux home path", r);
    r = IssueSanitizer::sanitize(QStringLiteral("id 123e4567-e89b-12d3-a456-426614174000 uniqueid=0123456789ABCDEF serial: X1"), secrets);
    check(r.contains(QStringLiteral("<uuid>")) && !r.contains(QStringLiteral("0123456789ABCDEF")) && !r.contains(QStringLiteral("X1")),
          "uuid, uniqueid and serial", r);
    r = IssueSanitizer::sanitize(QStringLiteral("token ghp_ABCDEFGHIJKLMNOPQRSTUV0123456789"), secrets);
    check(r == QStringLiteral("token <token>"), "GitHub token", r);
    r = IssueSanitizer::sanitize(QStringLiteral("gaming-rig at 203.0.113.5 and 192.168.1.20, mac aa:bb:cc:dd:ee:ff, bob@example.com, alice"), secrets);
    check(!r.contains(QStringLiteral("gaming-rig"), Qt::CaseInsensitive) && !r.contains(QStringLiteral("203.0.113.5")) &&
              r.contains(QStringLiteral("192.168.x.x")) && r.contains(QStringLiteral("aa:bb:cc:xx:xx:xx")) && r.contains(QStringLiteral("<email>")) &&
              !r.contains(QStringLiteral("alice")),
          "host name, IP, MAC, e-mail and user name", r);
    const QString plain = QStringLiteral("Windows 11 / x86_64; NVIDIA GeForce RTX 4070 (32.0.15.6094); 1920x1080 @ 60fps, HEVC, 20 Mbps");
    check(IssueSanitizer::sanitize(plain, secrets) == plain, "environment summary stays readable", IssueSanitizer::sanitize(plain, secrets));
}

// ---- QR ----

static uint32_t fnv1a(const std::vector<uint8_t>& v)
{
    uint32_t h = 2166136261u;
    for (uint8_t b : v) {
        h = (h ^ b) * 16777619u;
    }
    return h;
}

static QByteArray asciiOfLength(int n)
{
    QByteArray base("https://github.com/finaltwinsen/VipleStream/issues/new?template=bug_report.yml&labels=bug%2Cfrom-app&platform=x&d=");
    while (base.size() < n) {
        base.append('a');
    }
    return base.left(n);
}

// 讀左上角那一份格式資訊（15 bit），回傳去掉遮罩前的值；第二份要一樣
static int readFormat(const QrCodeGen::Matrix& m, int* second)
{
    int a = 0;
    for (int i = 0; i <= 5; ++i) a |= (m.get(8, i) ? 1 : 0) << i;
    a |= (m.get(8, 7) ? 1 : 0) << 6;
    a |= (m.get(8, 8) ? 1 : 0) << 7;
    a |= (m.get(7, 8) ? 1 : 0) << 8;
    for (int i = 9; i < 15; ++i) a |= (m.get(14 - i, 8) ? 1 : 0) << i;
    int b = 0;
    for (int i = 0; i < 8; ++i) b |= (m.get(m.size - 1 - i, 8) ? 1 : 0) << i;
    for (int i = 8; i < 15; ++i) b |= (m.get(8, m.size - 15 + i) ? 1 : 0) << i;
    *second = b;
    return a;
}

static void qrCode()
{
    // 版本（邊長 = 版本×4+17）：ECC L、Byte mode。450 是 ProblemReporter::kQrMaxUrlLength
    struct Case { int len; int size; };
    const Case cases[] = {{17, 21}, {100, 37}, {213, 53}, {243, 57}, {450, 73}, {858, 97}};
    for (const Case& c : cases) {
        const QrCodeGen::Matrix m = QrCodeGen::encodeBytes(asciiOfLength(c.len));
        check(m.size == c.size, "version for a given length", QString::number(c.len) + QStringLiteral(" -> ") + QString::number(m.size));
        int second = 0;
        const int fmt = readFormat(m, &second) ^ 0x5412;
        check(fmt == (second ^ 0x5412), "both format copies agree", QString::number(c.len));
        check(((fmt >> 13) & 3) == 1, "format says ECC level L", QString::number(fmt, 2));
        int rem = fmt >> 10;
        for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
        check((((fmt >> 10) << 10) | rem) == fmt, "format BCH code is valid", QString::number(fmt, 2));
        check(m.get(8, m.size - 8), "dark module", QString::number(c.len));
    }
    check(QrCodeGen::encodeBytes(asciiOfLength(859)).size == 0, "past version 20 capacity gives an empty matrix");

    // 黃金樣本：這段網址在 2.1.40 產生的模組。做法變了這裡會失敗，改黃金值之前先用離線解碼器（zxing-cpp、
    // OpenCV QRCodeDetector）解回原文確認，見 run_tests.ps1 的說明。
    const QString golden = QStringLiteral("https://github.com/finaltwinsen/VipleStream/issues/new?template=bug_report.yml"
                                          "&labels=bug,from-app&title=[Bug]&platform=Steam%20Frame%20(VR)"
                                          "&versions=client%202.1.40%20/%20server%202.1.40&logdrop_code=LD-ABCD-1234");
    const QrCodeGen::Matrix gm = QrCodeGen::encodeText(golden);
    std::printf("golden size=%d fnv=0x%08x\n", gm.size, fnv1a(gm.modules));
    check(gm.size == 53 && fnv1a(gm.modules) == 0x61d8ad87u, "golden module pattern", QString::number(fnv1a(gm.modules), 16));

    // 影像：每個模組剛好 scale×scale 像素、四周 4 個模組的白邊、只有純黑與純白
    const int scale = 6;
    const QImage img = QrCodeGen::toImage(golden, scale, 4);
    check(img.width() == (gm.size + 8) * scale && img.height() == img.width(), "image is an exact multiple of the module count");
    bool bw = true;
    bool quietWhite = true;
    bool matches = true;
    for (int y = 0; y < img.height(); ++y) {
        for (int x = 0; x < img.width(); ++x) {
            const QRgb p = img.pixel(x, y);
            if (p != 0xFF000000u && p != 0xFFFFFFFFu) bw = false;
            const int mx = x / scale - 4;
            const int my = y / scale - 4;
            const bool inQuiet = mx < 0 || my < 0 || mx >= gm.size || my >= gm.size;
            if (inQuiet && p != 0xFFFFFFFFu) quietWhite = false;
            if (!inQuiet && (p == 0xFF000000u) != gm.get(mx, my)) matches = false;
        }
    }
    check(bw, "only pure black and white");
    check(quietWhite, "4-module quiet zone is white");
    check(matches, "every pixel matches its module (dark = black)");
}

int main()
{
    tokenFields();
    issueSanitizer();
    qrCode();
    std::printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
