// VipleStream 2.0 §VR-PLAYER — 見 playerpanel.h。

#include "playerpanel.h"

#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

namespace player {

namespace {

constexpr int kW = 1024;
constexpr int kH = 192;
constexpr int kMargin = 24;
// 時間軸：條本身在 y 58～68，可點的範圍放寬到 40～88
constexpr int kBarY = 58;
constexpr int kBarH = 10;
constexpr int kBarHitTop = 40;
constexpr int kBarHitBottom = 88;
// 按鈕列
constexpr int kBtnTop = 100;
constexpr int kBtnBottom = 180;
constexpr int kBtnGap = 6;

QRect buttonRect(int i)
{
    const int n = PlayerPanel::ButtonCount;
    const int w = (kW - 2 * kMargin - (n - 1) * kBtnGap) / n;
    return QRect(kMargin + i * (w + kBtnGap), kBtnTop, w, kBtnBottom - kBtnTop);
}

// 預乘 alpha 的顏色（Format_ARGB32_Premultiplied 上用 QPainter 畫一般顏色即可，這裡只是方便寫半透明）
QColor rgba(int r, int g, int b, int a)
{
    return QColor(r, g, b, a);
}

void drawIcon(QPainter& p, const QRect& r, int action, bool paused)
{
    // 播放／暫停用圖形畫（字型不一定有 ▶ ❚❚ 這些字元）
    const QPointF c = r.center();
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(240, 240, 240));
    if (action == PlayerPanel::PlayPause) {
        if (paused) {
            QPainterPath tri;
            tri.moveTo(c.x() - 12, c.y() - 16);
            tri.lineTo(c.x() + 16, c.y());
            tri.lineTo(c.x() - 12, c.y() + 16);
            tri.closeSubpath();
            p.drawPath(tri);
        }
        else {
            p.drawRect(QRectF(c.x() - 13, c.y() - 15, 9, 30));
            p.drawRect(QRectF(c.x() + 4, c.y() - 15, 9, 30));
        }
    }
}

constexpr int kBarW = kW - 2 * kMargin;

QString timeText(const PlayerPanel::State& s)
{
    return s.durationSec > 0.0 ? PlayerPanel::formatTime(s.positionSec) + " / " + PlayerPanel::formatTime(s.durationSec)
                               : PlayerPanel::formatTime(s.positionSec);
}

QString statusText(const PlayerPanel::State& s)
{
    if (s.ended) {
        return QStringLiteral("  (ended)");
    }
    if (s.buffering) {
        return s.bufferText.isEmpty() ? QStringLiteral("  (buffering…)") : QStringLiteral("  (%1)").arg(s.bufferText);
    }
    return QString();
}

// 音量的百分比（畫面上的數字）
int volumePercent(const PlayerPanel::State& s)
{
    return static_cast<int>(std::lround(s.volume * 100.0f));
}

// 時間軸填到第幾個像素；片長未知＝沒有時間軸（-1）
int barPixel(const PlayerPanel::State& s)
{
    return s.durationSec > 0.0 ? static_cast<int>(std::lround(kBarW * std::clamp(s.positionSec / s.durationSec, 0.0, 1.0))) : -1;
}

// 指在時間軸上：畫一條線與那裡的時間
bool hoverOnBar(const PlayerPanel::State& s)
{
    return s.durationSec > 0.0 && s.hoverTimeline >= 0.0f && s.seekable;
}

}  // namespace

bool PlayerPanel::sameLook(const State& a, const State& b)
{
    if (a.title != b.title || a.seekable != b.seekable || a.paused != b.paused || a.hover != b.hover || a.formatLabel != b.formatLabel ||
        a.screenLabel != b.screenLabel || a.qualityLabel != b.qualityLabel || a.subtitleLabel != b.subtitleLabel ||
        volumePercent(a) != volumePercent(b) || barPixel(a) != barPixel(b) || hoverOnBar(a) != hoverOnBar(b)) {
        return false;
    }
    if (hoverOnBar(a) && (std::lround(kBarW * a.hoverTimeline) != std::lround(kBarW * b.hoverTimeline) ||
                          formatTime(a.hoverTimeline * a.durationSec) != formatTime(b.hoverTimeline * b.durationSec))) {
        return false;
    }
    return timeText(a) == timeText(b) && statusText(a) == statusText(b);
}

QString PlayerPanel::formatTime(double sec)
{
    if (!(sec >= 0.0)) {
        sec = 0.0;
    }
    else if (sec > 8640000.0) {   // 片長未知時可能是 +inf／極大值，轉 int 前夾住（opt B048）
        sec = 8640000.0;
    }
    const int t = static_cast<int>(sec);
    const int h = t / 3600, m = (t / 60) % 60, s = t % 60;
    return h > 0 ? QString::asprintf("%d:%02d:%02d", h, m, s) : QString::asprintf("%d:%02d", m, s);
}

