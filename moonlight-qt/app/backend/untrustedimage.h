#pragma once

// §REVIEW-1224 S3-1：解碼從網路收到的圖片（主機的封面與影片縮圖、YouTube 縮圖）只接受 PNG 與 JPEG。
// Qt 沒拿到格式時會依內容挑任何一個有裝的外掛；正常的來源只會給這兩種，所以看檔頭決定、關掉自動偵測，其他一律回空影像。
// 單元測試在 moonlight-qt/tests/untrusted_image/。

#include <QBuffer>
#include <QByteArray>
#include <QImage>
#include <QImageReader>

namespace UntrustedImage {

// 檔頭對應的 Qt 格式名稱；不是 PNG 或 JPEG 回空字串
inline QByteArray formatOf(const QByteArray& data)
{
    if (data.startsWith(QByteArrayLiteral("\x89PNG\r\n\x1a\n"))) {
        return QByteArrayLiteral("png");
    }
    if (data.startsWith(QByteArrayLiteral("\xff\xd8\xff"))) {
        return QByteArrayLiteral("jpg");
    }
    return QByteArray();
}

inline QImage decode(const QByteArray& data)
{
    const QByteArray format = formatOf(data);
    if (format.isEmpty()) {
        return QImage();
    }
    QBuffer buffer;
    buffer.setData(data);
    if (!buffer.open(QIODevice::ReadOnly)) {
        return QImage();
    }
    QImageReader reader(&buffer, format);
    reader.setAutoDetectImageFormat(false);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // §REVIEW-1127 qt_ui #16：解碼的配置上限從 Qt 預設的 256 MB 降到 64 MB
    reader.setAllocationLimit(64);
#endif
    return reader.read();
}

}  // namespace UntrustedImage
