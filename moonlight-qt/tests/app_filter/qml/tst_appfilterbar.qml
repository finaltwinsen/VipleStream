import QtQuick 2.9
import QtQuick.Controls 2.2
import QtTest 1.2

import "../../../app/gui"

// 真的 AppFilterBar.qml（左右移動、選取、防抖套用搜尋）。AppModel 是替身，只給屬性與 filterChanged；
// 套用過濾的責任在 AppView，這裡只驗訊號與焦點
Item {
    id: root
    width: 1000
    height: 200

    QtObject {
        id: fakeModel

        property string filterTab: "all"
        property string filterText: ""
        property var filterTabs: ["all", "vr", "flat"]
        property bool filterBarVisible: true
        property int shownCount: 12
        property int totalCount: 86
        property bool filterActive: false
        property bool vrAvailable: true

        signal filterChanged()
    }

    property var selectedTabs: []
    property var committedTexts: []
    property int upCount: 0
    property int downCount: 0

    AppFilterBar {
        id: bar
        width: parent.width
        visible: true
        appModel: fakeModel

        onTabSelected: function(tab) { root.selectedTabs = root.selectedTabs.concat([tab]) }
        onSearchCommitted: function(text) { root.committedTexts = root.committedTexts.concat([text]) }
        onUpRequested: root.upCount++
        onDownRequested: root.downCount++
    }

    TestCase {
        name: "AppFilterBar"
        when: windowShown

        function init() {
            fakeModel.filterTab = "all"
            fakeModel.filterText = ""
            root.selectedTabs = []
            root.committedTexts = []
            root.upCount = 0
            root.downCount = 0
            bar.searchField.text = ""
            verify(bar.focusCurrentTab(), "no current tab button to focus")
            tryCompare(bar.currentTabItem, "visualFocus", true, 2000)
        }

        function test_leftRightBetweenTabsAndSearch() {
            // 最右邊的分頁往右到搜尋框
            verify(bar.focusTabAt(2))
            tryCompare(bar.tabButtonAt(2), "visualFocus", true, 2000)
            keyClick(Qt.Key_Right)
            tryCompare(bar.searchField, "activeFocus", true, 2000)

            // 搜尋框游標在最前面時往左回目前分頁（all）
            compare(bar.searchField.cursorPosition, 0)
            keyClick(Qt.Key_Left)
            tryCompare(bar.tabButtonAt(0), "visualFocus", true, 2000)

            // 第一顆往左停在原地，往右到下一顆
            keyClick(Qt.Key_Left)
            verify(bar.tabButtonAt(0).visualFocus)
            keyClick(Qt.Key_Right)
            tryCompare(bar.tabButtonAt(1), "visualFocus", true, 2000)
            verify(bar.tabButtonAt(1).activeFocus)
        }

        function test_enterSelectsTab() {
            verify(bar.focusTabAt(1))
            tryCompare(bar.tabButtonAt(1), "visualFocus", true, 2000)
            keyClick(Qt.Key_Return)
            tryVerify(function() { return root.selectedTabs.length === 1 }, 2000)
            compare(root.selectedTabs[0], "vr")
        }

        function test_upDownLeaveTheBar() {
            keyClick(Qt.Key_Up)
            tryVerify(function() { return root.upCount === 1 }, 2000)
            keyClick(Qt.Key_Down)
            tryVerify(function() { return root.downCount === 1 }, 2000)

            verify(bar.focusSearch())
            tryCompare(bar.searchField, "activeFocus", true, 2000)
            keyClick(Qt.Key_Up)
            tryVerify(function() { return root.upCount === 2 }, 2000)
        }

        function test_searchTextCommitsAfterDebounceAndFocusStays() {
            verify(bar.focusSearch())
            tryCompare(bar.searchField, "activeFocus", true, 2000)
            bar.searchField.text = "doom"
            compare(root.committedTexts.length, 0)
            tryVerify(function() { return root.committedTexts.length === 1 }, 2000)
            compare(root.committedTexts[0], "doom")
            // 打字套用之後焦點還在輸入框
            verify(bar.searchField.activeFocus)
        }
    }
}
