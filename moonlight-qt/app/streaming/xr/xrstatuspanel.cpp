// VipleStream 2.0 §VR-HUD（2026-12-17）：頭盔「串流狀態」面板的文字與貼圖。說明見 xrstatuslogic.h、xrstatuspanel.h。
#include "xrstatuspanel.h"

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFont>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QStringList>
#include <QTransform>
#include <QTranslator>

#include <algorithm>
#include <cstdio>

namespace xrstatus {

namespace {

// 「·」「×」不放進要翻譯的原文（原文維持 ASCII），在這裡接上
QString sizeText(int w, int h)
{
    return QString::number(w) + QChar(0x00D7) + QString::number(h);
}

Segment seg(const QString& full, const QString& brief = QString(), bool warn = false)
{
    Segment s;
    s.full = full;
    s.brief = brief;
    s.warn = warn;
    return s;
}

}  // namespace

// 既有的句子沿用 Session 的翻譯 context（30 個語系已經有譯文），新加的短說法放在 XrStatusPanel
ReasonText dualUnavailableReason(int reason, DualMode mode)
{
    ReasonText t;
    switch (reason) {
    case VIPLE_VR_DUAL_UNAVAIL_DISABLED:
        t.toast = QCoreApplication::translate("Session", "it is disabled on the host");
        t.panel = QCoreApplication::translate("XrStatusPanel", "turned off on the host");
        t.brief = QCoreApplication::translate("XrStatusPanel", "off on the host");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU:
        t.toast = QCoreApplication::translate("Session", "the host lacks a second usable NVIDIA GPU");
        t.panel = QCoreApplication::translate("XrStatusPanel", "no second usable NVIDIA card");
        t.brief = QCoreApplication::translate("XrStatusPanel", "no second card");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED:
        t.toast = QCoreApplication::translate("Session", "this game is not supported");
        t.panel = t.toast;
        t.brief = QCoreApplication::translate("XrStatusPanel", "unsupported game");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE:
        t.toast = QCoreApplication::translate("Session", "this game failed before (clear in host VR tab)");
        t.panel = QCoreApplication::translate("XrStatusPanel", "this game failed with two before");
        t.brief = QCoreApplication::translate("XrStatusPanel", "failed before");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION:
        t.toast = QCoreApplication::translate("Session", "host requirements are not met this session");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the host cannot do it this time");
        t.brief = QCoreApplication::translate("XrStatusPanel", "host not ready");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_CLOSE_STEAMVR:
        t.toast = QCoreApplication::translate("Session", "SteamVR was opened by hand on the host; close it there, then start the game again");
        t.panel = QCoreApplication::translate("XrStatusPanel", "close SteamVR on the host first");
        t.brief = QCoreApplication::translate("XrStatusPanel", "close host SteamVR");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT:
        t.toast = QCoreApplication::translate("Session", "the game uses anti-cheat, so the files this needs are not added to it");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the game uses anti-cheat");
        t.brief = QCoreApplication::translate("XrStatusPanel", "anti-cheat");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API:
        t.toast = QCoreApplication::translate("Session", "it does not work with the way this game draws its graphics (for example Direct3D 12 only)");
        t.panel = QCoreApplication::translate("XrStatusPanel", "does not work with this game's graphics");
        t.brief = QCoreApplication::translate("XrStatusPanel", "game's graphics");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_PAIR:
        t.toast = QCoreApplication::translate("Session", "the two graphics cards are a poor match");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the two cards are a poor match");
        t.brief = QCoreApplication::translate("XrStatusPanel", "poor match");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER:
        t.toast = QCoreApplication::translate("Session", "this device cannot decode two HEVC streams, or the video codec setting does not allow HEVC");
        t.panel = QCoreApplication::translate("XrStatusPanel", "needs HEVC on the headset");
        t.brief = QCoreApplication::translate("XrStatusPanel", "needs HEVC");
        break;
    case VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF:
        t.toast = QCoreApplication::translate("Session", "it is turned off in this device's settings");
        t.panel = QCoreApplication::translate("XrStatusPanel", "turned off in settings");
        t.brief = QCoreApplication::translate("XrStatusPanel", "turned off");
        break;
    default:
        t.toast = QCoreApplication::translate("Session", "unavailable on the host");
        if (mode == DualMode::Auto) {
            // 主機沒有說得更細。「自動」時多半是它決定這款遊戲先用一張；想用兩張可以把設定改成「啟用」
            t.panel = QCoreApplication::translate("XrStatusPanel", "Automatic chose it; try On");
            t.brief = QCoreApplication::translate("XrStatusPanel", "Automatic");
        }
        else {
            t.panel = t.toast;
            t.brief = QCoreApplication::translate("XrStatusPanel", "not available");
        }
        break;
    }
    return t;
}

ReasonText dualStoppedReason(int reason)
{
    ReasonText t;
    switch (reason) {
    case 1:  // DegradeReason::Unsupported（Sunshine/tools/linux_vr/common/viple_vr_ipc_proto.h）
        t.toast = QCoreApplication::translate("Session", "the game used a feature the second graphics card cannot mirror");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the game uses something only one can do");
        t.brief = QCoreApplication::translate("XrStatusPanel", "unsupported feature");
        break;
    case 2:  // AddressDiffers
        t.toast = QCoreApplication::translate("Session", "the two graphics cards use different memory addresses");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the cards' memory does not line up");
        t.brief = QCoreApplication::translate("XrStatusPanel", "memory mismatch");
        break;
    case 3:  // StereoUnknown
        t.toast = QCoreApplication::translate("Session", "the host could not tell the game's two eyes apart");
        t.panel = QCoreApplication::translate("XrStatusPanel", "could not tell the two eyes apart");
        t.brief = QCoreApplication::translate("XrStatusPanel", "eyes unclear");
        break;
    case 4:  // VerifyMismatch（§DUAL-VERIFY）
        t.toast = QCoreApplication::translate("Session", "the two graphics cards drew different pictures");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the cards drew different pictures");
        t.brief = QCoreApplication::translate("XrStatusPanel", "pictures differed");
        break;
    case 5:  // DevInjected
        t.toast = QCoreApplication::translate("Session", "test injection");
        t.panel = t.toast;
        break;
    case 6:  // CaptureUnreachable
        t.toast = QCoreApplication::translate("Session", "the host could not collect the pictures from both graphics cards");
        t.panel = QCoreApplication::translate("XrStatusPanel", "could not collect both pictures");
        t.brief = QCoreApplication::translate("XrStatusPanel", "capture failed");
        break;
    case 7:  // SecondOutOfMemory（§DUAL-BFAIL：第二張卡自己出錯，第一張卡當場接手，畫面不斷）
        t.toast = QCoreApplication::translate("Session", "the second graphics card ran out of memory");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the second card ran out of memory");
        t.brief = QCoreApplication::translate("XrStatusPanel", "second card memory");
        break;
    case 8:  // SecondError
        t.toast = QCoreApplication::translate("Session", "the second graphics card reported an error");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the second card ran into an error");
        t.brief = QCoreApplication::translate("XrStatusPanel", "second card error");
        break;
    case 9:  // SecondHung
        t.toast = QCoreApplication::translate("Session", "the second graphics card stopped responding");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the second card stopped responding");
        t.brief = QCoreApplication::translate("XrStatusPanel", "second card stuck");
        break;
    case VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU:
        t.toast = QCoreApplication::translate("Session", "it did not work with this game; restarting the game on one graphics card");
        t.panel = QCoreApplication::translate("XrStatusPanel", "two did not work with this game");
        t.brief = QCoreApplication::translate("XrStatusPanel", "did not work");
        break;
    case VIPLE_VR_DUAL_NOTICE_SECOND_GPU:
        t.toast = QCoreApplication::translate("Session", "the second graphics card ran into an error; restarting the game on one graphics card");
        t.panel = QCoreApplication::translate("XrStatusPanel", "the second card ran into an error");
        t.brief = QCoreApplication::translate("XrStatusPanel", "second card error");
        break;
    case VIPLE_VR_DUAL_NOTICE_NO_PICTURE:
        t.toast = QCoreApplication::translate("Session", "there was no picture with two graphics cards; restarting the game on one graphics card");
        t.panel = QCoreApplication::translate("XrStatusPanel", "no picture when using two");
        t.brief = QCoreApplication::translate("XrStatusPanel", "no picture");
        break;
    default:
        // 不認得的代碼（主機比這個 client 新，或主機自己也說不出原因）：只說是用兩張時出的問題，不可以套用別的原因的句子
        t.toast = QCoreApplication::translate("Session", "the host ran into a problem while using both graphics cards");
        t.panel = QCoreApplication::translate("XrStatusPanel", "a problem while using two");
        t.brief = QCoreApplication::translate("XrStatusPanel", "host problem");
        break;
    }
    return t;
}

QVector<RowText> rowTexts(const State& s)
{
    QVector<RowText> rows(kRowCount);

    // 影像
    RowText& video = rows[kRowVideo];
    video.label = QCoreApplication::translate("XrStatusPanel", "Video");
    if (s.codec[0] != '\0') {
        video.segments << seg(QString::fromLatin1(s.codec));
    }
    if (s.streamHz > 0) {
        const QString fps = QCoreApplication::translate("XrStatusPanel", "%1 / %2 fps", "new pictures shown per second / pictures per second the stream is set to")
                                .arg(s.shownFps >= 0 ? QString::number(s.shownFps) : QStringLiteral("-"), QString::number(s.streamHz));
        if (s.halfRate) {
            // 半速一定要寫出來，不然看起來像掉了一半的幀
            video.segments << seg((s.synth ? QCoreApplication::translate("XrStatusPanel", "%1 (half rate, frame interpolation)")
                                           : QCoreApplication::translate("XrStatusPanel", "%1 (half rate)")).arg(fps),
                                  QCoreApplication::translate("XrStatusPanel", "%1 (half)", "short for: half rate").arg(fps));
            if (s.synthPaused) {
                // 補幀只有半速才有，「補幀暫停」就看得出是半速：短的說法還放不下時，讓出編碼名稱與「半速」
                video.segments.last().minimal = fps;
                if (video.segments.size() > 1) {
                    video.segments.first().optional = true;
                }
                // §VR-SYNTH-LOADGUARD：自動關掉的東西要看得到原因；另成一段，上面那一段縮短時才不會跟著不見
                video.segments << seg(QCoreApplication::translate("XrStatusPanel", "headset busy, frame interpolation paused",
                                                                  "the headset's graphics chip is overloaded, so frame interpolation is paused for a while"),
                                      QCoreApplication::translate("XrStatusPanel", "frame interpolation paused", "short for: headset busy, frame interpolation paused"), true);
            }
        }
        else {
            video.segments << seg(fps);
        }
    }

    // 解析度
    RowText& res = rows[kRowResolution];
    res.label = QCoreApplication::translate("XrStatusPanel", "Resolution");
    if (s.eyeW > 0 && s.eyeH > 0) {
        // 注視點分塊時每眼送兩塊一樣大的影像（全視野＋注視點）
        const QString eye = (s.tiles ? QStringLiteral("2") + QChar(0x00D7) + QLatin1Char(' ') : QString()) + sizeText(s.eyeW, s.eyeH);
        res.segments << seg(QCoreApplication::translate("XrStatusPanel", "per eye %1", "stream resolution for each eye").arg(eye), eye);
    }
    if (s.renderW > 0 && s.renderH > 0) {
        const QString render = sizeText(s.renderW, s.renderH);
        if (s.renderMeasured) {
            res.segments << seg(QCoreApplication::translate("XrStatusPanel", "render %1", "resolution the game really draws at").arg(render));
        }
        else {
            res.segments << seg(QCoreApplication::translate("XrStatusPanel", "render %1 (suggested)", "resolution the host asked the game to draw at").arg(render),
                                QCoreApplication::translate("XrStatusPanel", "suggested %1", "short for: render resolution the host suggested").arg(render));
        }
    }

    // 注視點
    RowText& fovea = rows[kRowFovea];
    fovea.label = QCoreApplication::translate("XrStatusPanel", "Foveation");
    switch (s.fovea) {
    case Fovea::On:
        fovea.segments << seg(QCoreApplication::translate("XrStatusPanel", "On", "foveation"));
        break;
    case Fovea::Off:
        fovea.segments << seg(QCoreApplication::translate("XrStatusPanel", "Off", "foveation"));
        break;
    case Fovea::NotActive: {
        QString why, brief;
        switch (s.foveaReason) {
        case VIPLE_VR_FOVEA_OFF_RENDER:
            why = QCoreApplication::translate("XrStatusPanel", "the render resolution is not above the stream");
            brief = QCoreApplication::translate("XrStatusPanel", "render is not above stream");
            break;
        case VIPLE_VR_FOVEA_OFF_HOST:
            why = QCoreApplication::translate("XrStatusPanel", "the host cannot do it in this mode yet");
            brief = QCoreApplication::translate("XrStatusPanel", "not possible in this mode");
            break;
        case VIPLE_VR_FOVEA_OFF_CLIENT_OLD:
            why = QCoreApplication::translate("XrStatusPanel", "this VipleStream version is too old for it");
            brief = QCoreApplication::translate("XrStatusPanel", "update the headset app");
            break;
        default:
            why = QCoreApplication::translate("XrStatusPanel", "the host gave no reason");
            brief = QCoreApplication::translate("XrStatusPanel", "no reason given");
            break;
        }
        const QString pattern = QCoreApplication::translate("XrStatusPanel", "Not active: %1", "foveation was asked for but is not used; %1 is the reason");
        fovea.segments << seg(pattern.arg(why), pattern.arg(brief), true);
        break;
    }
    default:
        break;
    }

    // 顯示卡
    RowText& gpu = rows[kRowGpu];
    gpu.label = QCoreApplication::translate("XrStatusPanel", "Graphics cards");
    switch (s.gpu) {
    case Gpu::Two:
        gpu.segments << seg(QCoreApplication::translate("XrStatusPanel", "Two", "two graphics cards are in use"));
        if (s.splitPermille >= 0) {
            gpu.segments << seg(QCoreApplication::translate("XrStatusPanel", "split %1%", "share of the drawing that only one of the two cards does")
                                    .arg((s.splitPermille + 5) / 10));
        }
        if (s.eyesDiffer) {
            gpu.segments << seg(QCoreApplication::translate("XrStatusPanel", "right eye may be wrong"),
                                QCoreApplication::translate("XrStatusPanel", "check right eye"), true);
        }
        break;
    case Gpu::One: {
        // 選了「啟用」卻只有一張＝要求了卻沒生效
        const bool warn = s.gpuMode == DualMode::On;
        if (s.gpuReason == kReasonNone) {
            gpu.segments << seg(QCoreApplication::translate("XrStatusPanel", "One", "one graphics card is in use"), QString(), warn);
            break;
        }
        const ReasonText why = dualUnavailableReason(s.gpuReason, s.gpuMode);
        const QString pattern = QCoreApplication::translate("XrStatusPanel", "One: %1", "one graphics card is in use; %1 is the reason");
        gpu.segments << seg(pattern.arg(why.panel), pattern.arg(why.brief.isEmpty() ? why.panel : why.brief), warn);
        break;
    }
    case Gpu::Stopped: {
        const ReasonText why = dualStoppedReason(s.gpuReason);
        const QString pattern = QCoreApplication::translate("XrStatusPanel", "Now one: %1", "two graphics cards were in use, now one; %1 is the reason");
        gpu.segments << seg(pattern.arg(why.panel), pattern.arg(why.brief.isEmpty() ? why.panel : why.brief), true);
        break;
    }
    default:
        break;
    }

    // 連線
    RowText& link = rows[kRowLink];
    link.label = QCoreApplication::translate("XrStatusPanel", "Connection");
    if (s.recvMbps >= 0) {
        link.segments << (showTarget(s.recvMbps, s.targetMbps)
                              ? seg(QStringLiteral("%1 / %2 Mbps").arg(s.recvMbps).arg(s.targetMbps),
                                    QStringLiteral("%1/%2 Mbps").arg(s.recvMbps).arg(s.targetMbps))
                              : seg(QStringLiteral("%1 Mbps").arg(s.recvMbps)));
    }
    if (s.latencyMs >= 0) {
        link.segments << seg(QStringLiteral("%1 ms").arg(s.latencyMs));
    }
    switch (s.link) {
    case Link::Hotspot:
        link.segments << (s.hotspotBand > 0
                              ? seg(QCoreApplication::translate("XrStatusPanel", "%1 GHz hotspot", "the headset's own Wi-Fi hotspot")
                                        .arg(s.hotspotBand == 2 ? QStringLiteral("2.4") : QString::number(s.hotspotBand)),
                                    QCoreApplication::translate("XrStatusPanel", "hotspot"))
                              : seg(QCoreApplication::translate("XrStatusPanel", "hotspot")));
        break;
    case Link::Wifi:
        link.segments << seg(QStringLiteral("Wi-Fi"));
        break;
    case Link::Wired:
        link.segments << seg(QCoreApplication::translate("XrStatusPanel", "cable", "wired network connection"));
        break;
    case Link::TailscaleDirect:
        link.segments << seg(QStringLiteral("Tailscale"));
        break;
    case Link::TailscaleRelay:
        link.segments << seg(QCoreApplication::translate("XrStatusPanel", "Tailscale relay"),
                             QCoreApplication::translate("XrStatusPanel", "relay", "short for: Tailscale relay"));
        break;
    case Link::Vpn:
        link.segments << seg(QStringLiteral("VPN"));
        break;
    default:
        break;
    }
    if (s.link != Link::Unknown) {
        link.segments.last().optional = true;
    }
    if (s.dropped10s > 0) {
        link.segments << seg(QCoreApplication::translate("XrStatusPanel", "dropped %1", "video frames lost in the last 10 seconds").arg(s.dropped10s),
                             QString(), true);
    }
    if (s.decoderStalls > 0) {
        link.segments << seg(QCoreApplication::translate("XrStatusPanel", "decoder stalls: %1", "how many times the video decoder got stuck").arg(s.decoderStalls),
                             QCoreApplication::translate("XrStatusPanel", "stalls: %1", "short for: decoder stalls").arg(s.decoderStalls), true);
    }
    return rows;
}

RowText causeRow(const State& s)
{
    RowText r;
    if (s.cause == Cause::Normal) {
        return r;
    }
    r.label = QCoreApplication::translate("XrStatusPanel", "Problem");
    QString full, brief;
    switch (s.cause) {
    case Cause::HostNoFrames:
        full = QCoreApplication::translate("XrStatusPanel", "No frames from the host: check the game on the PC");
        brief = QCoreApplication::translate("XrStatusPanel", "No frames from the host");
        break;
    case Cause::HostSlow:
        full = QCoreApplication::translate("XrStatusPanel", "Host is busy: lower the game's graphics quality");
        brief = QCoreApplication::translate("XrStatusPanel", "Host busy: lower game quality");
        break;
    case Cause::LinkBad:
        full = QCoreApplication::translate("XrStatusPanel", "Connection is unstable: move closer to the router or use 6 GHz");
        brief = QCoreApplication::translate("XrStatusPanel", "Unstable connection: get closer or use 6 GHz");
        break;
    case Cause::HeadsetSlow:
        full = QCoreApplication::translate("XrStatusPanel", "Headset can't keep up: lower the render resolution or graphics quality");
        brief = QCoreApplication::translate("XrStatusPanel", "Headset can't keep up: lower quality");
        break;
    default:
        return RowText();
    }
    r.segments << seg(full, brief, true);
    return r;
}

int Fit::minPx() const
{
    return *std::min_element(px, px + kRowCount);
}

namespace {

constexpr int kPadX = 26;  // 左緣到標題（標記畫在這一段裡）
constexpr int kPadRight = 18;
constexpr int kPadY = 8;
constexpr int kRowH = (kImageH - 2 * kPadY) / kRowCount;
constexpr int kGap = 14;  // 標題與數值之間
constexpr int kLabelMaxW = 150;
constexpr int kLabelMaxPx = 26;
constexpr int kLabelMinPx = 18;
constexpr int kMaxPx = 34;  // 約 0.9°
constexpr int kMinPx = 16;  // 再小就改用水平壓縮
constexpr int kTextFlags = Qt::AlignLeft | Qt::AlignAbsolute | Qt::AlignVCenter | Qt::TextSingleLine;

// 寬度一律用 painter 實際排版的結果量：頭盔上中文、泰文等走備援字型，QFontMetrics 量的比畫出來窄
int textWidth(QPainter& p, const QFont& f, const QString& t, int rowH = kRowH)
{
    p.setFont(f);
    return p.boundingRect(QRect(0, 0, 8000, rowH), kTextFlags, t).width() + 1;
}

QFont panelFont(int px, bool bold)
{
    QFont f;
    f.setPixelSize(px);
    f.setWeight(bold ? QFont::DemiBold : QFont::Normal);
    return f;
}

struct Piece {
    QString text;
    bool warn = false;
};

enum class Wording { Full, Brief, BriefRequired };  // BriefRequired＝短說法，而且不寫可以省的那幾段

QVector<Piece> pieces(const QVector<Segment>& segs, Wording wording)
{
    QVector<Piece> out;
    for (const Segment& s : segs) {
        if (wording == Wording::BriefRequired && s.optional) {
            continue;
        }
        if (wording == Wording::BriefRequired && !s.minimal.isEmpty()) {
            out << Piece{s.minimal, s.warn};
            continue;
        }
        out << Piece{wording != Wording::Full && !s.brief.isEmpty() ? s.brief : s.full, s.warn};
    }
    return out;
}

// 段落之間的「·」：自己排，比兩個空白窄（一列最多五段，省下來的寬度直接換成比較大的字）
int dotWidth(int px)
{
    return px * 7 / 10;
}

int piecesWidth(QPainter& p, const QFont& f, const QVector<Piece>& ps)
{
    int w = 0;
    for (const Piece& x : ps) {
        w += textWidth(p, f, x.text);
    }
    return w + static_cast<int>(ps.size() - 1) * dotWidth(f.pixelSize());
}

// 從 fromPx 往下找第一個放得下的字級；都放不下就回 downTo
int fitPx(QPainter& p, const QVector<Piece>& ps, int maxW, int fromPx, int downTo)
{
    int px = fromPx;
    while (px > downTo && piecesWidth(p, panelFont(px, true), ps) > maxW) {
        px--;
    }
    return px;
}

}  // namespace

QImage renderPanel(const State& s, uint32_t marks, Fit* fit)
{
    QImage img(kImageW, kImageH, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    Fit out;

    QVector<RowText> rows = rowTexts(s);
    if (s.cause != Cause::Normal) {
        rows << causeRow(s);
    }
    const int rowH = (kImageH - 2 * kPadY) / rows.size();
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    QPainterPath bg;
    bg.addRoundedRect(QRectF(2, 2, kImageW - 4, kImageH - 4), 26, 26);
    p.fillPath(bg, QColor(16, 18, 22, 210));

    const QColor white = s.stale ? QColor(196, 204, 214) : QColor(255, 255, 255);
    const QColor amber(255, 184, 56);
    const QColor gray(168, 176, 188);
    if (s.stale) {
        // 資料暫時沒更新時在右上角畫琥珀色圓點（y=13..23，避開右側文字與留白檢查區），不新增翻譯文字
        p.setPen(Qt::NoPen);
        p.setBrush(amber);
        p.drawEllipse(QPointF(kImageW - 20, 18), 5.0, 5.0);
    }

    // 畫一串文字；放不下寬度時水平壓縮（最後手段，保證不被切掉）
    const auto drawPieces = [&](int x, int y, int maxW, const QFont& f, const QVector<Piece>& ps, const QColor& normal) {
        const int width = piecesWidth(p, f, ps);
        p.save();
        p.translate(x, y);
        if (width > maxW) {
            p.scale(static_cast<double>(maxW) / width, 1.0);
            out.squeezed = true;
        }
        int cx = 0;
        for (const Piece& piece : ps) {
            if (cx > 0) {
                const int dot = dotWidth(f.pixelSize());
                p.setPen(gray);
                p.setFont(f);
                p.drawText(QRect(cx, 0, dot, rowH), Qt::AlignCenter | Qt::TextSingleLine | Qt::TextDontClip, QString(QChar(0x00B7)));
                cx += dot;
            }
            const int w = textWidth(p, f, piece.text, rowH);
            p.setPen(piece.warn ? amber : normal);
            p.drawText(QRect(cx, 0, w + 40, rowH), kTextFlags | Qt::TextDontClip, piece.text);
            cx += w;
        }
        p.restore();
    };

    // 標題欄：所有標題用同一個字級，照最長的那個縮
    int labelPx = kLabelMaxPx;
    int labelW = 0;
    for (;; labelPx--) {
        labelW = 0;
        for (const RowText& r : rows) {
            labelW = std::max(labelW, textWidth(p, panelFont(labelPx, false), r.label, rowH));
        }
        if (labelW <= kLabelMaxW || labelPx <= kLabelMinPx) {
            break;
        }
    }
    labelW = std::min(labelW, kLabelMaxW);
    const int valueX = kPadX + labelW + kGap;
    const int valueW = kImageW - kPadRight - valueX;

    for (int r = 0; r < rows.size(); r++) {
        const int y = kPadY + r * rowH;
        if (r < kRowCount && (marks & (1u << r))) {
            QPainterPath bar;
            bar.addRoundedRect(QRectF(10, y + 7, 7, rowH - 14), 3.5, 3.5);
            p.fillPath(bar, amber);
        }
        drawPieces(kPadX, y, labelW, panelFont(labelPx, false), {Piece{rows[r].label, false}}, gray);

        if (rows[r].segments.isEmpty()) {
            if (r < kRowCount) {
                out.px[r] = kMaxPx;
            }
            drawPieces(valueX, y, valueW, panelFont(kMaxPx, true), {Piece{QStringLiteral("-"), false}}, gray);
            continue;
        }
        // 先縮完整的說法；縮到快看不清楚還放不下就換短的說法（重新從大字開始）；短的也放不下才繼續縮
        QVector<Piece> chosen = pieces(rows[r].segments, Wording::Full);
        int px = fitPx(p, chosen, valueW, kMaxPx, kComfortPx + 2);
        if (piecesWidth(p, panelFont(px, true), chosen) > valueW) {
            chosen = pieces(rows[r].segments, Wording::Brief);
            px = fitPx(p, chosen, valueW, kMaxPx, kComfortPx);
            if (piecesWidth(p, panelFont(px, true), chosen) > valueW) {
                chosen = pieces(rows[r].segments, Wording::BriefRequired);
                px = fitPx(p, chosen, valueW, kMaxPx, kMinPx);
            }
            if (r < kRowCount) {
                out.brief[r] = true;
            }
        }
        if (r < kRowCount) {
            out.px[r] = px;
        }
        drawPieces(valueX, y, valueW, panelFont(px, true), chosen, white);
    }
    p.end();
    if (fit != nullptr) {
        *fit = out;
    }
    return img;
}

QImage composeOnEye(const QImage& eye, const QImage& panel, const float eyeFov[4], const float eyePos[3], const float eyeQuat[4])
{
    QImage out = eye.convertToFormat(QImage::Format_RGB32);
    float c[4][2];
    if (out.isNull() || panel.isNull() || !projectPanel(eyeFov, eyePos, eyeQuat, out.width(), out.height(), c)) {
        return out;
    }
    QPolygonF from, to;
    from << QPointF(0, 0) << QPointF(panel.width(), 0) << QPointF(panel.width(), panel.height()) << QPointF(0, panel.height());
    for (const auto& corner : c) {
        to << QPointF(static_cast<double>(corner[0]), static_cast<double>(corner[1]));
    }
    QTransform t;
    if (!QTransform::quadToQuad(from, to, t)) {
        return out;
    }
    QPainter p(&out);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.setTransform(t);
    p.drawImage(0, 0, panel);
    p.end();
    return out;
}

// ── xr-status-preview ──
namespace {

struct Sample {
    State s;
    uint32_t marks = 0;
};

// 這個語系沒有譯文的句子回原文：不然會落到程式啟動時裝的介面語系，圖裡混進別的語言、看不出漏譯
class PreviewTranslator : public QTranslator
{
public:
    bool isEmpty() const override { return false; }
    QString translate(const char* context, const char* source, const char* comment, int n) const override
    {
        const QString t = QTranslator::translate(context, source, comment, n);
        return t.isEmpty() ? QString::fromUtf8(source) : t;
    }
    bool has(const char* context, const char* source) const { return !QTranslator::translate(context, source).isEmpty(); }
};

// 畫得到每一種說法的樣本：一般、半速、沒資料（舊主機）、每一個注視點結果、每一個顯示卡原因
QVector<Sample> previewSamples()
{
    State base;
    std::snprintf(base.codec, sizeof(base.codec), "AV1");
    base.streamHz = 144;
    base.shownFps = 142;
    base.eyeW = base.eyeH = 2160;
    base.renderW = base.renderH = 3240;
    base.renderMeasured = true;
    base.fovea = Fovea::On;
    base.gpu = Gpu::Two;
    base.splitPermille = 874;
    base.recvMbps = 92;
    base.targetMbps = 94;
    base.latencyMs = 48;
    base.link = Link::Hotspot;
    base.hotspotBand = 6;

    QVector<Sample> v;
    const auto add = [&v](const State& s, uint32_t marks = 0) { v << Sample{s, marks}; };
    add(base);
    {
        State s = base;  // 半速補幀、只有建議值、右眼可能不對、目標碼率高很多、掉幀、解碼器卡住
        std::snprintf(s.codec, sizeof(s.codec), "HEVC");
        s.streamHz = s.shownFps = 72;
        s.halfRate = s.synth = true;
        s.renderMeasured = false;
        s.tiles = true;
        s.eyesDiffer = true;
        s.targetMbps = 150;
        s.dropped10s = 13;
        s.decoderStalls = 2;
        add(s, (1u << kRowVideo) | (1u << kRowGpu));
    }
    {
        State s;  // 舊主機、剛開始：幾乎什麼都不知道
        std::snprintf(s.codec, sizeof(s.codec), "HEVC");
        s.streamHz = 90;
        s.eyeW = 1728;
        s.eyeH = 1824;
        s.gpu = Gpu::One;
        add(s);
    }
    {
        State s = base;  // 半速、補幀因負載暫停（一卡一眼）
        s.streamHz = s.shownFps = 72;
        s.halfRate = s.synthPaused = true;
        add(s, 1u << kRowVideo);
    }
    static const uint8_t kFoveas[] = {VIPLE_VR_FOVEA_OFF_RENDER, VIPLE_VR_FOVEA_OFF_HOST, VIPLE_VR_FOVEA_OFF_CLIENT_OLD, 0};
    static const Link kLinks[] = {Link::Wifi, Link::Wired, Link::TailscaleDirect, Link::TailscaleRelay, Link::Vpn, Link::Hotspot};
    int at = 0;
    const auto vary = [&at](State s) {  // 注視點與連線種類順便輪流，不必再多畫幾張
        s.fovea = Fovea::NotActive;
        s.foveaReason = kFoveas[at % 4];
        s.link = kLinks[at % 6];
        s.dropped10s = at % 3;
        s.halfRate = (at % 2) != 0;
        at++;
        return s;
    };
    for (int reason = 0; reason <= VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF; reason++) {
        State s = vary(base);
        s.gpu = Gpu::One;
        s.gpuReason = reason;
        s.gpuMode = reason == VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF                  ? DualMode::Off
                    : reason == VIPLE_VR_DUAL_UNAVAIL_PAIR || reason == 0 ? DualMode::Auto
                                                                          : DualMode::On;
        add(s, reason == 0 ? 1u << kRowLink : 0u);
    }
    for (const int reason : {0, 1, 2, 3, 4, 5, 6, VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU, VIPLE_VR_DUAL_NOTICE_SECOND_GPU, VIPLE_VR_DUAL_NOTICE_NO_PICTURE}) {
        State s = vary(base);
        s.gpu = Gpu::Stopped;
        s.gpuReason = reason;
        add(s, 1u << kRowGpu);
    }
    {
        State s = vary(base);
        s.gpu = Gpu::One;
        s.gpuMode = DualMode::On;
        s.gpuReason = 0;
        s.fovea = Fovea::Off;
        add(s);
    }
    return v;
}

}  // namespace

int runPreview(const QString& outDir, const QString& langDir)
{
    QDir dir(outDir);
    if (!dir.mkpath(QStringLiteral("."))) {
        std::fprintf(stderr, "Error: cannot create %s\n", qPrintable(outDir));
        return -1;
    }
    QStringList names{QString()};  // 空的＝英文原文
    names += QDir(langDir).entryList({QStringLiteral("qml_*.qm")}, QDir::Files, QDir::Name);
    const QVector<Sample> all = previewSamples();
    static const char* const kRowName[kRowCount] = {"video", "resolution", "foveation", "gpu", "connection"};
    int bad = 0;
    for (const QString& qm : std::as_const(names)) {
        PreviewTranslator tr;
        if (!qm.isEmpty() && !tr.load(QDir(langDir).filePath(qm))) {
            std::fprintf(stderr, "Error: cannot load %s\n", qPrintable(qm));
            return -1;
        }
        QCoreApplication::installTranslator(&tr);
        const QString lang = qm.isEmpty() ? QStringLiteral("source") : qm.mid(4, qm.size() - 7);
        const bool translated = qm.isEmpty() || tr.has("XrStatusPanel", "Graphics cards");
        // 三欄的總表（每張縮成八成，整張不超過 2000 px）。底色由亮到暗，看得出半透明底在亮處也讀得到字
        constexpr int kCols = 3;
        constexpr double kScale = 0.8;
        constexpr int kCellW = static_cast<int>(kImageW * kScale) + 16;
        constexpr int kCellH = static_cast<int>(kImageH * kScale) + 10;
        const int lines = (static_cast<int>(all.size()) + kCols - 1) / kCols;
        QImage sheet(kCols * kCellW + 16, lines * kCellH + 10, QImage::Format_RGB32);
        QPainter p(&sheet);
        QLinearGradient g(0, 0, 0, sheet.height());
        g.setColorAt(0.0, QColor(196, 210, 226));
        g.setColorAt(1.0, QColor(24, 34, 46));
        p.fillRect(sheet.rect(), g);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        int worstPx = kMaxPx;
        QStringList problems;
        for (int i = 0; i < all.size(); i++) {
            Fit fit;
            const QImage img = renderPanel(all[i].s, all[i].marks, &fit);
            p.drawImage(QRectF(16 + (i % kCols) * kCellW, 10 + (i / kCols) * kCellH, kImageW * kScale, kImageH * kScale), img);
            worstPx = std::min(worstPx, fit.minPx());
            if (!fit.ok()) {
                int r = 0;
                for (int k = 1; k < kRowCount; k++) {
                    r = fit.px[k] < fit.px[r] ? k : r;
                }
                problems << QStringLiteral("#%1 %2 %3px%4")
                                .arg(i).arg(QLatin1String(kRowName[r])).arg(fit.px[r])
                                .arg(fit.squeezed ? QStringLiteral(" SQUEEZED") : QString());
            }
        }
        p.end();
        QCoreApplication::removeTranslator(&tr);
        const QString path = dir.filePath(QStringLiteral("status_%1.png").arg(lang));
        if (!sheet.save(path, "PNG")) {
            std::fprintf(stderr, "Error: failed to save %s\n", qPrintable(path));
            return -1;
        }
        bad += problems.isEmpty() ? 0 : 1;
        std::printf("%-7s smallest=%dpx %s%s%s\n", qPrintable(lang), worstPx, problems.isEmpty() ? "fits" : "DOES NOT FIT: ",
                    qPrintable(problems.join(QStringLiteral(", "))), translated ? "" : " (panel texts not translated yet)");
    }
    std::printf("%d language(s) x %d states, %d with problems\n", static_cast<int>(names.size()), static_cast<int>(all.size()), bad);
    std::fflush(stdout);
    return bad;
}

}  // namespace xrstatus
