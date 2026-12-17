#pragma once

#include <QList>
#include <QSslCertificate>
#include <QUrl>

#include <functional>

// §HOST-ASLEEP（2026-12-17）：影片播到一半主機睡著時，播放器自己送喚醒封包。
// 播放器可能在 VR 介面的行程裡（XrShell）、也可能是 `viplestream play` 子行程，後者沒有 ComputerManager；前者的
// ComputerManager 在播放中不輪詢，狀態停在「上線」，NvComputer::wake() 看到上線就不送。所以兩種都從存檔的主機清單
// 讀一份自己的（狀態是「未知」），不經過 ComputerManager。
namespace HostWake
{
// 網址屬於哪一台存檔的主機（位址比對）；找到而且知道它的 MAC 就回傳「送喚醒封包」的函式，否則回空的。
// 那個函式任何執行緒都能呼叫、不會卡住（實際送在 thread pool）；60 秒內重複呼叫只送一次（播放與畫面分析各有一條連線）。
// 回傳 true＝已經送了，值得多等一下
std::function<bool()> senderFor(const QUrl& url);

// §VR-PLAYER-PIN：同一份存檔清單裡，位址最符合這個網址的主機在配對時存下來的憑證。兩台共用同一個位址時分不出來，會回兩張
QList<QSslCertificate> certificatesFor(const QUrl& url);
}
