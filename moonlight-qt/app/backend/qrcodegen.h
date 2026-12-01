#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>

#include <cstdint>
#include <vector>

// 離線 QR code 產生器（ISO/IEC 18004 Byte mode，ECC Level L，版本 1～20）。
// 用於頭盔 VR 介面與無瀏覽器環境顯示 GitHub issue 網址，不依賴外部網路 API。
class QrCodeGen
{
public:
    struct Matrix {
        int size = 0;
        std::vector<uint8_t> modules;  // 1 = 黑, 0 = 白（size * size）

        bool get(int x, int y) const
        {
            if (x < 0 || y < 0 || x >= size || y >= size) {
                return false;
            }
            return modules[static_cast<size_t>(y * size + x)] != 0;
        }
    };

    static Matrix encodeText(const QString& text);
    static Matrix encodeBytes(const QByteArray& data);
    static QImage toImage(const QString& text, int scale = 6, int quietZone = 4);
};
