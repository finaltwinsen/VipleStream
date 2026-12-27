#include "logredactor.h"

#include <QRegularExpression>

#include <algorithm>
#include <vector>

namespace {

bool isDigit(QChar c)
{
    const ushort u = c.unicode();
    return u >= '0' && u <= '9';
}

bool isHexLetter(QChar c)
{
    const ushort u = c.unicode();
    return (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F');
}

bool isHex(QChar c)
{
    return isDigit(c) || isHexLetter(c);
}

bool isIdent(QChar c)
{
    const ushort u = c.unicode();
    return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || isDigit(c) || u == '_';
}

bool isScopeChar(QChar c)
{
    const ushort u = c.unicode();
    return isIdent(c) || u == '.' || u == '-' || u == '~';
}

// §LOGDROP：前後還黏著數字或點時，多半是版號，不是一組 IP。
int matchIpv4(const QString& text, int start, bool checkBefore)
{
    const int n = text.size();
    if (start >= n || !isDigit(text.at(start))) {
        return -1;
    }
    if (checkBefore && start > 0) {
        const QChar prev = text.at(start - 1);
        if (isDigit(prev) || prev == QLatin1Char('.')) {
            return -1;
        }
    }
    int i = start;
    for (int group = 0; group < 4; ++group) {
        if (i >= n || !isDigit(text.at(i))) {
            return -1;
        }
        int value = 0;
        int digits = 0;
        while (i < n && isDigit(text.at(i))) {
            if (digits == 3) {
                return -1;
            }
            value = value * 10 + (text.at(i).unicode() - '0');
            ++digits;
            ++i;
        }
        if (digits == 0 || value > 255) {
            return -1;
        }
        if (group < 3) {
            if (i >= n || text.at(i) != QLatin1Char('.')) {
                return -1;
            }
            ++i;
        }
    }
    if (i < n) {
        const QChar next = text.at(i);
        // §REVIEW-1213 M10：句尾的句點（「connected to 203.0.113.5.」）原本讓整個位址不被遮。
        // 只有「句點後面接數字」（1.2.3.4.5 這種版號）才不算位址
        if (isDigit(next) ||
                (next == QLatin1Char('.') && i + 1 < n && isDigit(text.at(i + 1)))) {
            return -1;
        }
    }
    return i;
}

QString maskIpv4(const QString& token)
{
    QStringList parts;
    int piece = 0;
    for (int i = 0; i <= token.size(); ++i) {
        if (i == token.size() || token.at(i) == QLatin1Char('.')) {
            parts.append(token.mid(piece, i - piece));
            piece = i + 1;
        }
    }
    if (parts.size() != 4) {
        return QStringLiteral("<ip>");
    }
    int value[4];
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        value[i] = parts.at(i).toInt(&ok);
        if (!ok) {
            return QStringLiteral("<ip>");
        }
    }
    if (value[0] == 127 || (value[0] == 0 && value[1] == 0 && value[2] == 0 && value[3] == 0)) {
        return token;
    }
    const bool local = value[0] == 10
            || (value[0] == 172 && value[1] >= 16 && value[1] <= 31)
            || (value[0] == 192 && value[1] == 168)
            || (value[0] == 100 && value[1] >= 64 && value[1] <= 127)
            || (value[0] == 169 && value[1] == 254);
    if (local) {
        return parts.at(0) + QLatin1Char('.') + parts.at(1) + QStringLiteral(".x.x");
    }
    return QStringLiteral("<ip>");
}

int macEnd(const QString& text, int start)
{
    const int n = text.size();
    if (start + 17 > n || !isHex(text.at(start))) {
        return -1;
    }
    const QChar sep = text.at(start + 2);
    if (sep != QLatin1Char(':') && sep != QLatin1Char('-')) {
        return -1;
    }
    if (start > 0) {
        const QChar prev = text.at(start - 1);
        if (isHex(prev) || prev == sep) {
            return -1;
        }
    }
    for (int group = 0; group < 6; ++group) {
        const int at = start + group * 3;
        if (!isHex(text.at(at)) || !isHex(text.at(at + 1))) {
            return -1;
        }
        if (group < 5 && text.at(at + 2) != sep) {
            return -1;
        }
    }
    const int end = start + 17;
    if (end < n) {
        const QChar next = text.at(end);
        if (isHex(next) || next == sep) {
            return -1;
        }
    }
    return end;
}

QString maskMac(const QString& token)
{
    const QChar sep = token.at(2);
    return token.left(8) + sep + QStringLiteral("xx") + sep + QStringLiteral("xx") + sep + QStringLiteral("xx");
}

bool ipv6TailBoundary(const QString& text, int end)
{
    if (end >= text.size()) {
        return true;
    }
    const QChar after = text.at(end);
    if (after == QLatin1Char('%')) {
        return true;
    }
    if (after == QLatin1Char('.')) {
        return end + 1 >= text.size() || !isDigit(text.at(end + 1));
    }
    return !isHex(after) && after != QLatin1Char(':');
}

// §LOGDROP：logcat 的 12:34:56 沒有 a–f，也沒有 ::。再擋一次純時間。
bool isClockTime(const QString& token)
{
    const int n = token.size();
    int i = 0;
    int digits = 0;
    while (i < n && digits < 2 && isDigit(token.at(i))) {
        ++digits;
        ++i;
    }
    if (digits < 1 || i >= n || token.at(i) != QLatin1Char(':')) {
        return false;
    }
    ++i;
    digits = 0;
    while (i < n && digits < 2 && isDigit(token.at(i))) {
        ++digits;
        ++i;
    }
    if (digits != 2 || i >= n || token.at(i) != QLatin1Char(':')) {
        return false;
    }
    ++i;
    digits = 0;
    while (i < n && digits < 2 && isDigit(token.at(i))) {
        ++digits;
        ++i;
    }
    return digits == 2 && i == n;
}

int ipv6End(const QString& text, int start)
{
    const int n = text.size();
    if (start >= n) {
        return -1;
    }
    // §LOGDROP：Class::method 這種堆疊也有兩個冒號。緊貼識別字時不是 IPv6。
    if (start > 0) {
        const QChar prev = text.at(start - 1);
        if (isIdent(prev)) {
            return -1;
        }
        // §REVIEW-1215 R046：key:address 格式的第一個十六進位字元前面是欄位分隔冒號，
        // 不是 IPv6 內部冒號；只有冒號前面緊接十六進位／冒號時才當成延續而拒絕
        if (prev == QLatin1Char(':')) {
            const bool continuation = start >= 2 &&
                    (isHex(text.at(start - 2)) || text.at(start - 2) == QLatin1Char(':'));
            if (continuation) {
                return -1;
            }
        }
    }
    int i = start;
    int colons = 0;
    int groups = 0;
    bool compressed = false;
    const QChar first = text.at(i);
    if (first == QLatin1Char(':')) {
        if (i + 1 >= n || text.at(i + 1) != QLatin1Char(':')) {
            return -1;
        }
        compressed = true;
        colons = 2;
        i += 2;
        if (i < n && text.at(i) == QLatin1Char(':')) {
            return -1;
        }
    }
    else if (!isHex(first)) {
        return -1;
    }

    if (i < n && text.at(i) != QLatin1Char('%')) {
        while (i < n) {
            if (isDigit(text.at(i)) && colons > 0 && i > start && text.at(i - 1) == QLatin1Char(':')) {
                const int v4 = matchIpv4(text, i, false);
                if (v4 > i && ipv6TailBoundary(text, v4)) {
                    groups += 2;
                    i = v4;
                    break;
                }
            }
            int digits = 0;
            while (i < n && digits < 4 && isHex(text.at(i))) {
                ++digits;
                ++i;
            }
            if (digits == 0) {
                if (compressed && i > start && text.at(i - 1) == QLatin1Char(':')) {
                    break;
                }
                return -1;
            }
            if (i < n && isHex(text.at(i))) {
                return -1;
            }
            ++groups;
            if (i < n && text.at(i) == QLatin1Char(':')) {
                if (i + 1 < n && text.at(i + 1) == QLatin1Char(':')) {
                    if (compressed) {
                        return -1;
                    }
                    compressed = true;
                    colons += 2;
                    i += 2;
                    if (i < n && text.at(i) == QLatin1Char(':')) {
                        return -1;
                    }
                    if (i >= n) {
                        break;
                    }
                    continue;
                }
                if (i + 1 >= n) {
                    return -1;
                }
                ++colons;
                ++i;
                continue;
            }
            break;
        }
    }

    if (colons < 2) {
        return -1;
    }
    // §LOGDROP：不滿八組、又沒有 :: 的十六進位不是 IPv6。
    // §REVIEW-1215 R046：八組全為十進位數字仍是合法 IPv6，不可再用 hexLetter 排除；
    // 純時間格式由下方的 isClockTime() 排除
    if (!compressed) {
        if (groups != 8) {
            return -1;
        }
    }
    else if (groups > 7) {
        return -1;
    }
    if (isClockTime(text.mid(start, i - start))) {
        return -1;
    }
    if (i < n && text.at(i) == QLatin1Char('%')) {
        const int scope = i + 1;
        int j = scope;
        while (j < n && isScopeChar(text.at(j))) {
            ++j;
        }
        // §REVIEW-1215 SV-R046：'%' 後面沒有 scope 字元（位址被截斷、或 '%' 是百分比／格式字串）時不再作廢整個位址，
        // 把 '%' 留在原文當結尾邊界，位址本身照樣遮罩
        if (j > scope) {
            i = j;
        }
    }
    if (i < n) {
        const QChar next = text.at(i);
        if (isHex(next) || next == QLatin1Char(':')) {
            return -1;
        }
        // §LOGDROP：句點可以當結尾。點後面還有數字就是更長的點分字串，不要從中間切。
        if (next == QLatin1Char('.') && i + 1 < n && isDigit(text.at(i + 1))) {
            return -1;
        }
    }
    if (i <= start) {
        return -1;
    }
    return i;
}

QString ipv6Replacement(const QString& token)
{
    const int scope = token.indexOf(QLatin1Char('%'));
    const QString address = scope < 0 ? token : token.left(scope);
    // §LOGDROP：::1 是本機迴圈，不是外洩位址。scope 只標介面，一樣留著。
    if (address == QLatin1String("::1")) {
        return token;
    }
    return QStringLiteral("<ipv6>");
}

QString redactStructured(const QString& text)
{
    QString out;
    out.reserve(text.size());
    int i = 0;
    const int n = text.size();
    while (i < n) {
        const QChar c = text.at(i);
        if (isHex(c)) {
            const int mac = macEnd(text, i);
            if (mac > i) {
                out.append(maskMac(text.mid(i, mac - i)));
                i = mac;
                continue;
            }
            const int v6 = ipv6End(text, i);
            if (v6 > i) {
                out.append(ipv6Replacement(text.mid(i, v6 - i)));
                i = v6;
                continue;
            }
            if (isDigit(c)) {
                const int v4 = matchIpv4(text, i, true);
                if (v4 > i) {
                    out.append(maskIpv4(text.mid(i, v4 - i)));
                    i = v4;
                    continue;
                }
            }
        }
        else if (c == QLatin1Char(':')) {
            const int v6 = ipv6End(text, i);
            if (v6 > i) {
                out.append(ipv6Replacement(text.mid(i, v6 - i)));
                i = v6;
                continue;
            }
        }
        out.append(c);
        ++i;
    }
    return out;
}

QString redactEmails(const QString& text)
{
    // §REVIEW-1215 R046：網域改成也接受 IPv4 字面值與 [IPv6] 位址形式；並在結構化 IP 遮罩之前執行，
    // 否則以 IP 為網域的 email 會先被遮成改寫後的 IP，email 正則對不上而把本地部分留下
    const QRegularExpression email(
            QStringLiteral("(?<![A-Z0-9._%+-])[A-Z0-9._%+-]+@(?:\\[[0-9A-Z:.%_\\-]+\\]|[0-9]{1,3}(?:\\.[0-9]{1,3}){3}|[A-Z0-9-]+(?:\\.[A-Z0-9-]+)*\\.[A-Z]{2,})(?![A-Z0-9])"),
            QRegularExpression::CaseInsensitiveOption);
    QString out;
    out.reserve(text.size());
    int cursor = 0;
    QRegularExpressionMatchIterator it = email.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        out.append(text.mid(cursor, match.capturedStart() - cursor));
        out.append(QStringLiteral("<email>"));
        cursor = match.capturedEnd();
    }
    out.append(text.mid(cursor));
    return out;
}

