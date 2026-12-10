// VipleStream 2.0 — 頭盔提示框（toast）圖片算繪實作。
#include "toastimage.h"

#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QRect>
#include <QRectF>
#include <QTextLayout>
#include <QTextOption>

#include <algorithm>

namespace {

constexpr int kMaxFontPx = 52;
constexpr int kMinFontPx = 28;
constexpr int kFontStepPx = 2;
constexpr int kMarginX = 40;
constexpr int kMarginY = 8;

int countWrappedLines(const QString &text, const QFont &font, QPaintDevice *device,
                      int width, bool wrapAnywhere)
{
    if (text.isEmpty() || width <= 0) {
        return 0;
    }
    QString normalized = text;
    normalized.replace(QLatin1Char('\n'), QChar::LineSeparator);

    QTextLayout layout(normalized, font, device);
    QTextOption opt;
    opt.setWrapMode(wrapAnywhere ? QTextOption::WrapAnywhere : QTextOption::WordWrap);
    layout.setTextOption(opt);
    layout.beginLayout();
    int lines = 0;
    while (true) {
        QTextLine line = layout.createLine();
        if (!line.isValid()) {
            break;
        }
        line.setLineWidth(width);
        lines++;
    }
    layout.endLayout();
    return lines;
}

} // namespace

QImage renderToastImage(const QString &text, int w, int h, QImage::Format fmt, ToastFit *fit)
{
    if (w <= 0 || h <= 0) {
        if (fit != nullptr) {
            *fit = ToastFit{kMinFontPx, 0, false};
        }
        return QImage();
    }

    // 深色半透明圓角底、白字置中；依圖片裝置 DPI 量測字級以免與高 DPI 螢幕失準
    QImage img(w, h, fmt);
    img.fill(Qt::transparent);

    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    QPainterPath bg;
    bg.addRoundedRect(QRectF(4, 4, std::max(0, w - 8), std::max(0, h - 8)), 36, 36);
    p.fillPath(bg, QColor(20, 20, 24, 215));

    const int textW = std::max(1, w - 2 * kMarginX);
    const int textH = std::max(1, h - 2 * kMarginY);
    const QRect textRect(kMarginX, kMarginY, textW, textH);

    QFont f = p.font();
    f.setBold(true);

    int chosenPx = kMaxFontPx;
    int chosenFlags = Qt::AlignCenter | Qt::TextWordWrap;
    bool fits = false;

    if (text.isEmpty()) {
        fits = true;
    } else {
        for (int px = kMaxFontPx; px >= kMinFontPx; px -= kFontStepPx) {
            f.setPixelSize(px);
            QFontMetrics fm(f, &img);
            const QRect br = fm.boundingRect(textRect, chosenFlags, text);
            if (br.width() <= textRect.width() && br.height() <= textRect.height()) {
                chosenPx = px;
                fits = true;
                break;
            }
        }

        // 縮到 28 還放不下時改用任意字元換行重試一次；仍放不下就照 28 畫
        if (!fits) {
            chosenPx = kMinFontPx;
            chosenFlags = Qt::AlignCenter | Qt::TextWrapAnywhere;
            f.setPixelSize(chosenPx);
            QFontMetrics fm(f, &img);
            const QRect br = fm.boundingRect(textRect, chosenFlags, text);
            fits = (br.width() <= textRect.width() && br.height() <= textRect.height());
        }
    }

    f.setPixelSize(chosenPx);
    p.setFont(f);
    p.setPen(Qt::white);
    if (!text.isEmpty()) {
        p.drawText(textRect, chosenFlags, text);
    }

    if (fit != nullptr) {
        fit->fontPx = chosenPx;
        fit->lines = countWrappedLines(text, f, &img, textRect.width(),
                                       (chosenFlags & Qt::TextWrapAnywhere) != 0);
        fit->fits = fits;
    }

    return img;
}
