import QtQuick 2.9
import QtQuick.Controls 2.5
import QtTest 1.2

import SdlGamepadKeyNavigation 1.0

import "../../../app/gui"

// 真的 AppView.qml＋AppFilterBar.qml，40 個 app：焦點走法、返回鍵、滑鼠、LB／RB。C++ 型別是替身（imports/）
Item {
    id: root
    width: 1280
    height: 800
    property int leaves: 0

    Row {
        id: toolBar
        z: 1
        Button { id: toolButton; objectName: "toolButton"; text: "T"; focusPolicy: Qt.TabFocus }
    }

    StackView {
        id: stackView
        anchors.fill: parent
        anchors.topMargin: 60
        focus: true
        // AppContent.qml 在這裡離開目前的頁
        Keys.onEscapePressed: root.leaves++
        Keys.onBackPressed: root.leaves++
    }

    Component { id: appViewComponent; AppView {} }

    TestCase {
        name: "AppViewFilter"
        when: windowShown
        property var view: null
        property var bar: null
        property var search: null

        function init() {
            root.leaves = 0
            view = stackView.push(appViewComponent, {"computerIndex": 0, "objectName": "Host"}, StackView.Immediate)
            tryCompare(view, "activated", true, 2000)
            compare(view.count, 40)
            search = findChild(view, "appFilterSearch")
            verify(search)
            bar = search
            while (bar && bar.focusCurrentTab === undefined) { bar = bar.parent }
            verify(bar && bar.visible)
            view.currentIndex = 0
            view.forceLayout()
            view.currentItem.forceActiveFocus()
            verify(view.currentItem.activeFocus)
        }
        function cleanup() { stackView.clear(StackView.Immediate); view = null; wait(0) }

        function tab(i) { return bar.tabButtonAt(i) }
        function typeText(s) { for (var i = 0; i < s.length; i++) keyClick(s[i]) }

        function test_focusPath() {
            keyClick(Qt.Key_Up)
            verify(tab(0).activeFocus, "top row up -> current tab")
            keyClick(Qt.Key_Right)
            verify(tab(1).activeFocus)
            keyClick(Qt.Key_Return)
            compare(view.appModel.filterTab, "vr")
            compare(view.count, 20)
            verify(tab(1).activeFocus, "focus stays on the tab after choosing it")
            keyClick(Qt.Key_Down)
            tryVerify(function() { return view.currentItem && view.currentItem.activeFocus }, 1000, "tab down -> grid")
            compare(view.currentIndex, 0)
            keyClick(Qt.Key_Up)
            verify(tab(1).activeFocus, "up goes to the selected tab, not the first")
            keyClick(Qt.Key_Up)
            verify(toolButton.activeFocus, "tab up -> toolbar")
        }

        function test_typingKeepsTheSearchBox() {
            view.currentIndex = 3
            keyClick(Qt.Key_F, Qt.ControlModifier)
            typeText("a")
            wait(250)
            compare(view.count, 40)
            verify(search.activeFocus, "one letter, list rebuilt")
            typeText("l")
            tryCompare(view, "count", 20, 1000)
            verify(search.activeFocus, "second letter")
            compare(search.text, "al")
            keyClick(Qt.Key_Down)
            tryVerify(function() { return view.currentItem && view.currentItem.activeFocus }, 1000)
            compare(view.appModel.appIdAt(view.currentIndex), 103, "back on the app picked before")
        }

        function test_backgroundUpdateKeepsTheSearchBox() {
            view.currentIndex = 3
            keyClick(Qt.Key_F, Qt.ControlModifier)
            view.appModel.refill()
            wait(50)
            verify(search.activeFocus)
        }

        function test_escapeLeavesWhenNoSearch() {
            keyClick(Qt.Key_Escape)
            compare(root.leaves, 1)
            keyClick(Qt.Key_Back)
            compare(root.leaves, 2)
        }

        function test_searchThenEscape() {
            keyClick(Qt.Key_F, Qt.ControlModifier)
            verify(search.activeFocus)
            typeText("zzz")
            tryCompare(view, "count", 0, 1000)
            verify(search.activeFocus, "no result: keep typing")
            verify(findChild(view, "appFilterShowAll").visible)
            keyClick(Qt.Key_Escape)
            compare(search.text, "")
            compare(view.count, 40)
            compare(root.leaves, 0)
            keyClick(Qt.Key_Escape)
            compare(root.leaves, 1)
        }

        function test_showAllReachable() {
            keyClick(Qt.Key_F, Qt.ControlModifier)
            typeText("zzz")
            keyClick(Qt.Key_Return)
            compare(view.count, 0)
            var button = findChild(view, "appFilterShowAll")
            verify(button.activeFocus, "enter with no result -> Show all")
            keyClick(Qt.Key_Return)
            compare(view.count, 40)
            compare(search.text, "")
            tryVerify(function() { return view.currentItem && view.currentItem.activeFocus }, 1000)
        }

        function test_enterGoesToFirstResult() {
            keyClick(Qt.Key_F, Qt.ControlModifier)
            typeText("alpha 1")
            keyClick(Qt.Key_Return)
            compare(view.count, 6)
            tryVerify(function() { return view.currentItem && view.currentItem.activeFocus }, 1000)
            compare(view.currentIndex, 0)
        }

        function test_cursorKeysInSearch() {
            keyClick(Qt.Key_F, Qt.ControlModifier)
            typeText("ab")
            keyClick(Qt.Key_Left)
            compare(search.cursorPosition, 1)
            verify(search.activeFocus)
            keyClick(Qt.Key_Left)
            keyClick(Qt.Key_Left)
            verify(tab(0).activeFocus, "left at the start -> tab")
        }

        function test_mouse() {
            mouseClick(tab(2))
            compare(view.appModel.filterTab, "flat")
            compare(view.count, 20)
            var depth = stackView.depth
            mouseClick(bar, 640, 28)
            wait(50)
            compare(stackView.depth, depth, "a click on the empty part must not start the game underneath")
            view.applyFilter("all", "x", true)
            mouseClick(findChild(view, "appFilterClear"))
            compare(search.text, "")
            compare(view.count, 40)
        }

        function test_mouseTabKeepsNothingSelected() {
            stackView.clear(StackView.Immediate)
            view = stackView.push(appViewComponent, {"computerIndex": 0, "objectName": "Host"}, StackView.Immediate)
            tryCompare(view, "activated", true, 2000)
            view.applyFilter("vr", "", true)
            compare(view.currentIndex, -1, "no tile lights up (its tooltip would cover the tabs)")
        }

        function test_columnsStayPutWithFewResults() {
            var x = view.currentItem.mapToItem(view, 0, 0).x
            var margin = view.leftMargin
            verify(margin > view.minMargin, "centred with 40 apps")
            view.applyFilter("all", view.appModel.nameAt ? view.appModel.nameAt(0) : "Game 1", true)
            verify(view.count > 0 && view.count < 40)
            wait(100)
            compare(view.leftMargin, margin)
            view.applyFilter("all", "", true)
            wait(300)
            view.forceLayout()
            compare(view.currentItem.mapToItem(view, 0, 0).x, x)
        }

        function test_passingThroughATabKeepsTheOriginalApp() {
            press(Qt.Key_Down, 2)
            var picked = view.appModel.appIdAt(view.currentIndex)
            verify(view.currentIndex > 0)
            var vr = (picked - 100) % 2 === 1
            SdlGamepadKeyNavigation.tabRequested(1)
            if (vr) { SdlGamepadKeyNavigation.tabRequested(1) }
            compare(view.currentIndex, 0, "the picked app is not in this tab")
            while (view.appModel.filterTab !== "all") { SdlGamepadKeyNavigation.tabRequested(-1) }
            compare(view.appModel.appIdAt(view.currentIndex), picked)
            // 沒有任何結果時也一樣
            view.applyFilter("all", "zzz", true)
            compare(view.count, 0)
            view.applyFilter("all", "", true)
            compare(view.appModel.appIdAt(view.currentIndex), picked)
        }

        function test_shoulderButtons() {
            SdlGamepadKeyNavigation.tabRequested(1)
            compare(view.appModel.filterTab, "vr")
            SdlGamepadKeyNavigation.tabRequested(1)
            SdlGamepadKeyNavigation.tabRequested(1)
            compare(view.appModel.filterTab, "flat", "stops at the end")
            SdlGamepadKeyNavigation.tabRequested(-1)
            compare(view.appModel.filterTab, "vr")
            tryVerify(function() { return view.currentItem && view.currentItem.activeFocus }, 1000)
        }

        function test_upWithNothingSelected() {
            // 用滑鼠點進來的狀態：剛開頁、沒有選取任何一格
            stackView.clear(StackView.Immediate)
            view = stackView.push(appViewComponent, {"computerIndex": 0, "objectName": "Host"}, StackView.Immediate)
            tryCompare(view, "activated", true, 2000)
            compare(view.currentIndex, -1)
            view.forceActiveFocus()
            keyClick(Qt.Key_Up)
            verify(view.filterBarHasFocus(), "Up reaches the tabs when no app is selected")
            keyClick(Qt.Key_Down)
            compare(view.currentIndex, 0)
            tryVerify(function() { return view.currentItem && view.currentItem.activeFocus }, 1000)
        }

        function tileTop() { return view.currentItem.mapToItem(view, 0, 0).y }
        function press(key, n) { for (var i = 0; i < n; i++) { keyClick(key); wait(250) } }

        function test_filterScrollsToTopAndKeepsSelection() {
            press(Qt.Key_Down, 5)
            var picked = view.appModel.appIdAt(view.currentIndex)
            verify(view.contentY > view.originY + 200, "scrolled down y=" + view.contentY)
            view.applyFilter((picked - 100) % 2 ? "vr" : "flat", "", true)
            compare(view.appModel.appIdAt(view.currentIndex), picked)
            wait(400)
            verify(view.contentY <= view.originY - view.topMargin + 2, "back at the top y=" + view.contentY)
        }

        function test_tileNotUnderTheBar() {
            // 往上走時，選到的那一排不可以被固定的過濾列蓋住；往下走時整格都在畫面裡
            press(Qt.Key_Down, 6)
            verify(tileTop() + view.currentItem.height <= view.height + 1, "bottom " + (tileTop() + view.currentItem.height))
            for (var i = 0; i < 6; i++) {
                press(Qt.Key_Up, 1)
                verify(tileTop() >= bar.y + bar.height, "row " + i + " tile y=" + tileTop() + " bar bottom=" + (bar.y + bar.height))
            }
            compare(view.currentIndex, 0)
            verify(view.contentY <= view.originY - view.topMargin + 2, "first row shows the whole top y=" + view.contentY)
        }
    }
}