bool regionEqualsIgnoreCase(const QString& text, int at, const QString& needle)
{
    const int n = needle.size();
    for (int k = 0; k < n; ++k) {
        if (text.at(at + k).toLower() != needle.at(k).toLower()) {
            return false;
        }
    }
    return true;
}

int indexOfIgnoreCase(const QString& text, const QString& needle, int from)
{
    const int last = text.size() - needle.size();
    for (int i = from; i <= last; ++i) {
        if (regionEqualsIgnoreCase(text, i, needle)) {
            return i;
        }
    }
    return -1;
}

bool rangeTaken(const std::vector<char>& taken, int start, int end)
{
    for (int i = start; i < end; ++i) {
        if (taken[static_cast<size_t>(i)]) {
            return true;
        }
    }
    return false;
}

// §STREAM-ID：32 字元集（不含 0／O／1／I）。電腦名稱當子字串時會把編號遮掉，這兩個位置要跳過。
bool streamIdChar(QChar c)
{
    const ushort u = c.unicode();
    if (u >= '2' && u <= '9') {
        return true;
    }
    return u >= 'A' && u <= 'Z' && u != 'I' && u != 'O';
}

bool streamIdAt(const QString& text, int at)
{
    if (at < 0 || at + 12 > text.size()) {
        return false;
    }
    for (int k = 0; k < 12; ++k) {
        if (!streamIdChar(text.at(at + k))) {
            return false;
        }
    }
    return at + 12 == text.size() || !streamIdChar(text.at(at + 12));
}

