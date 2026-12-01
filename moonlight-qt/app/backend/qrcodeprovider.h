#pragma once

#include <QQuickImageProvider>

// 供 QML 用 image://qrcode/<percent-encoded-url> 取得離線產生的 QR code 圖片。
class QrCodeProvider : public QQuickImageProvider
{
public:
    QrCodeProvider();

    QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;
};