QImage PlayerPanel::render(const State& s)
{
    QImage img(kW, kH, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    // 背景：深灰半透明圓角
    p.setPen(Qt::NoPen);
    p.setBrush(rgba(18, 18, 22, 215));
    p.drawRoundedRect(QRectF(0, 0, kW, kH), 22, 22);

    QFont f = p.font();
    f.setPixelSize(24);
    p.setFont(f);
    p.setPen(QColor(235, 235, 235));
    // 片名（左）與時間（右）
    const QString time = timeText(s);
    const QString status = statusText(s);
    // 平常留 360；進度的文字翻譯後可能比較長，讓它把片名往左擠
    const int timeW = std::clamp(p.fontMetrics().horizontalAdvance(time + status) + 8, 360, 640);
    const QRect timeRect(kW - kMargin - timeW, 10, timeW, 36);
    p.drawText(timeRect, Qt::AlignRight | Qt::AlignVCenter, time + status);
    const QRect titleRect(kMargin, 10, kW - 2 * kMargin - timeW - 20, 36);
    p.drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(s.title, Qt::ElideMiddle, titleRect.width()));

    // 時間軸
    const QRectF bar(kMargin, kBarY, kBarW, kBarH);
    p.setPen(Qt::NoPen);
    p.setBrush(rgba(90, 90, 100, 230));
    p.drawRoundedRect(bar, kBarH / 2.0, kBarH / 2.0);
    if (s.durationSec > 0.0) {
        const double frac = std::clamp(s.positionSec / s.durationSec, 0.0, 1.0);
        p.setBrush(QColor(60, 150, 255));
        p.drawRoundedRect(QRectF(bar.x(), bar.y(), bar.width() * frac, bar.height()), kBarH / 2.0, kBarH / 2.0);
        p.setBrush(QColor(250, 250, 250));
        p.drawEllipse(QPointF(bar.x() + bar.width() * frac, bar.center().y()), 9, 9);
        if (hoverOnBar(s)) {
            const double hx = bar.x() + bar.width() * s.hoverTimeline;
            p.setBrush(rgba(255, 255, 255, 140));
            p.drawRect(QRectF(hx - 1.5, bar.y() - 8, 3, bar.height() + 16));
            f.setPixelSize(18);
            p.setFont(f);
            p.setPen(QColor(220, 220, 220));
            p.drawText(QRectF(hx - 60, bar.bottom() + 2, 120, 22), Qt::AlignCenter, formatTime(s.hoverTimeline * s.durationSec));
            f.setPixelSize(24);
            p.setFont(f);
        }
    }

    // 按鈕
    const QString labels[ButtonCount] = {
        QStringLiteral("−30s"), QStringLiteral("−10s"), QString(), QStringLiteral("+10s"), QStringLiteral("+30s"),
        QStringLiteral("Vol −"), QStringLiteral("Vol +"), s.formatLabel, s.screenLabel,
        s.qualityLabel.isEmpty() ? QStringLiteral("Quality") : s.qualityLabel,
        QStringLiteral("CC ") + (s.subtitleLabel.isEmpty() ? QStringLiteral("–") : s.subtitleLabel), QStringLiteral("Center"),
        QStringLiteral("Exit")};
    f.setPixelSize(20);
    p.setFont(f);
    for (int i = 0; i < ButtonCount; i++) {
        const QRect r = buttonRect(i);
        const bool hover = s.hover == i;
        const bool disabled = (!s.seekable && i <= Fwd30 && i != PlayPause) || (i == Quality && s.qualityLabel.isEmpty()) ||
                              (i == Subtitles && s.subtitleLabel.isEmpty());
        p.setPen(Qt::NoPen);
        p.setBrush(hover ? QColor(70, 110, 190) : (i == Exit ? rgba(120, 40, 40, 230) : rgba(48, 48, 56, 230)));
        p.drawRoundedRect(QRectF(r), 12, 12);
        if (i == PlayPause) {
            drawIcon(p, r, i, s.paused);
            continue;
        }
        p.setPen(disabled ? QColor(120, 120, 120) : QColor(240, 240, 240));
        if (i == VolDown || i == VolUp) {
            // 音量數字放在兩顆音量鍵下緣
            p.drawText(r.adjusted(0, -14, 0, -14), Qt::AlignCenter, labels[i]);
            f.setPixelSize(16);
            p.setFont(f);
            p.setPen(QColor(180, 180, 180));
            p.drawText(r.adjusted(0, 30, 0, 0), Qt::AlignHCenter | Qt::AlignVCenter,
                       QString::number(volumePercent(s)) + QStringLiteral("%"));
            f.setPixelSize(20);
            p.setFont(f);
            continue;
        }
        p.drawText(r, Qt::AlignCenter | Qt::TextWordWrap, labels[i]);
    }
    p.end();
    return img;
}