struct StreamIdSpan {
    int begin;
    int end;
};

std::vector<StreamIdSpan> streamIdSpans(const QString& text)
{
    std::vector<StreamIdSpan> spans;
    for (int i = 0; i < text.size();) {
        const int eol = text.indexOf(QLatin1Char('\n'), i);
        const int lineEnd = eol < 0 ? text.size() : eol;
        const QString line = text.mid(i, lineEnd - i);
        if (line.contains(QStringLiteral("[VIPLE-STREAM-ID]"))) {
            int p = 0;
            while (p < line.size()) {
                const int at = line.indexOf(QStringLiteral("id="), p);
                if (at < 0) {
                    break;
                }
                if (streamIdAt(text, i + at + 3)) {
                    spans.push_back(StreamIdSpan {i + at + 3, i + at + 3 + 12});
                }
                p = at + 3;
            }
        }
        else if (line.startsWith(QStringLiteral("# streams:"))) {
            int j = line.indexOf(QLatin1Char(':'));
            if (j >= 0) {
                ++j;
                while (j < line.size()) {
                    while (j < line.size() && (line.at(j) == QLatin1Char(' ') || line.at(j) == QLatin1Char(','))) {
                        ++j;
                    }
                    if (streamIdAt(text, i + j)) {
                        spans.push_back(StreamIdSpan {i + j, i + j + 12});
                    }
                    while (j < line.size() && line.at(j) != QLatin1Char(',') && line.at(j) != QLatin1Char(' ')) {
                        ++j;
                    }
                }
            }
        }
        if (eol < 0) {
            break;
        }
        i = eol + 1;
    }
    return spans;
}

