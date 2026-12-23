import QtQuick 2.9
import QtQuick.Controls 2.5
import QtTest 1.2

// 真的 PcView.qml（C++ 那一側是替身：ComputerModel 在這裡的 imports/，其他沿用 host_asleep 的）
import "../../../app/gui"

// §HOST-OUTDATED：主機比 app 舊時，主機清單的標記、選單項目、說明對話框與進入時的提示。執行（build.sh 會順便跑）：
//   set QT_QUICK_CONTROLS_STYLE=Material
//   qmltestrunner -platform offscreen -input moonlight-qt\tests\host_outdated\qml\tst_host_outdated.qml ^
//                 -import moonlight-qt\tests\host_asleep\qml\imports -import moonlight-qt\tests\host_outdated\qml\imports -o -,txt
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
        property var hostReminder: null
        Keys.onEscapePressed: testCase.escapes++   // AppContent.qml 在這裡做「返回」
    }

    Component {
        id: pcViewComponent
        PcView {}
    }

    TestCase {
        id: testCase
        name: "HostOutdated"
        when: windowShown

        property var pcView: null
        property int escapes: 0
        readonly property string hint: "Update the host to use new features"

        function init() {
            escapes = 0
            pcView = pcViewComponent.createObject(stackView)
            stackView.push(pcView, {}, StackView.Immediate)
            settle(1)
            tryVerify(function() { return cards().length === 3 }, 2000)
        }

        function cleanup() {
            for (var i = 0; i < 3 && findInOverlay(function(item) { return item.clicked !== undefined }); i++) {
                keyClick(Qt.Key_Escape)
                wait(300)
            }
            stackView.pop(null)
            settle(1)
            stackView.clear(StackView.Immediate)
            pcView.destroy()
            // 提示掛在 stackView 上（換頁也留著），等它自己收掉，不要影響下一項
            tryVerify(function() { return overlayText(/older VipleStream Server/) === null }, 9000)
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

        function findInOverlay(accept) {
            return findVisual(window.Overlay.overlay, function(item) { return item.visible && accept(item) })
        }

        function findText(root, pattern) {
            return findVisual(root, function(item) {
                return item.visible && item.text !== undefined && item.textFormat !== undefined && pattern.test(item.text)
            })
        }

        function overlayText(pattern) { return findText(window.Overlay.overlay, pattern) }

        function menuItem(pattern) {
            return findInOverlay(function(item) { return item.triggered !== undefined && pattern.test(item.text) })
        }

        // 依清單順序：0＝比較舊、1＝比較舊但沒配對、2＝版號相同
        function cards() {
            var out = []
            for (var i = 0; i < pcView.contentItem.children.length; i++) {
                var c = pcView.contentItem.children[i]
                if (c.openContextMenu !== undefined) {
                    out.push(c)
                }
            }
            return out.sort(function(a, b) { return a.x - b.x })
        }

        // 選單關閉與對話框進場都有動畫：等「正在執行較舊的…」那段字出來，讓版面停下來
        function waitHelp() {
            var label = null
            tryVerify(function() { label = overlayText(/Streaming still works/); return label !== null }, 3000)
            wait(400)
            return label
        }

        function test_1_only_the_older_hosts_are_marked() {
            var list = cards()
            verify(findText(list[0], new RegExp(hint)))
            verify(findText(list[1], new RegExp(hint)))
            verify(findText(list[2], new RegExp(hint)) === null)
            compare(list[0].height, list[2].height)
            compare(findText(list[0], /^v2\.1\.9$/).color, "#ffb347")
            compare(findText(list[1], /^\?$/).color, "#ffb347")   // 不報版號的舊 server
            compare(findText(list[2], /^v2\.1\.10$/).color, "#7a8a5a")
        }

        function test_2_marker_follows_the_model() {
            var list = cards()
            pcView.computerModel.setProperty(0, "serverVersion", "2.1.10")
            pcView.computerModel.setProperty(0, "hostOutdated", false)
            verify(findText(list[0], new RegExp(hint)) === null)
            compare(findText(list[0], /^v2\.1\.10$/).color, "#7a8a5a")
            pcView.computerModel.setProperty(0, "hostOutdated", true)
            verify(findText(list[0], new RegExp(hint)))
        }

        function test_3_clicking_the_marker_enters_the_host() {
            mouseClick(findText(cards()[0], new RegExp(hint)))
            settle(2)
            compare(stackView.currentItem.objectName, "Old host")
        }

        function test_4_reminds_once_per_host() {
            var toast = /Old host is running an older VipleStream Server \(2\.1\.9\)\./
            pcView.activateHost("uuid-old", "test")
            settle(2)
            var label = overlayText(toast)
            verify(label)
            compare(label.textFormat, Text.PlainText)
            verify(label.width <= 480)   // 不橫跨工具列兩側的按鈕
            keyClick(Qt.Key_Escape)      // 提示不可以吃掉返回鍵
            compare(escapes, 1)
            // 這時別的提示要排在它下面，不可以蓋掉它
            var later = pcView.showToast(stackView, "Another notice")
            var otherLabel = overlayText(/^Another notice$/)
            verify(otherLabel.mapToItem(null, 0, 0).y >= label.mapToItem(null, 0, 0).y + label.height)
            later.close()
            tryVerify(function() { return overlayText(toast) === null }, 9000)
            stackView.pop()
            settle(1)
            pcView.activateHost("uuid-old", "test")
            settle(2)
            wait(300)
            verify(overlayText(toast) === null)
        }

        function test_4b_reminds_when_opened_from_the_menu() {
            cards()[0].openContextMenu(false, "test")
            tryVerify(function() { return menuItem(/^View All Apps$/) !== null }, 2000)
            wait(300)
            mouseClick(menuItem(/^View All Apps$/))
            settle(2)
            verify(overlayText(/older VipleStream Server/))
        }

        function test_5_no_reminder_for_a_current_or_unpaired_host() {
            pcView.activateHost("uuid-new", "test")
            settle(2)
            wait(300)
            verify(overlayText(/older VipleStream Server/) === null)
            stackView.pop()
            settle(1)
            pcView.activateHost("uuid-unpaired", "test")   // 開配對對話框
            wait(500)
            verify(overlayText(/older VipleStream Server/) === null)
        }

        function test_6_menu_item_only_for_older_hosts() {
            var list = cards()
            list[2].openContextMenu(false, "test")
            tryVerify(function() { return menuItem(/^Rename PC$/) !== null }, 2000)
            verify(menuItem(/^How to Update the Host$/) === null)
            pcView.closeOpenMenu("test")
            wait(300)
            list[0].openContextMenu(false, "test")
            tryVerify(function() { return menuItem(/^How to Update the Host$/) !== null }, 2000)
        }

        function test_7_keyboard_and_gamepad_reach_the_help() {
            pcView.currentIndex = 0
            pcView.currentItem.forceActiveFocus()
            pcView.currentItem.openContextMenu(false, "menu-key")
            var item = null
            tryVerify(function() { item = menuItem(/^How to Update the Host$/); return item !== null }, 2000)
            wait(300)
            for (var i = 0; i < 12 && !item.activeFocus; i++) {
                keyClick(Qt.Key_Down)
            }
            verify(item.activeFocus)
            keyClick(Qt.Key_Return)
            var label = waitHelp()
            compare(label.textFormat, Text.PlainText)
            verify(!label.truncated)
            var lines = label.text.split("\n")
            compare(lines[0], "Old host is running an older VipleStream Server than this app.")
            compare(lines[2], "Host: 2.1.9")
            compare(lines[3], "This app: 2.1.10")
            verify(/github\.com\/finaltwinsen\/VipleStream\/releases\.$/.test(label.text))
            keyClick(Qt.Key_Return)   // 焦點在「OK」
            tryVerify(function() { return overlayText(/Streaming still works/) === null }, 2000)
        }

        function test_8_mouse_opens_the_help_and_the_name_stays_text() {
            cards()[1].openContextMenu(false, "right-click")
            tryVerify(function() { return menuItem(/^How to Update the Host$/) !== null }, 2000)
            wait(300)
            mouseClick(menuItem(/^How to Update the Host$/))
            var lines = waitHelp().text.split("\n")
            // 名稱裡的標籤與佔位符原樣顯示，不影響後面的值
            compare(lines[0], "<b>Stranger</b> %1 %3 is running an older VipleStream Server than this app.")
            compare(lines[2], "Host: ?")
            keyClick(Qt.Key_Escape)
            tryVerify(function() { return overlayText(/Streaming still works/) === null }, 2000)
        }

        function test_9_menu_stays_open_when_only_the_version_changes() {
            cards()[0].openContextMenu(false, "test")
            tryVerify(function() { return menuItem(/^How to Update the Host$/) !== null }, 2000)
            pcView.computerModel.setProperty(0, "hostOutdated", false)
            wait(200)
            verify(menuItem(/^How to Update the Host$/) === null)
            verify(menuItem(/^Rename PC$/))
        }
    }
}