QImage PlayerPanel::renderSubtitle(const QString& text, int w, int h)
{
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    if (text.trimmed().isEmpty()) {
        return img;
    }
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    QFont f = p.font();
    f.setPixelSize(46);
    f.setBold(true);
    p.setFont(f);
    const int pad = 16;
    const QRect area(40, 0, w - 80, h - 8);
    QRect br = p.boundingRect(area, Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, text);
    QString shown = text;
    // 超過高度：從前面開始丟行（留最後幾行，跟 YouTube 一樣新的在下面）
    while (br.height() > area.height() - 2 * pad && shown.contains(QLatin1Char('\n'))) {
        shown = shown.mid(shown.indexOf(QLatin1Char('\n')) + 1);
        br = p.boundingRect(area, Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, shown);
    }
    const QRect box = br.adjusted(-pad, -pad / 2, pad, pad / 2).intersected(QRect(0, 0, w, h));
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 170));
    p.drawRoundedRect(QRectF(box), 10, 10);
    p.setPen(QColor(255, 255, 255));
    p.drawText(area, Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, shown);
    p.end();
    return img;
}

QImage PlayerPanel::renderNotice(const QString& text, const QString& label, double progress, int w, int h)
{
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    if (text.isEmpty() && label.isEmpty()) {
        return img;
    }
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    constexpr int kPad = 20;
    constexpr int kLabelPx = 28;
    constexpr int kNoticeBarH = 12;
    const int rowH = label.isEmpty() && progress < 0.0 ? 0 : kLabelPx + 10;  // 下面那一排：進度條＋百分比
    const int maxTextW = w - 40 - 2 * kPad;
    const int maxTextH = h - 2 * kPad - rowH - (rowH > 0 ? 10 : 0);
    QFont f = p.font();
    f.setBold(true);
    QRect br;
    if (!text.isEmpty()) {
        // 先試一行（字級 38～30），放不下才換行（36 起往下縮）
        auto fit = [&](int from, int to, int flags) {
            for (int px = from; px >= to; px -= 2) {
                f.setPixelSize(px);
                p.setFont(f);
                br = p.boundingRect(QRect(0, 0, maxTextW, 1000), Qt::AlignHCenter | flags, text);
                if (br.width() <= maxTextW && br.height() <= maxTextH) {
                    return true;
                }
            }
            return false;
        };
        if (!fit(38, 30, Qt::TextSingleLine)) {
            fit(36, 24, Qt::TextWordWrap);
        }
    }
    const int textH = std::min(br.height(), maxTextH);
    QFont lf = f;
    lf.setPixelSize(kLabelPx);
    const int labelW = label.isEmpty() ? 0 : QFontMetrics(lf, &img).horizontalAdvance(label) + 8;
    const int barW = progress >= 0.0 ? 420 : 0;
    const int rowW = barW + (barW > 0 && labelW > 0 ? 20 : 0) + labelW;
    const int boxW = std::min(w, std::max(br.width(), rowW) + 2 * kPad);
    const int boxH = std::min(h, textH + (textH > 0 && rowH > 0 ? 10 : 0) + rowH + 2 * kPad);
    const QRect box((w - boxW) / 2, h - boxH, boxW, boxH);  // 跟字幕一樣靠下
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 190));
    p.drawRoundedRect(QRectF(box), 14, 14);
    if (textH > 0) {
        p.setPen(QColor(255, 214, 102));
        p.setFont(f);
        p.drawText(QRect((w - maxTextW) / 2, box.top() + kPad, maxTextW, textH), Qt::AlignCenter | Qt::TextWordWrap, text);
    }
    if (rowH > 0) {
        const int y = box.bottom() - kPad - rowH + 1;
        int x = (w - rowW) / 2;
        if (barW > 0) {
            const QRectF bar(x, y + (rowH - kNoticeBarH) / 2.0, barW, kNoticeBarH);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(90, 90, 100));
            p.drawRoundedRect(bar, kNoticeBarH / 2.0, kNoticeBarH / 2.0);
            const double fill = bar.width() * std::clamp(progress, 0.0, 1.0);
            if (fill >= kNoticeBarH) {
                p.setBrush(QColor(60, 150, 255));
                p.drawRoundedRect(QRectF(bar.x(), bar.y(), fill, bar.height()), kNoticeBarH / 2.0, kNoticeBarH / 2.0);
            }
            x += barW + 20;
        }
        p.setPen(QColor(240, 240, 240));
        p.setFont(lf);
        p.drawText(QRect(x, y, labelW, rowH), Qt::AlignLeft | Qt::AlignVCenter, label);
    }
    p.end();
    return img;
}

int PlayerPanel::hitTest(float u, float v, float* seekFrac)
{
    const float x = u * kW, y = v * kH;
    if (y >= kBarHitTop && y <= kBarHitBottom && x >= kMargin - 10 && x <= kW - kMargin + 10) {
        *seekFrac = std::clamp((x - kMargin) / static_cast<float>(kW - 2 * kMargin), 0.0f, 1.0f);
        return Timeline;
    }
    for (int i = 0; i < ButtonCount; i++) {
        const QRect r = buttonRect(i);
        if (x >= r.left() && x <= r.right() && y >= r.top() && y <= r.bottom()) {
            return i;
        }
    }
    return None;
}

}  // namespace player
