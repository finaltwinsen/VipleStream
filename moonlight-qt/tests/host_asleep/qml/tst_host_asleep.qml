import QtQuick 2.9
import QtQuick.Controls 2.5
import QtTest 1.2

import ComputerManager 1.0
import VrLauncher 1.0

// 真的 PcView.qml、AppView.qml、VideoView.qml
import "../../../app/gui"

// §HOST-ASLEEP：主機在遊戲清單、影片頁、按下遊戲那一刻離線（閒置睡著）時，介面怎麼走。C++ 那一側是替身（imports/）。
// 執行：
//   set QT_QUICK_CONTROLS_STYLE=Material
//   qmltestrunner -platform offscreen -input moonlight-qt\tests\host_asleep\qml\tst_host_asleep.qml ^
//                 -import moonlight-qt\tests\host_asleep\qml\imports -o -,txt
Item {
    id: window
    width: 1280
    height: 800
    property Theme theme: Theme {}

    Item {
        id: toolBar
    }

    StackView {
        id: stackView
        anchors.fill: parent
        focus: true
        property bool steamSwitchInProgress: false
    }

    Component {
        id: pcViewComponent
        PcView {}
    }

    Component {
        id: videoViewComponent
        VideoView {}
    }

    TestCase {
        name: "HostAsleep"
        when: windowShown

        property var pcView: null

        function init() {
            ComputerManager.reset()
            VrLauncher.launched = []
            VrLauncher.running = false
            pcView = pcViewComponent.createObject(stackView)
            stackView.push(pcView, {}, StackView.Immediate)
            settle(1)
        }

        function cleanup() {
            for (var i = 0; i < 3 && findButton(/./); i++) {
                keyClick(Qt.Key_Escape)
                wait(300)
            }
            // 先照平常的方式返回：clear(Immediate) 不發 deactivating，上一項測試的頁面會繼續收主機狀態、亂 pop
            stackView.pop(null)
            settle(1)
            stackView.clear(StackView.Immediate)
            wait(50)
        }

        function settle(depth) {
            tryCompare(stackView, "depth", depth, 3000)
            tryCompare(stackView, "busy", false, 3000)
            wait(50)
        }

        function findVisual(item, accept) {
            if (!item) {
                return null
            }
            if (accept(item)) {
                return item
            }
            for (var i = 0; i < item.children.length; i++) {
                var found = findVisual(item.children[i], accept)
                if (found) {
                    return found
                }
            }
            return null
        }

        function findButton(pattern) {
            return findVisual(window.Overlay.overlay, function(item) {
                return item.visible && item.text !== undefined && item.clicked !== undefined
                        && item.flat !== undefined && pattern.test(item.text)
            })
        }

        function findText(pattern) {
            return findVisual(window.Overlay.overlay, function(item) {
                return item.visible && item.text !== undefined && item.textFormat !== undefined && pattern.test(item.text)
            })
        }

        function waitButton(pattern) {
            var b = null
            tryVerify(function() { b = findButton(pattern); return b !== null }, 3000, "no button " + pattern)
            wait(400)   // 對話框的進場動畫
            return b
        }

        function openAppList() {
            pcView.activateHost("uuid-1", "test")
            settle(2)
            wait(Qt.styleHints.mouseDoubleClickInterval)
            return stackView.currentItem
        }

        function test_1_offline_on_the_app_list_explains_and_does_not_wake_by_itself() {
            openAppList()
            compare(ComputerManager.openHost, "uuid-1")
            ComputerManager.setState(false, true)
            settle(1)
            compare(stackView.currentItem, pcView)
            compare(ComputerManager.openHost, "")
            waitButton(/^Wake PC$/)
            verify(findText(/Host is offline\. It may have gone to sleep\./))
            verify(findButton(/^Close$/))
            wait(500)
            compare(ComputerManager.wakeCalls, 0)
        }

        function test_2_wake_returns_to_the_app_list_without_launching_anything() {
            ComputerManager.directLaunchDesktop = true
            openAppList()
            ComputerManager.setState(false, true)
            mouseClick(waitButton(/^Wake PC$/))
            tryVerify(function() { return findText(/Waking Host/) !== null }, 3000)
            compare(ComputerManager.wakeCalls, 1)
            wait(700)
            compare(ComputerManager.wakeCalls, 1)
            ComputerManager.setState(true, true)
            settle(2)
            compare(stackView.currentItem.objectName, "Host")
            compare(stackView.currentItem.showGames, true)   // 不會自動開直接啟動的 app
            compare(VrLauncher.launched.length, 0)
        }

        function test_3_keyboard_and_gamepad_can_use_the_dialog() {
            openAppList()
            ComputerManager.setState(false, true)
            var wake = waitButton(/^Wake PC$/)
            verify(wake.activeFocus)
            keyClick(Qt.Key_Down)
            verify(findButton(/^Close$/).activeFocus)
            keyClick(Qt.Key_Up)
            verify(wake.activeFocus)
            keyClick(Qt.Key_Return)
            tryCompare(ComputerManager, "wakeCalls", 1, 2000)
            tryVerify(function() { return findText(/Waking Host/) !== null }, 3000)
        }

        function test_4_escape_closes_without_waking() {
            openAppList()
            ComputerManager.setState(false, true)
            waitButton(/^Wake PC$/)
            keyClick(Qt.Key_Escape)
            tryVerify(function() { return findButton(/./) === null }, 2000)
            compare(ComputerManager.wakeCalls, 0)
            compare(stackView.depth, 1)
        }

        function test_5_no_mac_address_offers_close_only() {
            ComputerManager.wakeable = false
            openAppList()
            ComputerManager.setState(false, true)
            var close = waitButton(/^Close$/)
            verify(findButton(/^Wake PC$/) === null)
            verify(close.activeFocus)
            verify(findText(/Make sure it is turned on/))
        }

        function test_6_unpaired_is_not_called_offline() {
            openAppList()
            ComputerManager.setState(true, false)
            settle(1)
            wait(400)
            verify(findText(/offline/) === null)
        }

        function test_7_steam_switch_keeps_the_page() {
            var page = openAppList()
            page.steamSwitchInProgress = true
            ComputerManager.setState(false, true)
            wait(300)
            compare(stackView.depth, 2)
            page.steamSwitchInProgress = false
        }

        function test_8_launch_waits_for_the_host_and_then_starts_once() {
            ComputerManager.hostCheckNeeded = true
            var page = openAppList()
            page.launchAt(2, true, false, false)
            page.launchAt(2, true, false, false)   // 還在確認時再按一次
            compare(ComputerManager.hostChecks, 1)
            compare(VrLauncher.launched.length, 0)
            ComputerManager.finishCheck(1, true)
            compare(VrLauncher.launched, ["Game"])
            compare(stackView.depth, 2)
        }

        function test_9_no_answer_means_no_launch_and_the_offline_dialog() {
            ComputerManager.hostCheckNeeded = true
            var page = openAppList()
            page.launchAt(2, true, false, false)
            tryVerify(function() { return findText(/Checking Host's status/) !== null }, 2000)   // 超過 0.4 秒才出現
            ComputerManager.finishCheck(1, false)
            settle(1)
            var wake = waitButton(/^Wake PC$/)
            tryCompare(wake, "activeFocus", true, 2000)   // 前一個對話框關閉時不能把焦點搶走
            verify(findText(/Checking Host/) === null)
            compare(VrLauncher.launched.length, 0)
        }

        function test_a_cancel_while_checking() {
            ComputerManager.hostCheckNeeded = true
            var page = openAppList()
            page.launchAt(2, true, false, false)
            mouseClick(waitButton(/^Cancel$/))
            wait(300)
            ComputerManager.finishCheck(1, true)
            compare(VrLauncher.launched.length, 0)
            compare(stackView.depth, 2)
        }

        function test_b_video_page_of_a_sleeping_host() {
            openAppList()
            var video = videoViewComponent.createObject(stackView)
            stackView.push(video)
            settle(3)
            compare(video.scopedHostUuid, "uuid-1")
            compare(ComputerManager.openHost, "uuid-1")
            // 播放中不動（輪詢停著，播放器自己會喚醒）
            VrLauncher.running = true
            ComputerManager.setState(false, true)
            wait(200)
            compare(stackView.depth, 3)
            VrLauncher.running = false
            settle(1)
            compare(stackView.currentItem, pcView)
            mouseClick(waitButton(/^Wake PC$/))
            tryCompare(ComputerManager, "wakeCalls", 1, 2000)
            ComputerManager.setState(true, true)
            settle(2)
        }

        function test_c_host_lost_while_another_page_covered_the_app_list() {
            openAppList()
            var cover = Qt.createQmlObject('import QtQuick 2.9; Item {}', stackView, '')
            stackView.push(cover)
            settle(3)
            compare(ComputerManager.openHost, "")
            ComputerManager.setState(false, true)
            stackView.pop()
            settle(1)
            waitButton(/^Wake PC$/)
        }
    }
}
