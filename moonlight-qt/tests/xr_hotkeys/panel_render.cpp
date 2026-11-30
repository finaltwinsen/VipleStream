// VipleStream 2.0 §XR-HOTKEYS（2026-12-01）：把五種輸入工具的快捷鍵說明面板畫成 PNG（看版面與翻譯；不需要頭盔）。
// 用法：panel_render <輸出資料夾> [語系 .qm]（例：.../languages/qml_zh_TW.qm）。跑之前設 QT_QPA_PLATFORM=offscreen
#include "streaming/xr/xrhotkeyspanel.h"

#include <QColor>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QTranslator>

#include <cstdio>

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    if (argc < 2) {
        std::fprintf(stderr, "usage: panel_render <out dir> [qm]\n");
        return 2;
    }
    QTranslator tr;
    if (argc >= 3 && tr.load(QString::fromLocal8Bit(argv[2]))) {
        app.installTranslator(&tr);
    }
    int fails = 0;
    for (int k = 0; k < static_cast<int>(xrhotkeys::Kind::Count); k++) {
        const auto kind = static_cast<xrhotkeys::Kind>(k);
        const QImage img = xrhotkeys::renderPanel(kind, 120, QImage::Format_ARGB32);
        // 半透明面板疊在一個代表遊戲畫面的底色上存檔（看得出透明度）
        QImage out(img.size(), QImage::Format_RGB32);
        out.fill(QColor(70, 96, 128));
        QPainter p(&out);
        p.drawImage(0, 0, img);
        p.end();
        const QString path = QString::fromLocal8Bit(argv[1]) + QStringLiteral("/panel_") + QLatin1String(xrhotkeys::kindName(kind)) +
                             QStringLiteral(".png");
        const bool ok = out.save(path);
        std::printf("%s %s\n", qPrintable(path), ok ? "ok" : "FAILED");
        fails += ok ? 0 : 1;
    }
    return fails;
}
