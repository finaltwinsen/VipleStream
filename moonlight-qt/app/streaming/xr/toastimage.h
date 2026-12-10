// VipleStream 2.0 — 頭盔提示框（toast）圖片算繪，不依賴 OpenXR，供 XrContext 與離線預覽共用。
#pragma once

#include <QImage>
#include <QString>

struct ToastFit {
    int fontPx = 52;
    int lines = 0;
    bool fits = true;
};

QImage renderToastImage(const QString &text, int w, int h, QImage::Format fmt, ToastFit *fit = nullptr);
