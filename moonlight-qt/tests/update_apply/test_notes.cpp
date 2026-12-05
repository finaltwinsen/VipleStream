// 更新對話框的摘要：依介面語系取雙語 release notes 的哪一段（app/backend/updatenotes.h）。
//
// Updater::handleNotesFinished 做的就是 UpdateNotes::summarize(body, 介面語系名稱)，
// 對話框（UpdateDialog.qml）直接顯示它的結果。這裡用和正式 release 相同排法的內容驗兩種語系。
// 建置見 run_tests.ps1（MSVC + Qt6Core）。可以多帶一個參數：一份真的 release notes（docs/releases/vX.Y.Z.md）。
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

bool hasCjk(const QString& s)
{
    for (const QChar c : s) {
        if (c.unicode() >= 0x4E00 && c.unicode() <= 0x9FFF) return true;
    }
    return false;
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

    // 選用：真的 release notes
    if (argc > 1) {
        QFile f(QString::fromLocal8Bit(argv[1]));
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
        std::printf("real notes: zh %d chars, en %d chars (%d CJK)\n", int(zh.size()), int(en.size()), cjk);
    }

    std::printf("%d checks, %d failures\n", g_Checks, g_Failures);
    std::fflush(stdout);
    std::quick_exit(g_Failures == 0 ? 0 : 1);
}