bool spanOverlaps(const std::vector<StreamIdSpan>& spans, int begin, int end)
{
    for (const StreamIdSpan& sp : spans) {
        if (begin < sp.end && end > sp.begin) {
            return true;
        }
    }
    return false;
}

QString redactSecrets(const QString& text, const QStringList& extraSecrets)
{
    if (extraSecrets.isEmpty() || text.isEmpty()) {
        return text;
    }
    QStringList secrets;
    secrets.reserve(extraSecrets.size());
    for (const QString& secret : extraSecrets) {
        // §LOGDROP：空字串不遮。§REVIEW-1127 qt_ui #13：原本短於 3 的整個略過，1～2 字元的電腦名稱、使用者名稱
        // 會原樣上傳；現在照收，但只在整詞（前後不是字母或數字）時才遮，不會把內文打散（見下面）
        if (!secret.isEmpty()) {
            secrets.append(secret);
        }
    }
    if (secrets.isEmpty()) {
        return text;
    }
    // §LOGDROP：短名稱先換的話，長名稱會被切碎，電腦名稱就留在 log 裡。
    std::stable_sort(secrets.begin(), secrets.end(), [](const QString& left, const QString& right) {
        return left.size() > right.size();
    });
    const auto protectedSpans = streamIdSpans(text);
    const int n = text.size();
    std::vector<char> taken(static_cast<size_t>(n), 0);
    std::vector<int> endAt(static_cast<size_t>(n), -1);
    std::vector<int> starts;
    for (const QString& secret : secrets) {
        int from = 0;
        while (from <= n - secret.size()) {
            const int idx = indexOfIgnoreCase(text, secret, from);
            if (idx < 0) {
                break;
            }
            const int end = idx + secret.size();
            // §STREAM-ID：名稱若是編號的一段，這一段留著，編號才對得起來。
            if (spanOverlaps(protectedSpans, idx, end)) {
                from = idx + 1;
                continue;
            }
            // §REVIEW-1127 qt_ui #13、§LOG-SHORT-NAME：短名稱只遮整詞（例如名稱 "pc" 不遮 "pcm" 或 "upc" 裡的 "pc"）。
            // 五個字元的名稱實際挖壞過一般單字，還能反推出名稱。只看 ASCII 英數，跟主機、Android 同一套：中文相連照樣遮
            const auto alnum = [](QChar c) {
                return c.unicode() < 0x80 && c.isLetterOrNumber();
            };
            const bool shortSecret = secret.size() < 6;
            const bool wordBounded = (idx == 0 || !alnum(text.at(idx - 1)) || !alnum(text.at(idx))) &&
                                     (end >= n || !alnum(text.at(end)) || !alnum(text.at(end - 1)));
            if (shortSecret && !wordBounded) {
                from = idx + 1;
            }
            else if (!rangeTaken(taken, idx, end)) {
                for (int k = idx; k < end; ++k) {
                    taken[static_cast<size_t>(k)] = 1;
                }
                endAt[static_cast<size_t>(idx)] = end;
                starts.push_back(idx);
                from = end;
            }
            else {
                from = idx + 1;
            }
        }
    }
    if (starts.empty()) {
        return text;
    }
    std::sort(starts.begin(), starts.end());
    QString out;
    out.reserve(n);
    int cursor = 0;
    for (int at : starts) {
        if (at < cursor) {
            continue;
        }
        out.append(text.mid(cursor, at - cursor));
        out.append(QStringLiteral("<redacted>"));
        cursor = endAt[static_cast<size_t>(at)];
    }
    out.append(text.mid(cursor));
    return out;
}

