#pragma once

#include "pointeractivitygate.h"

#include <QObject>
#include <QString>

#include <cstdint>

// §HOST-ASLEEP（2026-12-17）：主機會閒置睡眠。使用者在頭盔上翻某台主機的遊戲清單或影片時，主機那邊看不到任何輸入，
// 翻到一半就睡著了。這裡記「目前打開的是哪一台主機」與「最近一次真正的輸入是什麼時候」，輪詢那台主機的 /serverinfo
// 時帶 vipleactive=1（computermanager.cpp），主機收到就把閒置睡眠往後延。
//
// 只算真正的輸入：頭盔放在桌上時雷射仍會一直抖，每抖一下都是一個滑鼠移動事件，全算的話主機永遠睡不了。

class UiActivity : public QObject
{
public:
    static constexpr int64_t kActiveForMs = 60000;

    // GUI 執行緒：目前打開的是這台主機的頁面（遊戲清單或影片頁）；空字串＝沒有
    static void setOpenHost(const QString& uuid);
    // 任何執行緒：有真正的輸入。按鍵、點擊、移動由這裡自己的事件過濾器收；不經過 Qt 事件的捲動由發出的地方呼叫
    static void noteInput();
    // 任何執行緒：這台主機的頁面開著，而且最近 kActiveForMs 內有輸入
    static bool activeFor(const QString& uuid);

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;

private:
    explicit UiActivity(QObject* parent) : QObject(parent) {}

    PointerActivityGate m_Gate;
};
