import QtQuick 2.0
import QtQuick.Controls 2.2

import VrLauncher 1.0

Menu {
    property var initiator
    // §UI-MENU-1201：log 用的標籤（例如 "host:<名稱>"），開啟方式由呼叫端在開之前設定
    property string logTag: ""
    property string openedVia: ""

    // §UI-MENU-1201：右鍵選單改成 modal（但不變暗）。原本非 modal：點選單外面時，那一下按壓除了關掉選單，
    // 還會穿透到底下的主機／遊戲卡片（左鍵關選單＝同時打開另一台主機或啟動遊戲）。modal 時點外面只關選單；
    // Esc 照舊關閉
    modal: true
    dim: false
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    onOpened: {
        console.warn("[VIPLE-UI-MENU] open " + logTag + " via=" + openedVia)
        // If the initiating object currently has keyboard focus,
        // give focus to the first visible and enabled menu item
        if (initiator.focus) {
            for (var i = 0; i < count; i++) {
                var item = itemAt(i)
                if (item.visible && item.enabled) {
                    item.forceActiveFocus(Qt.TabFocusReason)
                    break
                }
            }
        }
    }

    onClosed: {
        console.warn("[VIPLE-UI-MENU] closed " + logTag)
    }

    // 有理由的關閉（視窗失焦、清單重排、換頁）都走這裡，log 才看得出是誰關的
    function closeFor(reason) {
        if (visible) {
            console.warn("[VIPLE-UI-MENU] close " + logTag + " reason=" + reason)
            close()
        }
    }

    // §UI-MENU-1201：視窗失去焦點（切到別的程式、開始串流）時關閉。Qt 的 popup 不會自己關，
    // 回來時選單還掛在原位、而且是開在失焦前的那一格上。頭盔 VR 介面是離屏視窗，焦點狀態不可靠，不套用
    Connections {
        target: Qt.application
        function onStateChanged() {
            if (Qt.application.state !== Qt.ApplicationActive && !VrLauncher.shellActive) {
                closeFor("window-inactive")
            }
        }
    }
}