// §REVIEW-1127 qt_ui #13：使用者設定檔目錄的名稱（C:/Users/<名稱>、/home/<名稱>，斜線兩種都認）。Windows 的
// USERNAME 跟目錄名稱不一定一樣（改過帳號名稱、Microsoft 帳號自動產生的目錄名），名稱比對遮不到，這裡依路徑位置遮。
// 已經是 <redacted> 的（開頭是 '<'）不會再配到。可能會多遮一點（例如網址裡的 /home/），不影響功能
QString redactHomeDirNames(const QString& text)
{
    static const QRegularExpression homeDir(
            // §REVIEW-1205 U075#1：Windows 的目錄名稱可以有空白（C:/Users/John Doe/…），原本遇到空白就停，後半段照樣上傳。
            // 名稱可以接著「空白＋下一個詞」，只要那個詞不是下一個 key=value 欄位的開頭；可能多遮同一行後面的幾個字，
            // 寧可多遮。/home/ 的名稱不會有空白，照舊在空白結束（跟 server 的規則一樣；不然「/home/alice is here」、
            // 網址裡的 /home/xyz 後面整行都會被遮掉）。(?|…) 讓兩個分支共用第 1、2 組的編號。
            // §REVIEW-1215 R046：名稱字元類別不再排除撇號，避免含撇號的設定檔目錄或帳號名只遮到撇號前
            QStringLiteral("(?|([\\\\/]Users[\\\\/])"
                           "([^\\\\/\\s\"<>:|*?]+(?:[ \\t]+(?![A-Za-z_][A-Za-z0-9_]*=)[^\\\\/\\s\"<>:|*?]+)*)"
                           "|([\\\\/]home[\\\\/])([^\\\\/\\s\"<>:|*?]+))"),
            QRegularExpression::CaseInsensitiveOption);
    QString out;
    out.reserve(text.size());
    int cursor = 0;
    QRegularExpressionMatchIterator it = homeDir.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        out.append(text.mid(cursor, match.capturedStart(2) - cursor));
        out.append(QStringLiteral("<redacted>"));
        cursor = match.capturedEnd(2);
    }
    out.append(text.mid(cursor));
    return out;
}

