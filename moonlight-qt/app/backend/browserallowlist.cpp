#include "browserallowlist.h"

namespace BrowserAllowlist
{

const QStringList& domains()
{
    // 只列產品用到的網站；每一項都比對「等於或以 .網域 結尾」。
    // 頭盔上若有正常流程被擋，log 會有 "[VIPLE-PLAYER] browser blocked <種類> host=<host>"，照它補
    static const QStringList kDomains = {
        // 程式與文件點名的：YouTube 分頁本身。VideoBrowser.qml 的 homeUrl（https://www.youtube.com/）與網址列的搜尋
        // （/results?search_query=）、vrProbeScript 判斷的 youtube.com/watch、WebResolver::search() 產生的
        // https://www.youtube.com/watch?v=。後綴比對同時涵蓋 accounts.youtube.com、consent.youtube.com、m.、music. 等
        QStringLiteral("youtube.com"),
        // 程式與文件點名的：Google 帳號登入（docs/steam_frame_client.md：YouTube 分頁要能登入，
        // User-Agent 為此拿掉 QtWebEngine 字樣）
        QStringLiteral("accounts.google.com"),
        // Google 的 cookie 同意頁（未登入的歐盟地區開 YouTube 會先轉到這裡或 consent.youtube.com）
        QStringLiteral("consent.google.com"),
        // 以下依一般認知加上、頭盔上還沒驗證：YouTube 的分享短網址（伺服器轉址回 youtube.com），
        // 以及登入後 Google 偶爾插入的帳號確認頁（復原電話、安全性確認）
        QStringLiteral("youtu.be"),
        QStringLiteral("myaccount.google.com"),
        QStringLiteral("gds.google.com"),
    };
    return kDomains;
}

QString normalizedHost(const QUrl& url)
{
    // EncodeUnicode：host 以 ACE（punycode）回傳；QUrl 解析時已經做了 IDNA 對應（含全形字元、大小寫）
    QString host = url.host(QUrl::EncodeUnicode).toLower();
    if (host.endsWith(QLatin1Char('.'))) {
        host.chop(1);
    }
    return host;
}

static bool hostMatches(const QString& host, const QString& domain)
{
    if (host.isEmpty() || domain.isEmpty()) {
        return false;
    }
    if (host == domain) {
        return true;
    }
    // 只在點的邊界上比對後綴：".youtube.com"
    return host.size() > domain.size() + 1
        && host.endsWith(domain)
        && host.at(host.size() - domain.size() - 1) == QLatin1Char('.');
}

static int effectivePort(const QUrl& url)
{
    const QString scheme = url.scheme().toLower();
    const int def = scheme == QLatin1String("https") ? 443 : scheme == QLatin1String("http") ? 80 : -1;
    return url.port(def);
}

bool isAllowed(const QUrl& url, const QUrl& extraOrigin)
{
    if (!url.isValid() || url.isRelative()) {
        return false;
    }
    const QString scheme = url.scheme().toLower();

    // about:blank（新分頁、空白頁）；其他 about: 頁面不放行
    if (scheme == QLatin1String("about")) {
        return url.path() == QLatin1String("blank") && url.host().isEmpty() && !url.hasQuery();
    }

    // 帶使用者名稱／密碼的網址一律不放行（「網站名稱@別的主機」這種寫法容易看錯實際的 host）
    if (!url.userName().isEmpty() || !url.password().isEmpty()) {
        return false;
    }
    const QString host = normalizedHost(url);
    if (host.isEmpty()) {
        return false;
    }

    // dev（--dev-video url=）：命令列指定的那一個來源，scheme／host／埠完全相同才算
    if (extraOrigin.isValid() && !extraOrigin.isRelative()) {
        const QString extraHost = normalizedHost(extraOrigin);
        if (!extraHost.isEmpty() && extraOrigin.userName().isEmpty() && extraOrigin.password().isEmpty()
            && scheme == extraOrigin.scheme().toLower() && host == extraHost
            && effectivePort(url) == effectivePort(extraOrigin)) {
            return true;
        }
    }

    if (scheme != QLatin1String("https")) {
        return false;
    }
    if (effectivePort(url) != 443) {
        return false;
    }
    for (const QString& domain : domains()) {
        if (hostMatches(host, domain)) {
            return true;
        }
    }
    return false;
}

} // namespace BrowserAllowlist
