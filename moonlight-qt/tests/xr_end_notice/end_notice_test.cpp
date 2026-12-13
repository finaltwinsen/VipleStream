// VipleStream §VR-GAME-STUCK-NOTIFY：host 隨 IDLE 送的結束原因（xrendnotice.h）的檢查（不需要頭盔、不需要 OpenXR）。
// 用法：end_notice_test <languages 目錄>
// 檢查（失敗回 1）：
//   - 只有 23（遊戲當掉）與 28（遊戲沒有正常關閉、host 幫忙關掉）算結束原因；0、16（HMD_ACTIVE 的警告）、ERROR 用的編號都不算
//   - 23 和 VipleVr.h 一致；28 沒有和既有的 VIPLE_VR_STATE_CODE_* 撞號
//   - 30 個語系的 .qm 都有這兩句的譯文，而且保留 %1（主機名稱）
#include <QCoreApplication>
#include <QDir>
#include <QTranslator>

#include <cstdio>

#include <moonlight-common-c/src/VipleVr.h>

#include "streaming/xr/xrendnotice.h"

static int g_Fail = 0;
#define CHECK(c) \
    do { \
        if (!(c)) { \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
            g_Fail++; \
        } \
    } while (0)

static_assert(xrendnotice::kCodeGameCrashed == VIPLE_VR_STATE_CODE_GAME_CRASHED, "GAME_CRASHED code mismatch");
#ifdef VIPLE_VR_STATE_CODE_GAME_STUCK
static_assert(xrendnotice::kCodeGameStuck == VIPLE_VR_STATE_CODE_GAME_STUCK, "GAME_STUCK code mismatch");
#endif
static_assert(xrendnotice::kCodeGameStuck > VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED, "GAME_STUCK collides with an existing code");

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    CHECK(xrendnotice::isEndReason(23));
    CHECK(xrendnotice::isEndReason(28));
    CHECK(!xrendnotice::isEndReason(VIPLE_VR_STATE_CODE_NONE));
    CHECK(!xrendnotice::isEndReason(VIPLE_VR_STATE_CODE_OPENXR_RUNTIME_OTHER));
    CHECK(!xrendnotice::isEndReason(VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED));
    CHECK(!xrendnotice::isEndReason(VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED));
    CHECK(!xrendnotice::isEndReason(29));
    CHECK(xrendnotice::text(0, "PC").isEmpty());
    CHECK(xrendnotice::text(16, "PC").isEmpty());
    CHECK(QString(xrendnotice::logLine(28)).startsWith("[VIPLE-VR-GAME-STUCK]"));
    CHECK(QString(xrendnotice::logLine(23)).startsWith("[VIPLE-VR-GAME-CRASH]"));

    const QString en28 = xrendnotice::text(28, "HOSTPC");
    const QString en23 = xrendnotice::text(23, "HOSTPC");
    CHECK(en28.contains("HOSTPC") && en28.contains("did not close properly"));
    CHECK(en23.contains("HOSTPC") && en23.contains("crashed"));

    const QString dir = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("languages");
    const QStringList qms = QDir(dir).entryList({"qml_*.qm"}, QDir::Files, QDir::Name);
    CHECK(qms.size() >= 30);
    for (const QString& qm : qms) {
        QTranslator t;
        if (!t.load(QDir(dir).filePath(qm))) {
            printf("FAIL cannot load %s\n", qPrintable(qm));
            g_Fail++;
            continue;
        }
        QCoreApplication::installTranslator(&t);
        const QString s28 = xrendnotice::text(28, "HOSTPC");
        const QString s23 = xrendnotice::text(23, "HOSTPC");
        QCoreApplication::removeTranslator(&t);
        const bool ok = s28 != en28 && s28.contains("HOSTPC") && s23 != en23 && s23.contains("HOSTPC");
        if (!ok) {
            printf("FAIL %s: not translated or lost %%1\n", qPrintable(qm));
            g_Fail++;
        }
        if (qm == "qml_zh_TW.qm") {
            CHECK(s28 == QString::fromUtf8("HOSTPC 上的遊戲沒有正常關閉，已幫你關掉並結束串流。"));
        }
    }

    printf("%s (%d .qm checked, %d failure(s))\n", g_Fail ? "FAILED" : "PASSED", static_cast<int>(qms.size()), g_Fail);
    return g_Fail ? 1 : 0;
}
