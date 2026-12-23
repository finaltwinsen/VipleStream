// VipleStream 2.0 §VR-HUD（2026-12-17）：頭盔「串流狀態」面板的文字與貼圖（純邏輯在 xrstatuslogic.h）。
// 不依賴 OpenXR，列在 app.pro 的無條件清單：每個平台都編得到、lupdate 掃得到、`xr-status-preview` 在開發機就能畫。
#pragma once

#include "xrstatuslogic.h"

#include <QImage>
#include <QString>
#include <QVector>

namespace xrstatus {

// 一列裡的一小段。full 放不下時改用 brief（空的＝和 full 相同）；warn＝琥珀色字；
// optional＝連短說法都放不下時可以整段不寫（連線種類：同時有掉幀與解碼器卡住時讓位給它們）
struct Segment {
    QString full;
    QString brief;
    bool warn = false;
    bool optional = false;
    QString minimal;  // 短的說法也放不下時改用的字（空的＝不變）
};
struct RowText {
    QString label;
    QVector<Segment> segments;  // 空的＝這一列目前什麼都不知道（畫一條短橫線）
};

// 狀態 → 五列文字（目前的介面語系）
QVector<RowText> rowTexts(const State& s);
// §VR-HUD T56：不順原因的說明列；Cause::Normal 時回空的 RowText（不佔位置）
RowText causeRow(const State& s);

// 顯示卡的原因，toast 與面板共用：toast 是完整的一句、panel 給面板、brief 是面板放不下時的短說法
struct ReasonText {
    QString toast;
    QString panel;
    QString brief;
};
ReasonText dualUnavailableReason(int reason, DualMode mode);  // VIPLE_VR_DUAL_UNAVAIL_*（NOTICE 7、STATS.gpuReason）
ReasonText dualStoppedReason(int reason);                     // NOTICE 6 的 reason（DegradeReason 或 VIPLE_VR_DUAL_NOTICE_*）

// 畫出來的結果：每一列用了幾 px 的字、有沒有換成短說法、有沒有壓扁。squeezed 代表最小的字也放不下、水平壓縮過
//（不會被切掉，但那一句該改短）
constexpr int kComfortPx = 22;   // 縮到比這個小之前，先換成短的說法（1 px 約 0.025°）
constexpr int kReadablePx = 20;  // 比這個小就太難讀：譯文要改短
struct Fit {
    int px[kRowCount] = {};
    bool brief[kRowCount] = {};
    bool squeezed = false;
    int minPx() const;
    bool ok() const { return !squeezed && minPx() >= kReadablePx; }
};

// 畫成 kImageW×kImageH 的貼圖（ARGB32_Premultiplied）。marks＝哪幾列左側要標記「剛剛改變了」（bit＝Row）
QImage renderPanel(const State& s, uint32_t marks, Fit* fit = nullptr);

// 把面板照頭鎖的位置疊到一隻眼的影像上（.shot 的合成圖）。eyeFov／eyePos／eyeQuat 見 projectPanel()
QImage composeOnEye(const QImage& eye, const QImage& panel, const float eyeFov[4], const float eyePos[3], const float eyeQuat[4]);

// 開發用（xr-status-preview <目錄>）：不開視窗，把各種狀態 × 每一個語系畫成 PNG（一個語系一張總表），
// 印出每個語系最小的字級與放不下的列。langDir＝.qm 在哪裡（程式內是 ":/languages"）。
// 回傳有放不下的語系數；-1＝讀檔或存檔失敗
int runPreview(const QString& outDir, const QString& langDir);

}  // namespace xrstatus
