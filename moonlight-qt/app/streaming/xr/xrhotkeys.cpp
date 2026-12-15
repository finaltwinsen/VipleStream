// VipleStream 2.0 §XR-HOTKEYS（2026-12-01）：說明面板的貼圖（只在 OpenXR 建置編）。內容來自 xrhotkeys.h 的表。
#include "xrhotkeys.h"
#include "xrhotkeyspanel.h"

#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>

namespace xrhotkeys {

QImage renderPanel(Kind kind, int scalePct, QImage::Format format, int renderPct)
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

    // 標題列：輸入工具＋目前螢幕大小（以及 server 的建議算圖比例，§VR-RSCALE-AUTO）
    p.setFont(titleFont);
    p.setPen(QColor(200, 230, 120));
    const QString size = renderPct > 0
                             ? QCoreApplication::translate("XrHotkeys", "Render %1% · Screen %2%").arg(renderPct).arg(scalePct)
                             : QCoreApplication::translate("XrHotkeys", "Screen size %1%").arg(scalePct);
    QFontMetrics tfm(titleFont, &img);  // 依貼圖的 DPI 量（螢幕 DPI 和 QImage 不同時，量出來比畫出來窄，字會被省略）
    const int sizeW = tfm.horizontalAdvance(size);
    p.drawText(QRect(margin, 14, kPanelW - 2 * margin - sizeW - 24, 52), Qt::AlignLeft | Qt::AlignVCenter,
               tfm.elidedText(kindTitle(kind), Qt::ElideRight, kPanelW - 2 * margin - sizeW - 24));
    p.setPen(QColor(220, 220, 220));
    p.drawText(QRect(kPanelW - margin - sizeW, 14, sizeW, 52), Qt::AlignRight | Qt::AlignVCenter, size);

    const int colW = (kPanelW - 2 * margin - 32) / cols;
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
        // 按法太長（翻譯後常見，例如中文的全形括號）時先把這一格的字縮小（最小 18 px），還放不下才省略。作用那一欄同樣
        // 寬度用 painter 實際排版的結果量（頭盔上中文字走備援字型，QFontMetrics 量的比畫出來窄，字會被省略掉）
        const int keyMax = colW * 64 / 100;
        auto widthOf = [&](const QFont& f, const QString& t) {
            p.setFont(f);
            return p.boundingRect(QRect(0, 0, 4000, rowH), Qt::AlignLeft | Qt::AlignVCenter, t).width();
        };
        QFont kf = keyFont;
        while (kf.pixelSize() > 18 && widthOf(kf, keys) + 28 > keyMax) {
            kf.setPixelSize(kf.pixelSize() - 1);
        }
        const int keyW = std::min(widthOf(kf, keys) + 28, keyMax);  // 左右各留 12～16 px
        // 按法放在圓角框裡
        QPainterPath chip;
        chip.addRoundedRect(QRectF(x, y + 6, keyW, rowH - 12), 10, 10);
        p.fillPath(chip, QColor(60, 66, 76, 230));
        p.setFont(kf);
        p.setPen(QColor(255, 255, 255));
        // §REVIEW-1215 SV-R073：縮到 18 px 仍放不下（painter 量的寬度超過格子）才加省略號，原本是被矩形硬裁、沒有省略
        QString keysShown = keys;
        if (widthOf(kf, keys) > keyW - 12) {
            keysShown = QFontMetrics(kf, &img).elidedText(keys, Qt::ElideRight, keyW - 12);
        }
        p.setFont(kf);
        p.drawText(QRect(x + 12, y, keyW - 12, rowH), Qt::AlignLeft | Qt::AlignVCenter, keysShown);
        const int dx = x + keyW + 14;
        QFont df = descFont;
        while (df.pixelSize() > 18 && widthOf(df, desc) > x + colW - dx) {
            df.setPixelSize(df.pixelSize() - 1);
        }
        // §REVIEW-1215 SV-R073：同上，作用那一欄放不下時加省略號（放得下的字串不經過 elidedText，畫出來和原本一樣）
        QString descShown = desc;
        if (widthOf(df, desc) > x + colW - dx) {
            descShown = QFontMetrics(df, &img).elidedText(desc, Qt::ElideRight, x + colW - dx);
        }
        p.setFont(df);
        p.setPen(QColor(225, 225, 225));
        p.drawText(QRect(dx, y, x + colW - dx, rowH), Qt::AlignLeft | Qt::AlignVCenter, descShown);
    }
    p.end();
    return img;
}

}  // namespace xrhotkeys
