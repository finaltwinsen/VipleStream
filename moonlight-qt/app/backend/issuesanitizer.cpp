#include "issuesanitizer.h"

#include "logredactor.h"

#include <QRegularExpression>

namespace {

bool isIdentStart(QChar c)
{
    const ushort u = c.unicode();
    return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '_';
}

bool isIdentChar(QChar c)
{
    const ushort u = c.unicode();
    return isIdentStart(c) || (u >= '0' && u <= '9');
}

bool isBlank(QChar c)
{
    return c == QLatin1Char(' ') || c == QLatin1Char('\t');
}

// text[p] 是不是同一行下一個「識別字=」欄位的開頭（跟 Sunshine/src/logdrop.cpp 的 field_starts_at 一樣）
bool fieldStartsAt(const QString& text, int p)
{
    const int n = text.size();
    if (p >= n || !isIdentStart(text.at(p))) {
        return false;
    }
    while (p < n && isIdentChar(text.at(p))) {
        ++p;
    }
    return p < n && text.at(p) == QLatin1Char('=');
}

// §REPORT-OWNER：主機 log 的 owner=／prior_owner= 是配對裝置的名稱（例如「Kid's iPad (2)」）。主機的匿名 log
// 會把它換成 <name>（Sunshine/src/logdrop.cpp 的 redact_structural），使用者把主機 log 貼進問題回報時卻原樣
// 進公開的 GitHub issue；這台 client 不知道別台裝置的名稱，祕密字比對也遮不到。規則照主機端：值到行尾，或同一行
// 下一個「空白＋識別字=」欄位之前；尾端空白不算名稱。只用在問題回報：client 自己的 log 有 owner=stream window、
// owner=<uid> 這種診斷值，不經過這裡。
QString redactOwnerFields(const QString& text)
{
    static const QString kKeys[] = {QStringLiteral("prior_owner="), QStringLiteral("owner=")};
    const int n = text.size();
    QString out;
    out.reserve(n);
    int i = 0;
    while (i < n) {
        bool hit = false;
        const bool boundary = i == 0 || !isIdentChar(text.at(i - 1));
        if (boundary) {
            for (const QString& key : kKeys) {
                if (n - i <= key.size() || text.mid(i, key.size()) != key) {
                    continue;
                }
                const int valueStart = i + key.size();
                int end = valueStart;
                while (end < n && text.at(end) != QLatin1Char('\n') && text.at(end) != QLatin1Char('\r')) {
                    if (isBlank(text.at(end))) {
                        int after = end;
                        while (after < n && isBlank(text.at(after))) {
                            ++after;
                        }
                        if (fieldStartsAt(text, after)) {
                            break;
                        }
                        end = after;
                        continue;
                    }
                    ++end;
                }
                while (end > valueStart && isBlank(text.at(end - 1))) {
                    --end;
                }
                out.append(key);
                if (end > valueStart) {
                    out.append(QStringLiteral("<name>"));
                }
                i = end;
                hit = true;
                break;
            }
        }
        if (!hit) {
            out.append(text.at(i));
            ++i;
        }
    }
    return out;
}

} // namespace

QString IssueSanitizer::sanitize(const QString& text, const QStringList& extraSecrets)
{
    QString s = LogRedactor::redact(text, extraSecrets);

    // 額外移除含帳號路徑、UUID、配對與序號等可能誤貼入描述的欄位
    static const QRegularExpression kWinUserPath(
        QStringLiteral("[A-Za-z]:\\\\Users\\\\[^\\\\\\s]+(?:\\\\[^\\s]*)?"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kUnixHomePath(
        QStringLiteral("(?:^|\\s)(?:/home/|/Users/)[^/\\s]+(?:/[^\\s]*)?"));
    static const QRegularExpression kUuid(
        QStringLiteral("\\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\b"));
    static const QRegularExpression kPinToken(
        QStringLiteral("\\b(?:uniqueid|cert|steam_?id|serial)\\s*[:=]\\s*\\S+"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kGithubToken(
        QStringLiteral("\\b(?:ghp|gho|ghu|ghs|ghr|github_pat)_[A-Za-z0-9_]{10,}\\b"));

    s.replace(kWinUserPath, QStringLiteral("<path>"));
    s.replace(kUnixHomePath, QStringLiteral(" <path>"));
    s.replace(kUuid, QStringLiteral("<uuid>"));
    s.replace(kPinToken, QStringLiteral("<redacted>"));
    s.replace(kGithubToken, QStringLiteral("<token>"));
    return redactOwnerFields(s);  // §REPORT-OWNER
}
