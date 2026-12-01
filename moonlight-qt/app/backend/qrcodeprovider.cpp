#include "qrcodeprovider.h"

#include "qrcodegen.h"

#include <QUrl>

QrCodeProvider::QrCodeProvider()
    : QQuickImageProvider(QQuickImageProvider::Image)
{
}

QImage QrCodeProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize)
{
    const QString text = QUrl::fromPercentEncoding(id.toUtf8());
    QImage img = QrCodeGen::toImage(text, 6, 4);
    if (img.isNull()) {
        img = QImage(128, 128, QImage::Format_RGB32);
        img.fill(0xFFFFFFFFu);
    }
    if (requestedSize.isValid() && requestedSize.width() > 0 && requestedSize.height() > 0) {
        const int target = qMin(requestedSize.width(), requestedSize.height());
        if (target > img.width()) {
            img = img.scaled(target, target, Qt::KeepAspectRatio, Qt::FastTransformation);
        }
    }
    if (size != nullptr) {
        *size = img.size();
    }
    return img;
}
