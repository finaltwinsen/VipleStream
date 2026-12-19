// 更新對話框的摘要：依介面語系取雙語 release notes 的哪一段（app/backend/updatenotes.h）。
//
// Updater::handleNotesFinished 做的就是 UpdateNotes::summarize(body, 介面語系名稱)，
// 對話框（UpdateDialog.qml）直接顯示它的結果。這裡用和正式 release 相同排法的內容驗兩種語系。
// 建置見 run_tests.ps1（MSVC + Qt6Core）。後面可以帶真的 release notes（docs/releases/vX.Y.Z.md，或存下來的
// release 內文），幾份都可以。
//
// 排法有兩種，差在語言切換列（§UPDATE-NOTES-SWITCH）：
//   docs/releases/vX.Y.Z.md   頁內錨點：<a id="en"></a>**English** · [繁體中文](#zh-tw)
//   GitHub release 的內文      完整網址：**English** · [繁體中文](https://…/docs/releases/vX.Y.Z.md#zh-tw)
// client 讀到的是後者。kBody 是前者，kBodyUrl 是後者（行首帶不帶 <a id> 兩種都有發佈過）。
//
// 函式裡的 static QRegularExpression 會活到程序結束，結果印完就 quick_exit（理由同 update_assets/test_rules.cpp）。

#include "../../app/backend/updatenotes.h"

#include <QFile>

#include <cstdio>
#include <cstdlib>

