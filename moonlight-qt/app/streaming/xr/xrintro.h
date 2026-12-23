/**
 * @file streaming/xr/xrintro.h
 * @brief §VR-DUAL-INTRO（2026-12-08）：一卡一眼場次的過場畫面「異色瞳驅動 ODD-EYE DRIVE」。
 *
 * 一卡一眼（host 兩張顯示卡各畫一隻眼）的 VR 場次，遊戲啟動的那段時間原本是全黑。這裡把那段畫成：兩個發光的環
 * （左青、右洋紅＝兩張卡），各套一圈轉動的符文魔法陣，環裡是一隻閉著的眼；遊戲接上之後眼皮睜開、瞳孔的光圈葉片旋開，
 * 兩隻眼靠攏疊成一個雙色的環，閃一下淡出、露出遊戲畫面。旁邊逐行出現的文字跟著實際的啟動階段走。
 *
 * 造型是自己畫的：成對、正面、圓形光圈加細線刻痕，配色青與洋紅；不取用任何既有商標的輪廓。
 *
 * 這個檔只有繪圖（QImage＋QPainter）與時間軸，不碰 OpenXR：頭盔端由 XrContext 的背景執行緒每 33 ms 畫一張、
 * 上傳到一塊浮在空間裡的面板；開發機用 tests/xr_intro 直接輸出預覽圖。
 *
 * 不演假的：一卡一眼中途退成單卡（host 的通知）時，右眼闔上、變暗，文字寫明，不會照樣播「同調」。
 * 兩隻眼的顏色只畫在場景裡（兩眼都看得到兩個環），不是真的讓左右眼看到不同顏色——那樣會很不舒服。
 */
#pragma once

#include <QColor>
#include <QFont>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPointF>
#include <QPolygonF>
#include <QRadialGradient>
#include <QString>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace XrIntro {

// 這一場的資訊（開始時定下來）
struct Info {
    QString gpuName;      // host 的顯示卡名稱（兩張同型；空的就不顯示）
    int eyeWidth = 0;     // 每眼像素
    int eyeHeight = 0;
    int hz = 0;
    bool chinese = false; // 介面語系是中文：詠唱用中文、底下小字英文；否則只有英文
    QString tip;          // §TIPS：等待時右下角的一條操作說明（已翻譯；空的就不顯示）
};

// 時間軸：t＝開始後幾秒；activeAt＝遊戲接上（host 進 ACTIVE）是第幾秒，< 0＝還沒；degradedAt＝退成單卡是第幾秒，< 0＝沒有
struct Timeline {
    double t = 0.0;
    double activeAt = -1.0;
    double degradedAt = -1.0;
};

constexpr int kWidth = 1280;
constexpr int kHeight = 720;
constexpr double kMinWait = 2.6;   // 前段（兩個魔法陣點亮）至少跑這麼久才能進開眼
constexpr double kOpen = 0.9;      // 開眼
constexpr double kMerge = 0.9;     // 兩眼靠攏
constexpr double kHold = 0.35;     // 疊在一起停一下
constexpr double kFade = 0.7;      // 淡出

// 收尾（開眼）從第幾秒開始；還沒有 activeAt 就是「還沒」
inline double finishAt(const Timeline& tl)
{
    return tl.activeAt < 0.0 ? -1.0 : std::max(tl.activeAt, kMinWait);
}

// 整段播完了沒（播完之後不必再畫、面板收掉）
inline bool finished(const Timeline& tl)
{
    const double f = finishAt(tl);
    return f >= 0.0 && tl.t >= f + kOpen + kMerge + kHold + kFade;
}

namespace detail {

inline double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }
// 緩入緩出
inline double ease(double v)
{
    v = clamp01(v);
    return v * v * (3.0 - 2.0 * v);
}

constexpr double kPi = 3.14159265358979323846;

inline QPointF polar(const QPointF& c, double r, double a)
{
    return QPointF(c.x() + r * std::cos(a), c.y() + r * std::sin(a));
}

