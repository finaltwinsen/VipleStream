// VipleStream §VR-DUAL-INTRO：過場畫面的預覽與基本檢查（不需要頭盔、不需要 OpenXR）。
// 用法：intro_test <輸出目錄>
// 輸出：
//   zh_<n>_<名稱>.png / en_<n>_<名稱>.png  各階段的單張（1280x720）
//   sheet_zh.png                          六個時間點排成一張（給人看的總覽）
//   seq/f_0000.png …                      一整段（等 6 秒後遊戲接上）每 1/15 秒一張，可用 ffmpeg 組成影片
// 檢查（失敗回 1）：時間軸的 finished() 與淡出後的畫面全透明；退成單卡時不出現「同調」的那一下。
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>

#include <cstdio>

#include "streaming/xr/xrintro.h"

static int g_Fail = 0;
#define CHECK(c) \
    do { \
        if (!(c)) { \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
            g_Fail++; \
        } \
    } while (0)

// 給人看的圖：墊一層深色底（面板本身是半透明的，直接存檔會看不出暗部）
static QImage onDark(const QImage& src)
{
    QImage out(src.size(), QImage::Format_RGB32);
    out.fill(QColor(0, 0, 0));
    QPainter p(&out);
    p.drawImage(0, 0, src);
    return out;
}

static int maxAlpha(const QImage& img)
{
    int m = 0;
    for (int y = 0; y < img.height(); y += 4) {
        for (int x = 0; x < img.width(); x += 4) {
            m = qMax(m, qAlpha(img.pixel(x, y)));
        }
    }
    return m;
}

