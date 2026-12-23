// §REVIEW-1224 S3-1：網路來的圖片只接受 PNG 與 JPEG（app/backend/untrustedimage.h）。用法：untrusted_image_test.cmd [輸出目錄]
#include "backend/untrustedimage.h"

#include <QColor>
#include <QGuiApplication>

#include <cstdio>

static int g_Fails = 0;
static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_Fails += ok ? 0 : 1;
}

static QByteArray encode(int w, int h, const char* format)
{
    QImage img(w, h, QImage::Format_RGB32);
    img.fill(QColor(200, 40, 90));
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    if (!img.save(&buffer, format)) {
        return QByteArray();
    }
    return out;
}

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    const QByteArray png = encode(300, 450, "PNG");
    const QByteArray jpg = encode(320, 180, "JPG");
    const QByteArray bmp = encode(64, 64, "BMP");
    const QByteArray svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\"><rect width=\"16\" height=\"16\"/></svg>";

    check(UntrustedImage::decode(png).size() == QSize(300, 450), "PNG decodes");
    check(UntrustedImage::decode(jpg).size() == QSize(320, 180), "JPEG decodes");

    // 對照組：Qt 自己會依內容解這些格式（SVG 要有外掛，沒裝時跳過對照）
    check(!QImage::fromData(bmp).isNull(), "Qt itself decodes the BMP sample (control)");
    const bool svgPlugin = QImageReader::supportedImageFormats().contains("svg");
    std::printf("     svg plugin present: %s\n", svgPlugin ? "yes" : "no");
    if (svgPlugin) {
        check(!QImage::fromData(svg).isNull(), "Qt itself decodes the SVG sample (control)");
    }

    check(UntrustedImage::decode(bmp).isNull(), "BMP is rejected");
    check(UntrustedImage::decode(svg).isNull(), "SVG is rejected");
    check(UntrustedImage::decode(QByteArray("\x89PNG\r\n\x1a\n", 8) + svg).isNull(), "a PNG signature followed by SVG is rejected");
    check(UntrustedImage::decode(QByteArray("\xff\xd8\xff", 3) + svg).isNull(), "a JPEG signature followed by SVG is rejected");
    check(UntrustedImage::decode(png.left(200)).isNull(), "a truncated PNG gives no image or fails cleanly");
    check(UntrustedImage::decode(QByteArray()).isNull(), "empty data is rejected");
    check(UntrustedImage::decode("<?xml version=\"1.0\"?><root status_code=\"404\"/>").isNull(), "an XML error reply is rejected");
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    check(UntrustedImage::decode(encode(5000, 5000, "PNG")).isNull(), "an image over the 64 MB allocation limit is rejected");
#endif

    std::printf("%s\n", g_Fails == 0 ? "untrusted_image: PASS" : "untrusted_image: FAIL");
    return g_Fails == 0 ? 0 : 1;
}
