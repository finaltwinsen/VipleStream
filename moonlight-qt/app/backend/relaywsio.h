#pragma once

// §REVIEW-1213 H22／M6：relaywsframe.h 的 FrameDecoder 接上 QAbstractSocket（沒有事件迴圈的執行緒用阻塞式等待）。
// 每條 WS 連線配一個 FrameDecoder，整條連線都用同一個：逾時時已讀的半個訊框留在 decoder 裡，下一次接著湊。

#include "relaywsframe.h"

#include <QAbstractSocket>
#include <QByteArray>
#include <QElapsedTimer>
#include <QRandomGenerator>

namespace RelayWs {

enum class ReadResult {
    Frame,    // *out 是一個完整訊框的內容（text／binary）
    Timeout,  // 這段時間內沒有湊滿一個訊框（不是錯誤，半個訊框留在 decoder 裡）
    Closed,   // 對端關閉（close 訊框、socket 斷了）或協定錯誤（之後的位元組已經無法對齊）
};

inline ReadResult readFrame(QAbstractSocket* sock, FrameDecoder& dec, int timeoutMs, QByteArray* out)
{
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        Frame f;
        const Status st = dec.next(&f);
        if (st == Status::Error) {
            return ReadResult::Closed;
        }
        if (st == Status::Frame) {
            if (f.opcode == 0x8) {
                return ReadResult::Closed;
            }
            // §REVIEW-1215 R092：不修——不拼 FIN=0 的分片、收到 WS ping 也不回 pong。自家 relay 固定送單一 FIN=1 訊框、
            // 心跳走 JSON；補上等於改訊息交換的行為，要有會分片的 relay 或 proxy 才驗得了，手邊沒有
            if (f.opcode == 0x9 || f.opcode == 0xA) {
                continue;  // WS 層的 ping／pong：relay 的心跳是 JSON 的 "ping"，這兩種直接略過
            }
            *out = QByteArray(f.payload.data(), static_cast<int>(f.payload.size()));
            return ReadResult::Frame;
        }
        if (sock->bytesAvailable() > 0) {
            const QByteArray chunk = sock->read(sock->bytesAvailable());
            dec.feed(chunk.constData(), static_cast<size_t>(chunk.size()));
            continue;
        }
        const qint64 remain = timeoutMs - timer.elapsed();
        if (remain <= 0) {
            return ReadResult::Timeout;
        }
        if (!sock->waitForReadyRead(static_cast<int>(remain))) {
            if (sock->state() != QAbstractSocket::ConnectedState) {
                return ReadResult::Closed;
            }
            if (timer.elapsed() >= timeoutMs) {
                return ReadResult::Timeout;
            }
        }
    }
}

// client→server 的訊框（亂數遮罩）
inline QByteArray clientFrame(const QByteArray& payload)
{
    const quint32 maskVal = QRandomGenerator::global()->generate();
    uint8_t mask[4];
    mask[0] = static_cast<uint8_t>(maskVal);
    mask[1] = static_cast<uint8_t>(maskVal >> 8);
    mask[2] = static_cast<uint8_t>(maskVal >> 16);
    mask[3] = static_cast<uint8_t>(maskVal >> 24);
    const std::string frame = encodeClientFrame(std::string(payload.constData(), static_cast<size_t>(payload.size())), mask);
    return QByteArray(frame.data(), static_cast<int>(frame.size()));
}

}  // namespace RelayWs