// 固定種子的小亂數（符文的刻痕每次都一樣）
struct Lcg {
    uint32_t s;
    explicit Lcg(uint32_t seed) : s(seed) {}
    double next()  // 0..1
    {
        s = s * 1664525u + 1013904223u;
        return static_cast<double>((s >> 8) & 0xffffffu) / 16777215.0;
    }
    double range(double a, double b) { return a + (b - a) * next(); }
};

inline QColor withAlpha(const QColor& c, double a)
{
    QColor o = c;
    o.setAlphaF(static_cast<float>(clamp01(a) * c.alphaF()));
    return o;
}

// 發光的筆畫：同一條路徑畫三次（寬而淡、中、細而亮）
inline void glowPath(QPainter& p, const QPainterPath& path, const QColor& c, double w, double alpha)
{
    if (alpha <= 0.003) {
        return;
    }
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(withAlpha(c, alpha * 0.10), w * 5.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(path);
    p.setPen(QPen(withAlpha(c, alpha * 0.28), w * 2.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(path);
    p.setPen(QPen(withAlpha(c, alpha), w, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(path);
}

inline void thinPath(QPainter& p, const QPainterPath& path, const QColor& c, double w, double alpha)
{
    if (alpha <= 0.003) {
        return;
    }
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(withAlpha(c, alpha), w, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPath(path);
}

// 一隻眼。c＝中心、R＝外環半徑、col＝顏色、lit＝符文點亮到幾成（0..1）、open＝眼皮張開（0＝闔上）、aperture＝光圈旋開、
// phase＝魔法陣轉到哪裡（弧度）、seed＝符文種子、alpha＝整隻眼的亮度
inline void drawEye(QPainter& p, const QPointF& c, double R, const QColor& col, double lit, double open, double aperture, double phase,
                    uint32_t seed, double alpha)
{
    if (alpha <= 0.003) {
        return;
    }
    // 外環：一道主環、內外各一道細環
    {
        QPainterPath ring;
        ring.addEllipse(c, R, R);
        glowPath(p, ring, col, 2.2, alpha);
        QPainterPath thin;
        thin.addEllipse(c, R * 0.86, R * 0.86);
        thin.addEllipse(c, R * 1.12, R * 1.12);
        thinPath(p, thin, col, 1.0, alpha * 0.45);
    }
    // 十二道刻度（和魔法陣反向慢轉）
    {
        QPainterPath ticks;
        for (int i = 0; i < 12; i++) {
            const double a = -phase * 0.6 + i * kPi / 6.0;
            ticks.moveTo(polar(c, R * 1.12, a));
            ticks.lineTo(polar(c, R * 1.19, a));
        }
        thinPath(p, ticks, col, 1.6, alpha * 0.5);
    }
    // 符文：一圈 40 個，每個兩三筆短刻痕（自創的記號，不對應任何文字）；只畫到 lit 的比例
    {
        Lcg rnd(seed);
        const int n = 40;
        const int shown = static_cast<int>(std::floor(clamp01(lit) * n + 0.5));
        QPainterPath runes;
        for (int i = 0; i < n; i++) {
            const int strokes = rnd.next() < 0.5 ? 2 : 3;
            for (int k = 0; k < 3; k++) {
                // 三筆都取亂數（就算只畫兩筆），這樣每個符文的形狀不受前面畫幾筆影響
                const double a0 = rnd.range(-0.05, 0.05), r0 = rnd.range(-0.06, 0.06), r1 = rnd.range(-0.07, 0.07),
                             a1 = rnd.range(-0.05, 0.05);
                if (i >= shown || k >= strokes) {
                    continue;
                }
                const double a = phase + i * 2.0 * kPi / n;
                const double ra = R * (0.93 + r0);
                runes.moveTo(polar(c, ra, a + a0));
                runes.lineTo(polar(c, ra + R * r1, a + a0 + a1));
            }
        }
        glowPath(p, runes, col, 1.5, alpha * 0.95);
    }
    // 內接的兩個三角形（眼皮開始張開才浮現）
    if (open > 0.08) {
        QPainterPath tri;
        for (int s = 0; s < 2; s++) {
            const double off = s * kPi;
            QPointF first;
            for (int k = 0; k < 3; k++) {
                const QPointF pt = polar(c, R * 0.80, phase * 0.4 + off + k * 2.0 * kPi / 3.0);
                if (k == 0) {
                    tri.moveTo(pt);
                    first = pt;
                }
                else {
                    tri.lineTo(pt);
                }
            }
            tri.lineTo(first);
        }
        thinPath(p, tri, col, 1.0, alpha * 0.40 * clamp01((open - 0.08) / 0.4));
    }
    // 眼皮：上下兩道弧圍成杏仁形
    const double ew = R * 0.74;
    const double eh = std::max(R * 0.018, R * 0.46 * clamp01(open));
    QPainterPath lids, almond;
    {
        QPolygonF up, lo;
        const int n = 48;
        for (int i = 0; i <= n; i++) {
            const double t = -1.0 + 2.0 * i / n;
            const double y = std::pow(std::max(0.0, 1.0 - t * t), 0.85) * eh;
            up << QPointF(c.x() + ew * t, c.y() - y);
            lo << QPointF(c.x() + ew * t, c.y() + y);
        }
        lids.addPolygon(up);
        QPainterPath lower;
        lower.addPolygon(lo);
        lids.addPath(lower);
        QPolygonF all = up;
        for (int i = lo.size() - 1; i >= 0; i--) {
            all << lo[i];
        }
        almond.addPolygon(all);
        almond.closeSubpath();
    }
    // 虹膜與光圈葉片：只在杏仁形裡面看得到
    if (open > 0.10) {
        p.save();
        p.setClipPath(almond);
        const double ir = R * 0.40;
        const double hole = ir * (0.10 + 0.34 * clamp01(aperture));
        QPainterPath iris;
        iris.addEllipse(c, ir, ir);
        glowPath(p, iris, col, 2.4, alpha);
        QPainterPath inner;
        inner.addEllipse(c, ir * 0.72, ir * 0.72);
        thinPath(p, inner, col, 1.0, alpha * 0.45);
        QPainterPath blades;
        const int nb = 7;
        for (int i = 0; i < nb; i++) {
            const double a = phase * 1.5 + i * 2.0 * kPi / nb;
            blades.moveTo(polar(c, ir * 0.98, a));
            blades.lineTo(polar(c, hole, a + 1.15));
        }
        blades.addEllipse(c, hole, hole);
        glowPath(p, blades, col, 1.6, alpha * 0.95);
        if (aperture > 0.55) {
            const double k = clamp01((aperture - 0.55) / 0.45);
            p.setPen(Qt::NoPen);
            p.setBrush(withAlpha(col, alpha * 0.25 * k));
            p.drawEllipse(c, hole * 0.95, hole * 0.95);
            p.setBrush(withAlpha(col.lighter(135), alpha * k));
            p.drawEllipse(c, hole * 0.42, hole * 0.42);
        }
        p.restore();
    }
    glowPath(p, lids, col, 2.6, alpha);
    // 眼角：兩端各三道階梯短刻痕
    {
        QPainterPath marks;
        for (int sgn = -1; sgn <= 1; sgn += 2) {
            for (int k = 0; k < 3; k++) {
                const double x0 = c.x() + sgn * (ew + R * (0.045 + 0.065 * k));
                const double h = R * 0.02 * (3 - k);
                marks.moveTo(QPointF(x0, c.y() - h));
                marks.lineTo(QPointF(x0 + sgn * R * 0.045, c.y() + h));
            }
        }
        thinPath(p, marks, col, 1.6, alpha * 0.5);
    }
}

struct Line {
    const char* zh;  // UTF-8
    const char* en;
};

}  // namespace detail

/**
 * 畫一張。fmt＝要的 QImage 格式（ARGB32 或 RGBA8888，內容不預乘）；w、h 預設 1280x720，其他尺寸照比例縮放。
 * 背景是半透明的黑（遊戲畫面在後面），淡出時整張變透明。
 */
inline QImage render(const Info& info, const Timeline& tl, QImage::Format fmt = QImage::Format_ARGB32, int w = kWidth, int h = kHeight)
{
    using namespace detail;
    QImage img(w, h, fmt);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.scale(static_cast<double>(w) / kWidth, static_cast<double>(h) / kHeight);

    const double t = tl.t;
    const double fin = finishAt(tl);
    const bool degraded = tl.degradedAt >= 0.0;
    const double sinceFin = fin >= 0.0 ? t - fin : -1.0;
    const double mergeT = sinceFin - kOpen;            // 靠攏進行到第幾秒
    const double fadeT = sinceFin - kOpen - kMerge - kHold;
    const double global = 1.0 - ease(fadeT / kFade);   // 整體亮度（淡出）
    const double appear = ease(t / 0.5);               // 一開始淡入

    // 背景：半透明黑，中央一圈很淡的暈
    p.fillRect(QRectF(0, 0, kWidth, kHeight), QColor(4, 5, 10, static_cast<int>(225 * global * appear)));
    {
        QRadialGradient g(QPointF(kWidth * 0.5, kHeight * 0.39), kWidth * 0.42);
        g.setColorAt(0.0, QColor(40, 46, 78, static_cast<int>(70 * global * appear)));
        g.setColorAt(1.0, QColor(0, 0, 0, 0));
        p.fillRect(QRectF(0, 0, kWidth, kHeight), g);
    }

    const QColor cyan(60, 225, 255), magenta(255, 70, 190), gold(255, 214, 140), white(232, 238, 250);
    const double R = 118.0;
    const double cy = kHeight * 0.37;
    // 兩眼的位置：平常在左右，靠攏時往中間（疊到剩一小段錯開）
    const double sep0 = kWidth * 0.19, sep1 = kWidth * 0.045;
    double sep = sep0;
    if (!degraded && mergeT > 0.0) {
        sep = sep0 + (sep1 - sep0) * ease(mergeT / kMerge);
    }
    // 退成單卡：右眼闔上變暗，左眼自己移到中間
    const double dg = degraded ? ease((t - tl.degradedAt) / 0.8) : 0.0;
    double lx = kWidth * 0.5 - sep, rx = kWidth * 0.5 + sep;
    if (degraded && mergeT > 0.0) {
        lx = kWidth * 0.5 - sep0 * (1.0 - ease(mergeT / kMerge));
    }

    // 點亮、開眼、光圈
    const double litL = clamp01((t - 0.2) / 1.2), litR = clamp01((t - 0.9) / 1.2);
    const double breathe = 0.035 + 0.02 * std::sin(t * 1.7);
    double openL = breathe, openR = 0.035 + 0.02 * std::sin(t * 1.7 + 1.3);
    double apL = 0.0, apR = 0.0;
    if (sinceFin >= 0.0) {
        openL = std::max(openL, ease(sinceFin / 0.55));
        openR = std::max(openR, ease((sinceFin - 0.15) / 0.55));
        apL = ease((sinceFin - 0.30) / 0.5);
        apR = ease((sinceFin - 0.42) / 0.5);
    }
    openR *= (1.0 - dg);
    apR *= (1.0 - dg);
    const double alphaL = global * appear;
    const double alphaR = global * appear * (1.0 - 0.72 * dg);
    drawEye(p, QPointF(lx, cy), R, cyan, litL, openL, apL, t * 0.35, 11u, alphaL);
    drawEye(p, QPointF(rx, cy), R, magenta, litR, openR, apR, 1.0 - t * 0.28, 23u, alphaR);

    // 疊在一起的那一下：中央閃一下
    if (!degraded && mergeT > kMerge * 0.75) {
        const double k = (mergeT - kMerge * 0.75) / (kMerge * 0.25 + kHold);
        const double flash = k < 0.35 ? k / 0.35 : std::max(0.0, 1.0 - (k - 0.35) / 0.9);
        QRadialGradient g(QPointF(kWidth * 0.5, cy), R * 2.6);
        g.setColorAt(0.0, QColor(255, 255, 255, static_cast<int>(210 * flash * global)));
        g.setColorAt(0.35, QColor(190, 170, 255, static_cast<int>(90 * flash * global)));
        g.setColorAt(1.0, QColor(0, 0, 0, 0));
        p.fillRect(QRectF(0, 0, kWidth, kHeight), g);
    }

    // 文字
    QFont base = p.font();
    auto setFont = [&](int px, bool bold) {
        QFont f = base;
        f.setPixelSize(px);
        f.setBold(bold);
        p.setFont(f);
    };
    const double textA = global * appear;
    // 標題
    setFont(info.chinese ? 34 : 30, true);
    p.setPen(withAlpha(white, textA));
    p.drawText(QPointF(56, 70), info.chinese ? QString::fromUtf8("異色瞳驅動") : QStringLiteral("ODD-EYE DRIVE"));
    if (info.chinese) {
        setFont(17, false);
        p.setPen(withAlpha(QColor(150, 160, 188), textA));
        p.drawText(QPointF(58, 96), QStringLiteral("ODD-EYE DRIVE"));
    }
    // 兩眼下面的標示（靠攏之後換成一行）
    {
        const QString res = info.eyeWidth > 0 ? QStringLiteral("%1 × %2").arg(info.eyeWidth).arg(info.eyeHeight) : QString();
        const QString gpu = info.gpuName.isEmpty() ? QString() : QStringLiteral(" · ") + info.gpuName;
        const double labelA = textA * (mergeT > 0.0 ? 1.0 - ease(mergeT / 0.4) : 1.0);
        setFont(15, false);
        if (labelA > 0.01) {
            p.setPen(withAlpha(cyan, labelA));
            p.drawText(QRectF(lx - 200, cy + R * 1.34, 400, 22), Qt::AlignHCenter | Qt::AlignVCenter, QStringLiteral("L · GPU 0") + gpu);
            p.setPen(withAlpha(magenta, labelA * (1.0 - 0.6 * dg)));
            p.drawText(QRectF(rx - 200, cy + R * 1.34, 400, 22), Qt::AlignHCenter | Qt::AlignVCenter, QStringLiteral("R · GPU 1") + gpu);
            if (!res.isEmpty()) {
                p.setPen(withAlpha(cyan.darker(170), labelA));
                p.drawText(QRectF(lx - 200, cy + R * 1.34 + 22, 400, 20), Qt::AlignHCenter | Qt::AlignVCenter, res);
                p.setPen(withAlpha(magenta.darker(170), labelA * (1.0 - 0.6 * dg)));
                p.drawText(QRectF(rx - 200, cy + R * 1.34 + 22, 400, 20), Qt::AlignHCenter | Qt::AlignVCenter, res);
            }
        }
        const double oneA = textA * (mergeT > 0.2 ? ease((mergeT - 0.2) / 0.4) : 0.0);
        if (oneA > 0.01 && !degraded) {
            QString one = QStringLiteral("GPU 0 + GPU 1");
            if (!res.isEmpty()) {
                one += QStringLiteral(" · ") + res + (info.chinese ? QString::fromUtf8("（每眼）") : QStringLiteral(" per eye"));
            }
            if (info.hz > 0) {
                one += QStringLiteral(" · %1 Hz").arg(info.hz);
            }
            p.setPen(withAlpha(QColor(214, 220, 240), oneA));
            p.drawText(QRectF(kWidth * 0.5 - 400, cy + R * 1.34, 800, 22), Qt::AlignHCenter | Qt::AlignVCenter, one);
        }
    }
    // 詠唱：逐行出現，最新的一行是金色
    struct Shown {
        Line line;
        double at;
    };
    QVector<Shown> lines;
    static const Line kLeft = {"左眼術式　展開", "LEFT EYE  ·  SIGIL DEPLOYED"};
    static const Line kRight = {"右眼術式　展開", "RIGHT EYE  ·  SIGIL DEPLOYED"};
    static const Line kWait = {"等待遊戲啟動", "WAITING FOR THE GAME"};
    static const Line kOpenEyes = {"開眼", "EYES OPEN"};
    static const Line kSync = {"雙瞳同調率 100%", "BOTH EYES IN SYNC  ·  100%"};
    static const Line kRelease = {"限制解除", "LIMITER RELEASED"};
    static const Line kSingle = {"右眼術式　中止——改由單卡驅動", "RIGHT EYE STOPPED  ·  ONE GPU DRIVES BOTH EYES"};
    lines.push_back({kLeft, 0.3});
    lines.push_back({kRight, 1.0});
    // §REVIEW-1215 R073：不修——台詞照固定順序排、不照時間：開眼之後才退成單卡（degradedAt > fin）時，「右眼術式 中止」
    // 排在「開眼」上面、也不是最新高亮的那一行。只是開場動畫的字幕順序；改成依時間排序會動到版面（tests/xr_intro 有退成單卡的案例），畫出來的樣子要看圖才能確認
    if (degraded) {
        lines.push_back({kSingle, tl.degradedAt});
    }
    if (fin < 0.0) {
        lines.push_back({kWait, 2.3});
    }
    else {
        lines.push_back({kOpenEyes, fin});
        if (!degraded) {
            lines.push_back({kSync, fin + kOpen + kMerge * 0.55});
            lines.push_back({kRelease, fin + kOpen + kMerge});
        }
    }
    int newest = -1;
    for (int i = 0; i < lines.size(); i++) {
        if (t >= lines[i].at) {
            newest = i;
        }
    }
    const double lineH = info.chinese ? 46.0 : 34.0;
    const double y0 = kHeight - 56.0 - lineH * 4.0;  // 最多五行，最後一行的小字離底邊約 40
    int row = 0;
    for (int i = 0; i < lines.size(); i++) {
        if (t < lines[i].at) {
            continue;
        }
        const double a = textA * ease((t - lines[i].at) / 0.25);
        const bool now = i == newest;
        const QColor c = now ? gold : white;
        const double y = y0 + row * lineH;
        const bool waiting = lines[i].line.zh == kWait.zh;
        // 等待那一行後面跟著會動的點
        QString dots;
        if (waiting) {
            dots = QString(static_cast<int>(std::fmod(t * 1.5, 4.0)), QLatin1Char('.'));
        }
        if (info.chinese) {
            setFont(22, now);
            p.setPen(withAlpha(c, a));
            p.drawText(QPointF(56, y), (now ? QString::fromUtf8("＞ ") : QString::fromUtf8("　 ")) + QString::fromUtf8(lines[i].line.zh) + dots);
            setFont(13, false);
            p.setPen(withAlpha(c.darker(165), a));
            p.drawText(QPointF(92, y + 17), QString::fromUtf8(lines[i].line.en));
        }
        else {
            setFont(19, now);
            p.setPen(withAlpha(c, a));
            QString en = QString::fromUtf8(lines[i].line.en);
            p.drawText(QPointF(56, y), (now ? QStringLiteral("> ") : QStringLiteral("  ")) + en + dots);
        }
        row++;
    }
    // §TIPS：操作說明放在右下（左下是詠唱），開眼時淡出。長的譯文縮小字級，最小 16
    const double tipA = textA * ease((t - 0.3) / 0.4) * (sinceFin >= 0.0 ? 1.0 - ease(sinceFin / 0.4) : 1.0);
    if (!info.tip.isEmpty() && tipA > 0.01) {
        const QRectF box(kWidth * 0.53, y0 - 24.0, kWidth * 0.47 - 56.0, kHeight - 40.0 - (y0 - 24.0));
        const int flags = Qt::AlignRight | Qt::AlignBottom | Qt::TextWordWrap;
        for (int px = 24; px >= 16; px -= 2) {
            setFont(px, false);
            const QRectF need = p.boundingRect(box, flags, info.tip);
            if (px == 16 || (need.height() <= box.height() && need.width() <= box.width())) {
                break;
            }
        }
        p.setPen(withAlpha(QColor(200, 208, 228), tipA));
        p.drawText(box, flags, info.tip);
    }
    p.end();
    return img;
}

}  // namespace XrIntro