// §LOG-KEYFIELD：請求網址裡的金鑰欄位（NvHTTP 會把整個網址寫進 log）。
//   - /launch、/resume 的 rikey（單場的 AES 金鑰）與 rikeyid（IV 的起點）。寫檔的那一端（main.cpp 的
//     logToLoggerStream）已經先換成 REDACTED，這裡是上傳前的最後一道：使用者把錯誤訊息貼進問題回報時不經過那一段；
//   - /pair 的握手資料：寫檔時沒有遮。clientcert 是這台裝置的用戶端憑證，每一台主機都一樣，留著等於在匿名 log 裡
//     帶一個固定的識別碼；其餘是那一次配對的鹽、挑戰值、祕密值與簽章。
// 欄位清單跟主機端 nvhttp.cpp 的 print_req() 一樣，兩邊要一起改。
QString redactKeyFields(const QString& text)
{
    static const QRegularExpression keyField(
            // 前面不是識別字（不要動 basalt= 這種字），或是百分號編碼的 & 與 ?（%26、%3F，最後一個字元是英數字）；
            // 分隔符除了 =，也認 JSON 的 "rikey": "…" 與百分號編碼的 %3D。
            // 空白只認同一行的：\s 會越過換行，欄位是空的時候就變成遮掉下一行的時間。
            // 值到下一個 &、引號、空白或角括號為止；已經換過的 <redacted> 以 < 開頭，不會再配到
            QStringLiteral("(?:(?<![A-Za-z0-9_])|(?<=%26)|(?<=%3F))"
                           "((?:rikeyid|rikey|salt|clientcert|clientchallenge|serverchallengeresp|clientpairingsecret|viplerelay_tunnels)"
                           "\"?[ \\t]*(?:=|:|%3D)[ \\t]*\"?)"
                           "[^\\s&\"'<>\\\\]+"),
            QRegularExpression::CaseInsensitiveOption);
    QString out = text;
    out.replace(keyField, QStringLiteral("\\1<redacted>"));
    return out;
}