namespace {

int g_Checks = 0;
int g_Failures = 0;

void check(bool ok, const char* expr, int line)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        std::printf("FAIL (line %d): %s\n", line, expr);
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

const char* kBody =
    "## v9.9.9 \xE2\x80\x94 Faster updates\n"
    "\n"
    "**English** \xC2\xB7 [\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87](#\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87)\n"
    "\n"
    "The Windows client now installs updates by itself.\n"
    "\n"
    "### Assets\n"
    "| file | what |\n"
    "\n"
    "### What's new\n"
    "- Updates no longer start PowerShell.\n"
    "\n"
    "### Known limitations\n"
    "- none\n"
    "\n"
    "---\n"
    "\n"
    "# \xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87\n"
    "\n"
    "## v9.9.9 \xE2\x80\x94 \xE6\x9B\xB4\xE6\x96\xB0\xE6\x9B\xB4\xE5\xBF\xAB\n"
    "\n"
    "[English](#en) \xC2\xB7 **\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87**\n"
    "\n"
    "Windows \xE7\x94\xA8\xE6\x88\xB6\xE7\xAB\xAF\xE7\x8F\xBE\xE5\x9C\xA8\xE8\x87\xAA\xE5\xB7\xB1\xE5\xAE\x89\xE8\xA3\x9D\xE6\x9B\xB4\xE6\x96\xB0\xE3\x80\x82\n"
    "\n"
    "### Asset\n"
    "| \xE6\xAA\x94\xE6\xA1\x88 | \xE8\xAA\xAA\xE6\x98\x8E |\n"
    "\n"
    "### What's new\n"
    "- \xE6\x9B\xB4\xE6\x96\xB0\xE4\xB8\x8D\xE5\x86\x8D\xE5\x95\x9F\xE5\x8B\x95 PowerShell\xE3\x80\x82\n"
    "\n"
    "### \xE5\xB7\xB2\xE7\x9F\xA5\xE9\x99\x90\xE5\x88\xB6\n"
    "- \xE7\x84\xA1\n";

// release 內文的排法：切換連結是完整網址。英文段的切換列行首帶 <a id="en"></a>（2.0.417、2.1.1 的內文），
// 中文段前面有單獨一行的 <a id="zh-tw"></a>。What's new 裡各有一條連到文件錨點的項目（要留著）。
// %1 換成英文段切換列的行首（"<a id=\"en\"></a>" 或空字串）。
const char* kBodyUrl =
    "## v9.9.9 — Faster updates\n"
    "\n"
    "%1**English** · [繁體中文](https://example.invalid/blob/main/docs/releases/v9.9.9.md#zh-tw)\n"
    "\n"
    "The Windows client now installs updates by itself.\n"
    "\n"
    "### Assets\n"
    "| file | what |\n"
    "\n"
    "### What's new\n"
    "- Updates no longer start PowerShell.\n"
    "- All tested games: [Dual-GPU VR acceleration](https://example.invalid/blob/main/docs/dual_gpu.md#games).\n"
    "\n"
    "### Known limitations\n"
    "- none\n"
    "\n"
    "---\n"
    "\n"
    "<a id=\"zh-tw\"></a>\n"
    "\n"
    "# 繁體中文\n"
    "\n"
    "## v9.9.9 — 更新更快\n"
    "\n"
    "[English](https://example.invalid/blob/main/docs/releases/v9.9.9.md#en) · **繁體中文**\n"
    "\n"
    "Windows 用戶端現在自己安裝更新。\n"
    "\n"
    "### Asset\n"
    "| 檔案 | 說明 |\n"
    "\n"
    "### What's new\n"
    "- 更新不再啟動 PowerShell。\n"
    "- 測過的遊戲：[雙顯卡 VR 加速](https://example.invalid/blob/main/docs/dual_gpu.zh-TW.md#games)。\n"
    "\n"
    "### 已知限制\n"
    "- 無\n";

bool hasCjk(const QString& s)
{
    for (const QChar c : s) {
        if (c.unicode() >= 0x4E00 && c.unicode() <= 0x9FFF) return true;
    }
    return false;
}

// 摘要裡不該出現的東西：語言切換列、<a id> 錨點、指到 release notes 檔的連結。回傳有問題的行數。
int chromeLines(const QString& summary)
{
    int bad = 0;
    const QStringList lines = summary.split(QLatin1Char('\n'));
    for (const QString& raw : lines) {
        const QString line = raw.trimmed();
        if (line.contains(QStringLiteral("<a id")) || UpdateNotes::isLanguageSwitchLine(line)
                || line.contains(QStringLiteral("/docs/releases/"))) {
            bad++;
            std::printf("  chrome line in summary: %s\n", line.left(120).toUtf8().constData());
        }
    }
    return bad;
}

// 真的 release notes：摘要的內容要都來自對應語言的那一半，而且只有標題、開頭說明、What's new 三部分。
// half 是測試自己用「# 繁體中文」那一行切出來的那一半（不經過 pickLanguage），summary 是 summarize 的結果。
void checkAgainstHalf(const QStringList& half, const QString& summary)
{
    // 那一半依段落分類：標題、開頭說明（第一個 ### 之前）、What's new、其他段
    QString title;
    QStringList introLines, newsLines, otherLines;
    enum { Intro, News, Other } part = Intro;
    for (const QString& raw : half) {
        const QString line = raw.trimmed();
        if (line.isEmpty()) continue;
        if (line.startsWith(QStringLiteral("## "))) {
            if (title.isEmpty()) title = line.mid(3).trimmed();
            continue;
        }
        if (line.startsWith(QLatin1Char('#'))) {
            part = line.startsWith(QStringLiteral("### What's new")) ? News : Other;
            continue;
        }
        (part == Intro ? introLines : part == News ? newsLines : otherLines) << line;
    }
    CHECK(!title.isEmpty() && !newsLines.isEmpty() && !otherLines.isEmpty());

    QStringList got;
    const QStringList summaryLines = summary.split(QLatin1Char('\n'));
    for (const QString& raw : summaryLines) {
        if (!raw.trimmed().isEmpty()) got << raw.trimmed();
    }
    // 超過上限被截斷時，最後是「…」，它前面那一行只剩一部分：這兩行不比
    if (!got.isEmpty() && got.last() == QString(QChar(0x2026))) {
        got.removeLast();
        if (!got.isEmpty()) got.removeLast();
    }
    CHECK(got.size() >= 3);
    if (got.size() < 3) return;

    // 第一行是粗體的標題，內容就是那一半的「## 」標題
    CHECK(got.at(0) == QStringLiteral("**%1**").arg(title));
    // 其餘每一行都是那一半的開頭說明或 What's new 裡的某一行；開頭說明在前
    int stray = 0, introSeen = 0, newsSeen = 0, introAfterNews = 0;
    for (int i = 1; i < got.size(); i++) {
        const bool isIntro = introLines.contains(got.at(i));
        const bool isNews = newsLines.contains(got.at(i));
        if (!isIntro && !isNews) {
            stray++;
            std::printf("  not from this language's intro or What's new: %s\n", got.at(i).left(100).toUtf8().constData());
        }
        if (isIntro) {
            introSeen++;
            if (newsSeen > 0 && !isNews) introAfterNews++;
        }
        if (isNews) newsSeen++;
    }
    CHECK(stray == 0);
    CHECK(introAfterNews == 0);
    // 開頭說明的第一行（不算切換列與錨點）與 What's new 的第一條都有
    QString firstIntro;
    for (const QString& l : introLines) {
        if (!UpdateNotes::isReleaseChromeLine(l)) {
            firstIntro = l;
            break;
        }
    }
    CHECK(!firstIntro.isEmpty() && got.contains(firstIntro));
    CHECK(got.contains(newsLines.first()));
    CHECK(introSeen >= 1 && newsSeen >= 1);
    // 檔案表、已知限制、Upgrade 的行不在摘要裡（剛好和 What's new 某一行相同的不算）
    int leaked = 0;
    for (const QString& l : otherLines) {
        if (got.contains(l) && !newsLines.contains(l) && !introLines.contains(l)) leaked++;
    }
    CHECK(leaked == 0);
}

}  // namespace

