// VipleStream 2.0 §VR-GAME-STUCK-NOTIFY — host 隨 STATE IDLE 送來的「這一場為什麼結束」說明（純邏輯＋翻譯字串）。
//
// host 收場時用 IDLE 的 code 告訴頭盔原因：§VR-GAME-CRASH（23）＝遊戲在 host 上自己當掉；§VR-GAME-STUCK-NOTIFY（28）＝遊戲離開 VR
// 後行程卡住 10～60 秒，host 把它關掉並收場（2026-12-06 Arizona 配戴：頭盔只看到串流結束、沒有說明）。兩個都不是 ERROR：
// 串流照常正常結束，client 只多留一句話。不認得的 code 一律不處理（舊 server 不會送 28；舊 client 收到 28 只記 log）。
//
// header-only、只依賴 QtCore，沒有 OpenXR 的建置也編得到；字串用 Session 的翻譯 context（和原本 session.cpp 的當掉訊息同一個，
// 既有翻譯照用）。檔案列在 app.pro 無條件的 HEADERS，lupdate 才掃得到。

#pragma once

#include <QCoreApplication>
#include <QString>

namespace xrendnotice {

// 對應 VipleVr.h 的 VIPLE_VR_STATE_CODE_*（Qt 這邊不直接 include，讓這個標頭不綁 common-c）。
// 28 還沒進 VipleVr.h；補上 VIPLE_VR_STATE_CODE_GAME_STUCK 之後，引用這個標頭的 .cpp 可以 static_assert 兩邊一致。
constexpr unsigned kCodeGameCrashed = 23;
constexpr unsigned kCodeGameStuck = 28;

// 這個 code 隨 IDLE 送來時是不是「結束原因」
inline bool isEndReason(unsigned code)
{
    return code == kCodeGameCrashed || code == kCodeGameStuck;
}

// log 標記（英文、不翻譯）
inline const char* logLine(unsigned code)
{
    switch (code) {
    case kCodeGameCrashed:
        return "[VIPLE-VR-GAME-CRASH] the game crashed on the host - the stream is ending";
    case kCodeGameStuck:
        return "[VIPLE-VR-GAME-STUCK] the game did not close after leaving VR - the host closed it and the stream is ending";
    default:
        return "";
    }
}

// 給使用者看的說明；%1 是 host 名稱。不是結束原因的 code 回空字串
inline QString text(unsigned code, const QString& hostName)
{
    switch (code) {
    case kCodeGameCrashed:
        return QCoreApplication::translate("Session", "The game crashed on %1, so the stream ended. "
                                                      "This came from the game itself, not from the connection.").arg(hostName);
    case kCodeGameStuck:
        return QCoreApplication::translate("Session", "The game on %1 did not close properly, so it was closed for you "
                                                      "and the stream ended.").arg(hostName);
    default:
        return QString();
    }
}

}  // namespace xrendnotice
