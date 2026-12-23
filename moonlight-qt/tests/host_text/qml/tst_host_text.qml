import QtQuick 2.9
import QtQuick.Controls 2.5
import QtTest 1.2

import AppModel 1.0

// 真的 PcView.qml、AppView.qml、DesktopLaunchSegue.qml
import "../../../app/gui"
import "../../../app/gui/HostText.js" as HostText

// §REVIEW-1224 S3-6／S3-7：主機給的名稱（遊戲、Steam 帳號、主機本身）在按鈕、下拉選單與提示文字裡照字面顯示，
// 送回主機的值不變。C++ 那一側是替身（imports/ 與 host_asleep 的 imports/）。
// 執行：
//   set QT_QUICK_CONTROLS_STYLE=Material
//   qmltestrunner -platform offscreen -input moonlight-qt\tests\host_text\qml\tst_host_text.qml ^
//                 -import moonlight-qt\tests\host_asleep\qml\imports -import moonlight-qt\tests\host_text\qml\imports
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
        id: appViewComponent
        AppView {}
    }

    Component {
        id: segueComponent
        DesktopLaunchSegue {}
    }

    // 量「照字面顯示」該有多寬
    Text {
        id: literal
        visible: false
        textFormat: Text.PlainText
    }

    // 格式自動判斷（按鈕、選單項目與提示文字用的就是這個）
    Text {
        id: automatic
        visible: false
    }

    TestCase {
        name: "HostText"
        when: windowShown

        readonly property string marked: "<b>Name</b> <img src=\"missing\">"

        function cleanup() {
            keyClick(Qt.Key_Escape)
            tryCompare(stackView, "busy", false, 3000)
            stackView.clear(StackView.Immediate)
            HostNames.runningAppId = 0
            HostNames.runningAppName = "Game"
            HostNames.steamProfiles = []
            HostNames.switchedTo = []
            wait(300)
        }

        function visibleChars(text) {
            return text.replace(/\u200b/g, "")
        }

        // item 是真的在畫字的那個 Text：內容跟原名一樣、寬度等於純文字排版（被當成標記時會短很多）
        function verifyLiteral(item, expected) {
            compare(visibleChars(item.text), expected)
            literal.font = item.font
            literal.text = item.text
            fuzzyCompare(item.implicitWidth, literal.implicitWidth, 0.5)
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

        // 畫面上（對話框、選單）內容符合的 Text；by 給 null 時找整個 overlay
        function findDrawn(by, expected) {
            return findVisual(by || window.Overlay.overlay, function(item) {
                return item.visible && item.textFormat !== undefined && item.text !== undefined
                        && visibleChars(item.text) === expected
            })
        }

        function waitDrawn(by, expected) {
            var item = null
            tryVerify(function() { item = findDrawn(by, expected); return item !== null }, 3000, "not shown: " + expected)
            return item
        }

        function test_1_plain_data() {
            return [
                {tag: "ordinary", name: "Tom & Jerry: 2 > 1", rich: false},
                {tag: "unicode", name: "\u6e2c\u8a66 \u904a\u6232\u2122", rich: false},
                {tag: "less-than", name: "I <3 Games", rich: false},
                {tag: "bold", name: "<b>Name</b>", rich: true},
                {tag: "leading-space", name: "  <u>Name</u> x", rich: true},
                {tag: "doctype", name: "<!DOCTYPE html><b>Name</b>", rich: true},
                {tag: "entity", name: "a &lt; b", rich: true},
            ]
        }

        function test_1_plain(data) {
            compare(visibleChars(HostText.plain(data.name)), data.name)
            literal.font = automatic.font
            literal.text = data.name
            // 對照組：不處理時 Qt 會把它當成標記
            automatic.text = data.name
            compare(Math.abs(automatic.implicitWidth - literal.implicitWidth) > 1, data.rich)
            automatic.text = HostText.plain(data.name)
            fuzzyCompare(automatic.implicitWidth, literal.implicitWidth, 0.5)
        }

        function test_2_plain_edge_values() {
            compare(HostText.plain(undefined), "")
            compare(HostText.plain(null), "")
            compare(HostText.plain(""), "")
            compare(HostText.plain("Desktop"), "Desktop")
        }

        function test_3_running_app_buttons() {
            HostNames.runningAppId = 2
            HostNames.runningAppName = marked
            var segue = segueComponent.createObject(stackView, {
                "computerIndex": 0, "hostUuid": "uuid-1", "hostName": "Host",
                "pageFactory": function(url, props) { return null },
                "showError": function(t) {}, "showToast": function(p, t) {}, "showOffline": function(u) {}
            })
            stackView.push(segue, {}, StackView.Immediate)
            verifyLiteral(waitDrawn(null, "Resume " + marked), "Resume " + marked)
            verifyLiteral(waitDrawn(null, "Quit " + marked + " and stream the desktop"), "Quit " + marked + " and stream the desktop")
        }

        function test_4_steam_profile_menu() {
            HostNames.steamProfiles = [{"persona": "Alice", "account": "alice"}, {"persona": marked, "account": "<b>bob</b>&lt;"}]
            var view = stackView.push(appViewComponent, {"computerIndex": 0, "objectName": "Host"}, StackView.Immediate)
            var combo = findVisual(view, function(item) { return item.textRole === "persona" })
            verify(combo)
            compare(combo.count, 2)
            combo.popup.open()
            tryCompare(combo.popup, "opened", true, 3000)
            verifyLiteral(waitDrawn(null, marked), marked)
            verifyLiteral(waitDrawn(null, "Alice"), "Alice")

            // 選第二個：送回主機的是原本的帳號
            var row = findVisual(window.Overlay.overlay, function(item) {
                return item.visible && item.highlighted !== undefined && item.text !== undefined && visibleChars(item.text) === marked
            })
            verify(row)
            mouseClick(row)
            tryVerify(function() { return HostNames.switchedTo.length === 1 }, 3000)
            compare(HostNames.switchedTo[0], "<b>bob</b>&lt;")
        }

        function test_5_rename_placeholder() {
            var view = stackView.push(pcViewComponent, {}, StackView.Immediate)
            var dialog = null
            var lists = [view.resources, view.data, view.contentItem.resources]
            for (var l = 0; l < lists.length && !dialog; l++) {
                for (var i = 0; lists[l] && i < lists[l].length; i++) {
                    if (lists[l][i] && lists[l][i].originalName !== undefined) {
                        dialog = lists[l][i]
                        break
                    }
                }
            }
            verify(dialog, "rename dialog not found")
            dialog.originalName = marked
            dialog.open()
            tryCompare(dialog, "opened", true, 3000)
            verifyLiteral(waitDrawn(null, marked), marked)
            dialog.close()
        }
    }
}