int main(int argc, char** argv)
{
    const QString body = QString::fromUtf8(kBody);
    const QString zhLine = QString::fromUtf8("\xE6\x9B\xB4\xE6\x96\xB0\xE4\xB8\x8D\xE5\x86\x8D\xE5\x95\x9F\xE5\x8B\x95 PowerShell");
    const QString zhTitle = QString::fromUtf8("\xE6\x9B\xB4\xE6\x96\xB0\xE6\x9B\xB4\xE5\xBF\xAB");

    // 中文介面（zh_TW、zh_CN、zh_HK、大小寫不同的寫法）→ 中文段
    for (const char* loc : {"zh_TW", "zh_CN", "zh_HK", "zh", "ZH_tw"}) {
        const QString out = UpdateNotes::summarize(body, QString::fromLatin1(loc));
        CHECK(out.contains(zhLine));
        CHECK(out.contains(zhTitle));
        CHECK(!out.contains(QStringLiteral("Updates no longer start PowerShell")));
        CHECK(!out.contains(QStringLiteral("Faster updates")));
        CHECK(!out.contains(QStringLiteral("](#")));        // 語言切換列不顯示
        CHECK(!out.contains(QStringLiteral("| ")));         // 檔案表不顯示
        CHECK(out.startsWith(QStringLiteral("**v9.9.9")));  // 標題改成粗體
    }
    // 其他語系 → 英文段
    for (const char* loc : {"en_US", "en", "de", "ja_JP", "fr", ""}) {
        const QString out = UpdateNotes::summarize(body, QString::fromLatin1(loc));
        CHECK(out.contains(QStringLiteral("Updates no longer start PowerShell")));
        CHECK(out.contains(QStringLiteral("Faster updates")));
        CHECK(out.contains(QStringLiteral("installs updates by itself")));
        CHECK(!hasCjk(out));
        CHECK(!out.contains(QStringLiteral("Known limitations")));
        CHECK(!out.contains(QStringLiteral("none")));
    }
    // 沒有分隔行的舊 release：哪個語系都顯示同一段
    {
        const QString old = QStringLiteral("## v1.0.0 - old\n\nintro\n\n### What's new\n- item\n");
        CHECK(UpdateNotes::summarize(old, QStringLiteral("zh_TW")) == UpdateNotes::summarize(old, QStringLiteral("en_US")));
        CHECK(UpdateNotes::summarize(old, QStringLiteral("zh_TW")).contains(QStringLiteral("- item")));
    }
    // 只寫了一種語言時退回另一段，不給空白
    {
        const QString onlyEn = QString::fromUtf8("## v1 \xE2\x80\x94 x\n\n### What's new\n- english only\n\n# \xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87\n");
        CHECK(UpdateNotes::summarize(onlyEn, QStringLiteral("zh_TW")).contains(QStringLiteral("english only")));
    }


    // §UPDATE-NOTES-SWITCH：release 內文的排法（切換連結是完整網址）。切換列、錨點都不進摘要，
    // 英文段不帶中文、中文段不帶英文段的字；What's new 裡帶 # 的文件連結要留著。
    for (const char* lead : {"", "<a id=\"en\"></a>"}) {
        const QString urlBody = QString::fromUtf8(kBodyUrl).arg(QString::fromLatin1(lead));
        const QString zh = UpdateNotes::summarize(urlBody, QStringLiteral("zh_TW"));
        const QString en = UpdateNotes::summarize(urlBody, QStringLiteral("en_US"));
        CHECK(chromeLines(zh) == 0);
        CHECK(chromeLines(en) == 0);
        CHECK(!hasCjk(en));
        CHECK(!en.contains(QStringLiteral("English")));
        CHECK(!zh.contains(QStringLiteral("English")));
        CHECK(en.startsWith(QStringLiteral("**v9.9.9 — Faster updates**")));
        CHECK(zh.startsWith(QStringLiteral("**v9.9.9 — 更新更快**")));
        CHECK(en.contains(QStringLiteral("installs updates by itself")));
        CHECK(zh.contains(QStringLiteral("現在自己安裝更新")));
        CHECK(en.contains(QStringLiteral("- Updates no longer start PowerShell.")));
        CHECK(zh.contains(zhLine));
        CHECK(en.contains(QStringLiteral("[Dual-GPU VR acceleration](https://example.invalid/blob/main/docs/dual_gpu.md#games)")));
        CHECK(zh.contains(QStringLiteral("[雙顯卡 VR 加速](https://example.invalid/blob/main/docs/dual_gpu.zh-TW.md#games)")));
        CHECK(!en.contains(QStringLiteral("none")) && !en.contains(QStringLiteral("| ")));
        CHECK(!zh.contains(QStringLiteral("- 無")) && !zh.contains(QStringLiteral("| ")));
        CHECK(!zh.contains(QStringLiteral("Faster updates")) && !zh.contains(QStringLiteral("installs updates")));
        // 標題、開頭說明、What's new 的順序
        CHECK(en.indexOf(QStringLiteral("Faster updates")) < en.indexOf(QStringLiteral("installs updates by itself")));
        CHECK(en.indexOf(QStringLiteral("installs updates by itself")) < en.indexOf(QStringLiteral("no longer start")));
        // GitHub API 回的內文可能是 CRLF：摘要要一樣
        const QString crlfBody = QString(urlBody).replace(QLatin1String("\n"), QLatin1String("\r\n"));
        CHECK(UpdateNotes::summarize(crlfBody, QStringLiteral("zh_TW")) == zh);
        CHECK(UpdateNotes::summarize(crlfBody, QStringLiteral("en_US")) == en);
    }
    // 找不到 What's new 段時整段顯示：切換列與只有錨點的行一樣不帶出來（英文段結尾就是 <a id="zh-tw"></a>）
    {
        const QString noNews = QStringLiteral(
            "## v9.9.8 — Small fixes\n\n"
            "<a id=\"en\"></a>**English** · [繁體中文](https://example.invalid/blob/main/docs/releases/v9.9.8.md#zh-tw)\n\n"
            "Only an intro here.\n\n---\n\n<a id=\"zh-tw\"></a>\n\n# 繁體中文\n\n"
            "## v9.9.8 — 小修正\n\n"
            "[English](https://example.invalid/blob/main/docs/releases/v9.9.8.md#en) · **繁體中文**\n\n"
            "只有開頭說明。\n");
        const QString en = UpdateNotes::summarize(noNews, QStringLiteral("en_US"));
        const QString zh = UpdateNotes::summarize(noNews, QStringLiteral("zh_TW"));
        CHECK(chromeLines(en) == 0 && chromeLines(zh) == 0);
        CHECK(en.contains(QStringLiteral("Only an intro here.")) && !hasCjk(en));
        CHECK(zh.contains(QStringLiteral("只有開頭說明。")) && !zh.contains(QStringLiteral("Only an intro")));
    }
    // 判斷要窄：只有切換列本身與只有錨點的行算，內文不可以被吃掉
    {
        using UpdateNotes::isLanguageSwitchLine;
        using UpdateNotes::isReleaseChromeLine;
        using UpdateNotes::stripLeadingAnchors;
        CHECK(isReleaseChromeLine(QStringLiteral("**English** · [繁體中文](https://example.invalid/x.md#zh-tw)")));
        CHECK(isReleaseChromeLine(QStringLiteral("[English](https://example.invalid/x.md#en) · **繁體中文**")));
        CHECK(isReleaseChromeLine(QStringLiteral("<a id=\"en\"></a>**English** · [繁體中文](https://example.invalid/x.md#zh-tw)")));
        CHECK(isReleaseChromeLine(QStringLiteral("<a id=\"en\"></a> **English** · [繁體中文](#zh-tw)")));
        CHECK(isReleaseChromeLine(QStringLiteral("<a id=\"zh-tw\"></a>")));
        CHECK(isReleaseChromeLine(QStringLiteral("<a id=\"a\"></a><a id=\"b\"></a>")));
        CHECK(isReleaseChromeLine(QStringLiteral("**English** · [繁體中文](#繁體中文)")));  // 原本就認得的頁內錨點
        CHECK(isReleaseChromeLine(QStringLiteral("---")));
        // 不是切換列
        CHECK(!isReleaseChromeLine(QString()));
        CHECK(!isReleaseChromeLine(QStringLiteral("--")));
        CHECK(!isReleaseChromeLine(QStringLiteral("- **English** text only; Chinese comes with the [繁體中文](https://example.invalid/zh) pack")));
        CHECK(!isReleaseChromeLine(QStringLiteral("**English** and **繁體中文** are both complete in this release.")));
        CHECK(!isReleaseChromeLine(QStringLiteral("**English** · [繁體中文](https://example.invalid/x.md#zh-tw) and more text")));
        CHECK(!isReleaseChromeLine(QStringLiteral("**English** is the default; the Chinese notes are at [繁體中文](https://example.invalid/zh)")));
        CHECK(!isReleaseChromeLine(QStringLiteral("[English](https://example.invalid/en) notes are complete, see also **繁體中文**")));
        CHECK(isReleaseChromeLine(QStringLiteral("**English** | [繁體中文](https://example.invalid/x.md#zh-tw)")));
        CHECK(isReleaseChromeLine(QStringLiteral("[English](https://example.invalid/x.md#en) / **繁體中文**")));
        CHECK(!isReleaseChromeLine(QStringLiteral("[English](https://example.invalid/x.md#en) is the default; **繁體中文** follows the UI language.")));
        CHECK(!isReleaseChromeLine(QStringLiteral("- All tested games: [Dual-GPU VR acceleration](https://example.invalid/docs/dual_gpu.md#games).")));
        CHECK(!isReleaseChromeLine(QStringLiteral("<a id=\"x\"></a>A paragraph that starts with an anchor.")));
        CHECK(!isReleaseChromeLine(QStringLiteral("<a id=\"x\">not closed")));
        CHECK(!isReleaseChromeLine(QStringLiteral("<a href=\"https://example.invalid\"></a>")));
        CHECK(!isLanguageSwitchLine(QStringLiteral("**English**")));
        CHECK(!isLanguageSwitchLine(QStringLiteral("**繁體中文**")));
        CHECK(stripLeadingAnchors(QStringLiteral("<a id=\"x\"></a>  text")) == QStringLiteral("text"));
        CHECK(stripLeadingAnchors(QStringLiteral("text <a id=\"x\"></a>")) == QStringLiteral("text <a id=\"x\"></a>"));
        CHECK(stripLeadingAnchors(QStringLiteral("<a id=\"x\">")) == QStringLiteral("<a id=\"x\">"));
        // 一行裡堆很多沒關的錨點：線性掃描，馬上回來（§REVIEW-1119 同樣的顧慮）
        const QString pile = QStringLiteral("<a id=\"x\"></a>").repeated(20000) + QStringLiteral("<a id=").repeated(20000);
        CHECK(!isReleaseChromeLine(pile));
        CHECK(stripLeadingAnchors(pile).startsWith(QStringLiteral("<a id=<a id=")));
    }

    // 選用：真的 release notes（docs/releases/vX.Y.Z.md、或存下來的 release 內文），可以帶好幾份
    for (int i = 1; i < argc; i++) {
        QFile f(QString::fromLocal8Bit(argv[i]));
        CHECK(f.open(QIODevice::ReadOnly));
        const QString real = QString::fromUtf8(f.readAll());
        const QString zh = UpdateNotes::summarize(real, QStringLiteral("zh_TW"));
        const QString en = UpdateNotes::summarize(real, QStringLiteral("en_US"));
        CHECK(!zh.isEmpty() && !en.isEmpty() && zh != en);
        CHECK(hasCjk(zh));
        int cjk = 0;
        for (const QChar c : en) {
            if (c.unicode() >= 0x4E00 && c.unicode() <= 0x9FFF) cjk++;
        }
        CHECK(cjk * 50 < en.size());  // 英文段幾乎沒有中文字（功能名稱可能帶幾個）
        // §UPDATE-NOTES-SWITCH：兩段都以粗體的版號標題開頭，沒有切換列、錨點、留下來的標題行
        CHECK(zh.startsWith(QStringLiteral("**v")) && en.startsWith(QStringLiteral("**v")));
        CHECK(chromeLines(zh) == 0);
        CHECK(chromeLines(en) == 0);
        CHECK(!zh.contains(QStringLiteral("\n#")) && !en.contains(QStringLiteral("\n#")));
        // 內容來自對應語言的那一半：測試自己用分隔行切（不經過 pickLanguage），逐行比
        const QStringList all = QString(real).replace(QLatin1String("\r\n"), QLatin1String("\n")).split(QLatin1Char('\n'));
        int sep = -1, seps = 0;
        for (int k = 0; k < all.size(); k++) {
            if (all.at(k).trimmed() == QStringLiteral("# 繁體中文")) {
                if (sep < 0) sep = int(k);
                seps++;
            }
        }
        CHECK(seps == 1);  // 分隔行只有一行
        if (sep > 0) {
            checkAgainstHalf(all.mid(0, sep), en);
            checkAgainstHalf(all.mid(sep + 1), zh);
        }
        std::printf("real notes %s: zh %d chars, en %d chars (%d CJK)\n", argv[i], int(zh.size()), int(en.size()), cjk);
    }

    std::printf("%d checks, %d failures\n", g_Checks, g_Failures);
    std::fflush(stdout);
    std::quick_exit(g_Failures == 0 ? 0 : 1);
}