// §REPORT-TOKEN：存取用的 token。
//   - token=／query_id=：檔案傳輸 /transfer/blob 的存取憑證（list_dir 的 query_id 是同一個值）。client
//     （filetransferclient.cpp 的 redactToken）與 2.1.38 起的主機 log 都只寫前 8 碼加「…」；這裡把超過 8 個字元的值
//     一律截成同樣的樣子，已經截過的再遮一次不變，8 個字元以內的（主機 log 的 token=t、<empty>）照留，前 8 碼仍可
//     跟主機 log 對得起來。完整的值會出現的地方：開了 viple.xfer.debug 時的輪詢回應、2.1.37 以前主機的 log、
//     使用者貼進問題回報的文字。
//   - access_token／refresh_token／id_token／auth_token／api_key：沒有要對照的用途，整個值換掉。
//   - Authorization 標頭與 Bearer：整個值換掉，scheme 留著。
// 分隔符與 §LOG-KEYFIELD 一樣認 =、JSON 的 "token": "…"、qDebug 的 token= "…" 與百分號編碼的 %3D；前面不是識別字
// （csrf_token、invalid_token 不動）或是百分號編碼的 & 與 ?。另外也認 qDebug 印 QByteArray／QString 時跳脫過的 \"token\":\"…\"
// （filetransferclient.cpp 的 poll bad JSON body）與單引號 token='…'。
QString redactTokenFields(const QString& text)
{
    static const QRegularExpression authHeader(
            QStringLiteral("(?<![A-Za-z0-9_])(authorization(?:\\\\?\")?[ \\t]*(?:=|:)[ \\t]*(?:\\\\?[\"'])?(?:(?:bearer|basic|token)[ \\t]+)?)"
                           "[^\\s\"'<>]+"),
            QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression bearer(
            QStringLiteral("(?<![A-Za-z0-9_])(bearer[ \\t]+)[A-Za-z0-9._~+/=-]{8,}"),
            QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression fullField(
            QStringLiteral("(?:(?<![A-Za-z0-9_])|(?<=%26)|(?<=%3F))"
                           "((?:access_token|refresh_token|id_token|auth_token|api_key|apikey)"
                           "(?:\\\\?\")?[ \\t]*(?:=|:|%3D)[ \\t]*(?:\\\\?[\"'])?)"
                           "[^\\s&\"'<>\\\\]+"),
            QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression prefixField(
            QStringLiteral("(?:(?<![A-Za-z0-9_])|(?<=%26)|(?<=%3F))"
                           "((?:token|query_id)(?:\\\\?\")?[ \\t]*(?:=|:|%3D)[ \\t]*(?:\\\\?[\"'])?)"
                           "([^\\s&\"'<>\\\\]+)"),
            QRegularExpression::CaseInsensitiveOption);
    QString out = text;
    out.replace(authHeader, QStringLiteral("\\1<redacted>"));
    out.replace(bearer, QStringLiteral("\\1<redacted>"));
    out.replace(fullField, QStringLiteral("\\1<redacted>"));

    QString result;
    result.reserve(out.size());
    int cursor = 0;
    QRegularExpressionMatchIterator it = prefixField.globalMatch(out);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const QString value = match.captured(2);
        if (value.size() <= 8) {
            continue;
        }
        result.append(out.mid(cursor, match.capturedStart(2) - cursor));
        result.append(value.left(8));
        result.append(QChar(0x2026));  // 「…」，跟 redactToken 的寫法一樣
        cursor = match.capturedEnd(2);
    }
    result.append(out.mid(cursor));
    return result;
}

// §LOG-OWNER：主機拒絕時會說場次是「哪一台裝置」開的，那是別人取的裝置名稱，不在自己的名稱清單裡，只能照句子遮
QString redactSessionOwner(const QString& text)
{
    static const QRegularExpression owner(
            QStringLiteral("(session owned by |Server in use by )(?!<)[^\\r\\n\"\\\\]+?(?=\\. Confirm| \\(Error code|[\"\\\\\\r\\n]|$)"),
            QRegularExpression::MultilineOption);
    return QString(text).replace(owner, QStringLiteral("\\1<device>"));
}

} // namespace

QString LogRedactor::redact(const QString& text, const QStringList& extraSecrets)
{
    if (text.isNull()) {
        return QString();
    }
    // §LOG-KEYFIELD：金鑰欄位要排第一個。名稱先遮的話，電腦名稱剛好是金鑰裡的一小段（「beef」）時值會被切開，
    // 這裡只遮得到前半段
    QString masked = redactKeyFields(text);
    // §REPORT-TOKEN：理由同上，token 也要在名稱之前處理
    masked = redactTokenFields(masked);
    // §LOGDROP：名稱先遮。電腦名稱若剛好是一組公開 IP，要整段換成 <redacted>。
    masked = redactSecrets(masked, extraSecrets);
    masked = redactHomeDirNames(masked);  // §REVIEW-1127 qt_ui #13
    masked = redactSessionOwner(masked);
    // §REVIEW-1215 R046：先遮 email 再遮 IP，IP 網域（含 [IPv6]）的 email 才能整段換掉
    masked = redactEmails(masked);
    return redactStructured(masked);
}