// 「同調」的閃光：看眼睛正上方、外環之外的那一小塊（環與瞳孔都畫不到那裡，只有閃光的暈會到）比背景亮多少
static int flashGlow(const QImage& img)
{
    long long sum = 0;
    int n = 0;
    const int cx = img.width() / 2, cy = static_cast<int>(img.height() * 0.37) - 175;
    for (int y = cy - 5; y <= cy + 5; y++) {
        for (int x = cx - 5; x <= cx + 5; x++) {
            const QRgb px = img.pixel(x, y);
            sum += qMax(qRed(px), qMax(qGreen(px), qBlue(px))) * qAlpha(px) / 255;
            n++;
        }
    }
    return static_cast<int>(sum / n);
}

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    const QString out = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral(".");
    QDir().mkpath(out);
    QDir().mkpath(out + QStringLiteral("/seq"));

    XrIntro::Info info;
    info.gpuName = QStringLiteral("GeForce GTX 1660 Ti");
    info.eyeWidth = 2160;
    info.eyeHeight = 2160;
    info.hz = 144;

    // ── 時間軸 ──
    {
        XrIntro::Timeline tl;
        tl.t = 100.0;
        CHECK(!XrIntro::finished(tl));  // 遊戲沒接上就一直等，不會自己結束
        tl.activeAt = 0.5;              // 很早就接上：還是要等前段跑完
        CHECK(XrIntro::finishAt(tl) == XrIntro::kMinWait);
        tl.t = XrIntro::kMinWait + 1.0;
        CHECK(!XrIntro::finished(tl));
        tl.t = XrIntro::kMinWait + XrIntro::kOpen + XrIntro::kMerge + XrIntro::kHold + XrIntro::kFade + 0.01;
        CHECK(XrIntro::finished(tl));
        tl.activeAt = 8.0;
        tl.t = 8.0 + XrIntro::kOpen + XrIntro::kMerge + XrIntro::kHold + XrIntro::kFade - 0.05;
        CHECK(!XrIntro::finished(tl));
    }

    struct Shot {
        const char* name;
        double t, activeAt, degradedAt;
    };
    const double a = 6.0;  // 遊戲在第 6 秒接上
    const Shot shots[] = {
        {"1_left_sigil", 0.9, -1, -1},
        {"2_both_sigils", 2.4, -1, -1},
        {"3_waiting", 4.5, -1, -1},
        {"4_eyes_open", a + 0.85, a, -1},
        {"5_sync", a + XrIntro::kOpen + XrIntro::kMerge + 0.12, a, -1},
        {"6_fade", a + XrIntro::kOpen + XrIntro::kMerge + XrIntro::kHold + XrIntro::kFade * 0.6, a, -1},
        {"7_single_gpu", a + XrIntro::kOpen + 0.5, a, 4.0},
    };
    for (int lang = 0; lang < 2; lang++) {
        info.chinese = lang == 0;
        // §TIPS：等待時右下角的操作說明（譯文長的那一種）
        info.tip = info.chinese ? QString::fromUtf8("提示： VR 串流：同一手按住選單鍵並按下搖桿 1 秒，顯示或隱藏串流狀態面板")
                                : QStringLiteral("Tip: VR stream: hold menu and press the thumbstick on one hand for one second to show or hide the "
                                                 "stream status panel");
        QVector<QImage> imgs;
        for (const Shot& s : shots) {
            XrIntro::Timeline tl;
            tl.t = s.t;
            tl.activeAt = s.activeAt;
            tl.degradedAt = s.degradedAt;
            const QImage img = XrIntro::render(info, tl);
            CHECK(img.width() == XrIntro::kWidth && img.height() == XrIntro::kHeight);
            CHECK(maxAlpha(img) > 100);
            const QImage shown = onDark(img);
            shown.save(QStringLiteral("%1/%2_%3.png").arg(out, info.chinese ? QStringLiteral("zh") : QStringLiteral("en"), QString::fromLatin1(s.name)));
            imgs.push_back(shown);
        }
        // 總覽：前六張排成 3x2，每張縮成 640x360
        QImage sheet(1920, 720, QImage::Format_RGB32);
        sheet.fill(Qt::black);
        QPainter p(&sheet);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        for (int i = 0; i < 6 && i < imgs.size(); i++) {
            p.drawImage(QRect((i % 3) * 640, (i / 3) * 360, 640, 360), imgs[i]);
        }
        p.end();
        sheet.save(QStringLiteral("%1/sheet_%2.png").arg(out, info.chinese ? QStringLiteral("zh") : QStringLiteral("en")));
    }

    // ── 淡出之後整張透明；退成單卡沒有「同調」的閃光 ──
    info.chinese = true;
    {
        XrIntro::Timeline tl;
        tl.activeAt = a;
        tl.t = a + XrIntro::kOpen + XrIntro::kMerge + XrIntro::kHold + XrIntro::kFade + 0.02;
        CHECK(maxAlpha(XrIntro::render(info, tl)) <= 2);
        tl.t = a + XrIntro::kOpen + XrIntro::kMerge + 0.12;
        const int flash = flashGlow(XrIntro::render(info, tl));
        tl.degradedAt = 4.0;
        const int noFlash = flashGlow(XrIntro::render(info, tl));
        printf("flash glow above the eyes: dual=%d single-gpu=%d\n", flash, noFlash);
        CHECK(flash > 25);
        CHECK(noFlash < flash / 2);
    }

    // ── 一整段：每 1/15 秒一張 ──
    {
        XrIntro::Timeline tl;
        int n = 0;
        for (double t = 0.0;; t += 1.0 / 15.0) {
            tl.t = t;
            tl.activeAt = t >= a ? a : -1.0;
            if (XrIntro::finished(tl)) {
                break;
            }
            onDark(XrIntro::render(info, tl)).save(QStringLiteral("%1/seq/f_%2.png").arg(out).arg(n++, 4, 10, QLatin1Char('0')));
        }
        printf("sequence: %d frames\n", n);
        CHECK(n > 100 && n < 200);
    }

    printf(g_Fail ? "FAILED (%d)\n" : "all passed\n", g_Fail);
    return g_Fail ? 1 : 0;
}
