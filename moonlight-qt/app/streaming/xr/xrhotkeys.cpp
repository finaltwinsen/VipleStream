// VipleStream 2.0 §XR-HOTKEYS（2026-12-01）：說明面板的貼圖（只在 OpenXR 建置編）。內容來自 xrhotkeys.h 的表。
#include "xrhotkeys.h"
#include "xrhotkeyspanel.h"

#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>

namespace xrhotkeys {

QImage renderPanel(Kind kind, int scalePct, QImage::Format format)
{
    QImage img(kPanelW, kPanelH, format);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    const int margin = 36;
    int n = 0;
    for (const Entry& e : kEntries) {
        if (e.kind == kind) {
            n++;
        }
    }
    const int cols = 2;
    const int rows = (n + cols - 1) / cols;
    const int top = 78;
    const int rowH = rows > 0 ? std::min(54, (kPanelH - top - 14) / rows) : 54;
    // 半透明深色底（不擋畫面：面板在螢幕下緣之外，底色只是讓字在亮的環境裡也看得清楚）。只畫到最後一列為止，下面全透明：
    // 列數少的那幾組（手把）看起來就是比較矮的面板，不會留一大塊空白
    const int usedH = std::min(kPanelH, top + rows * rowH + 18);
    QPainterPath bg;
    bg.addRoundedRect(QRectF(2, 2, kPanelW - 4, usedH - 4), 28, 28);
    p.fillPath(bg, QColor(16, 18, 22, 210));

    QFont titleFont;
    titleFont.setPixelSize(34);
    titleFont.setBold(true);
    // 兩欄、每欄「按法　作用」。字級 26（頭盔裡面板寬約 1.3 m、1.5 m 外：一個字約 0.8°，夠清楚又放得下最長的按法）
    QFont keyFont;
    keyFont.setPixelSize(26);
    keyFont.setBold(true);
    QFont descFont;
    descFont.setPixelSize(26);

    // 標題列：輸入工具＋目前螢幕大小
    p.setFont(titleFont);
    p.setPen(QColor(200, 230, 120));
    const QString size = QCoreApplication::translate("XrHotkeys", "Screen size %1%").arg(scalePct);
    QFontMetrics tfm(titleFont);
    const int sizeW = tfm.horizontalAdvance(size);
    p.drawText(QRect(margin, 14, kPanelW - 2 * margin - sizeW - 24, 52), Qt::AlignLeft | Qt::AlignVCenter,
               tfm.elidedText(kindTitle(kind), Qt::ElideRight, kPanelW - 2 * margin - sizeW - 24));
    p.setPen(QColor(220, 220, 220));
    p.drawText(QRect(kPanelW - margin - sizeW, 14, sizeW, 52), Qt::AlignRight | Qt::AlignVCenter, size);

    const int colW = (kPanelW - 2 * margin - 32) / cols;
    QFontMetrics kfm(keyFont);
    QFontMetrics dfm(descFont);
    int i = 0;
    for (const Entry& e : kEntries) {
        if (e.kind != kind) {
            continue;
        }
        const int c = i / rows;
        const int r = i % rows;
        i++;
        const int x = margin + c * (colW + 32);
        const int y = top + r * rowH;
        const QString keys = QCoreApplication::translate("XrHotkeys", e.keys);
        const QString desc = QCoreApplication::translate("XrHotkeys", e.desc);
        const int keyW = std::min(kfm.horizontalAdvance(keys) + 24, colW * 62 / 100);
        // 按法放在圓角框裡
        QPainterPath chip;
        chip.addRoundedRect(QRectF(x, y + 6, keyW, rowH - 12), 10, 10);
        p.fillPath(chip, QColor(60, 66, 76, 230));
        p.setFont(keyFont);
        p.setPen(QColor(255, 255, 255));
        p.drawText(QRect(x + 12, y, keyW - 24, rowH), Qt::AlignLeft | Qt::AlignVCenter,
                   kfm.elidedText(keys, Qt::ElideRight, keyW - 24));
        p.setFont(descFont);
        p.setPen(QColor(225, 225, 225));
        const int dx = x + keyW + 14;
        p.drawText(QRect(dx, y, x + colW - dx, rowH), Qt::AlignLeft | Qt::AlignVCenter,
                   dfm.elidedText(desc, Qt::ElideRight, x + colW - dx));
    }
    p.end();
    return img;
}

}  // namespace xrhotkeys
