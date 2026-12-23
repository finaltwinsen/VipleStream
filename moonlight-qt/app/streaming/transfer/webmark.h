#pragma once

// §REVIEW-1224 S3-5：主機送來的檔案標記成「來自網路」，和瀏覽器下載的檔一樣。Windows 靠這個標記決定執行前要不要警告、
// Office 要不要先用受保護的檢視開。單元測試在 moonlight-qt/tests/xfer_download/。

#include <QByteArray>
#include <QFile>
#include <QString>

namespace WebMark {

// 檔案要先關閉。回 false＝沒有標記：不是 Windows，或下載資料夾所在的磁碟存不了（FAT、exFAT、部分網路磁碟），檔案本身不受影響
inline bool apply(const QString& path)
{
#ifdef Q_OS_WIN
    static const QByteArray kZone("[ZoneTransfer]\r\nZoneId=3\r\n");
    QFile mark(path + QStringLiteral(":Zone.Identifier"));
    return mark.open(QIODevice::WriteOnly) && mark.write(kZone) == kZone.size() && mark.flush();
#else
    Q_UNUSED(path);
    return false;
#endif
}

}  // namespace WebMark
