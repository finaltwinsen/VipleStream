import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3

// app 選單的過濾列：分頁一列單選 + 文字搜尋 + 已顯示／總數。放在 Steam 帳號列下方、不透明底，
// 高度算進 AppView 格線的 topMargin。規則見 docs/specs/app_filter.md，套用過濾由 AppView 呼叫 AppModel。
// 這個元件只管畫面與焦點：分頁被選（tabSelected）、搜尋停 150 ms（searchCommitted）都只發訊號
Rectangle {
    id: bar

    property var appModel: null
    property Theme theme: Theme {}
    readonly property int barHeight: 56

    // 目前分頁那顆鈕（格線最上面一列按上時把焦點放過去）；搜尋框給 AppView 與測試用
    property Item currentTabItem: null
    property alias searchField: searchFieldInternal

    signal tabSelected(string tab)
    signal searchCommitted(string text)
    signal upRequested()
    signal downRequested()

    height: visible ? barHeight : 0
    implicitHeight: height
    color: theme.ink2

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: bar.theme.line2
    }

    function tabLabel(key) {
        switch (key) {
        case "all": return qsTr("All")
        case "vr": return qsTr("VR")
        case "flat": return qsTr("Flat screen")
        case "recent": return qsTr("Recent")
        case "new": return qsTr("Not played")
        default: return key
        }
    }

    function tabButtonAt(i) {
        return tabRepeater.itemAt(i)
    }

    function updateCurrentTabItem() {
        var tabs = appModel ? appModel.filterTabs : []
        var index = tabs ? tabs.indexOf(appModel ? appModel.filterTab : "all") : -1
        currentTabItem = index >= 0 ? tabButtonAt(index) : null
    }

    function focusTabAt(i) {
        if (!visible || i < 0 || i >= tabRepeater.count) {
            return false
        }
        var item = tabButtonAt(i)
        if (!item) {
            return false
        }
        item.forceActiveFocus(Qt.TabFocus)
        return true
    }

    function focusCurrentTab() {
        if (!visible) {
            return false
        }
        updateCurrentTabItem()
        return focusTabAt(tabRepeater.count > 0 && appModel ? appModel.filterTabs.indexOf(appModel.filterTab) : 0)
            || focusTabAt(0)
    }

    function focusSearch() {
        if (!visible) {
            return false
        }
        searchFieldInternal.forceActiveFocus()
        searchFieldInternal.selectAll()
        return true
    }

    function focusNextFromTab(i) {
        return i + 1 < tabRepeater.count ? focusTabAt(i + 1) : focusSearch()
    }

    // 清掉搜尋框並馬上套用（Esc／返回先清搜尋字、清除鈕）
    property bool ignoreTextChange: false
    function clearSearch() {
        searchTimer.stop()
        ignoreTextChange = true
        searchFieldInternal.text = ""
        ignoreTextChange = false
        searchCommitted("")
    }

    Connections {
        target: bar.appModel

        function onFilterChanged() {
            bar.updateCurrentTabItem()
            // 外面清掉搜尋字（「顯示全部」）時跟著清；自己打字套用時文字已經一樣，不會動到游標。
            // 正在等防抖的那段時間不跟著改，避免把還沒套用的輸入蓋掉
            if (!searchTimer.running && bar.appModel && searchFieldInternal.text !== bar.appModel.filterText) {
                bar.ignoreTextChange = true
                searchFieldInternal.text = bar.appModel.filterText || ""
                bar.ignoreTextChange = false
            }
        }
    }

    Component.onCompleted: {
        bar.updateCurrentTabItem()
    }

    Timer {
        id: searchTimer
        interval: 150
        onTriggered: bar.searchCommitted(searchFieldInternal.text)
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 12
        anchors.rightMargin: 12
        anchors.topMargin: 6
        anchors.bottomMargin: 6
        spacing: 8

        Repeater {
            id: tabRepeater
            model: bar.appModel ? bar.appModel.filterTabs : []

            delegate: Button {
                id: tabButton

                property string tabKey: modelData
                readonly property bool selected: bar.appModel !== null && tabKey === bar.appModel.filterTab

                Layout.preferredHeight: 44
                Layout.minimumHeight: 44
                focusPolicy: Qt.TabFocus
                text: bar.tabLabel(tabKey)

                background: Rectangle {
                    radius: 4
                    color: tabButton.selected ? bar.theme.lime : bar.theme.ink3
                    border.color: bar.theme.lime
                    border.width: tabButton.visualFocus ? 2 : 0
                }
                contentItem: Text {
                    text: tabButton.text
                    color: tabButton.selected ? bar.theme.limeInk : bar.theme.paper
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    font.pixelSize: 14
                    font.bold: tabButton.selected
                }

                onClicked: {
                    searchTimer.stop()
                    bar.tabSelected(tabKey)
                }

                Component.onCompleted: bar.updateCurrentTabItem()

                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                Keys.onLeftPressed: bar.focusTabAt(index - 1)
                Keys.onRightPressed: bar.focusNextFromTab(index)
                Keys.onUpPressed: bar.upRequested()
                Keys.onDownPressed: bar.downRequested()
            }
        }

        Item {
            Layout.fillWidth: true
        }

        Item {
            Layout.preferredWidth: 240
            Layout.preferredHeight: 44
            Layout.minimumHeight: 44

            TextField {
                id: searchFieldInternal
                objectName: "appFilterSearch"
                anchors.fill: parent
                placeholderText: qsTr("Search games")
                selectionColor: bar.theme.lime
                selectedTextColor: bar.theme.limeInk

                onTextChanged: {
                    if (bar.ignoreTextChange) {
                        return
                    }
                    if (bar.appModel && text === bar.appModel.filterText) {
                        searchTimer.stop()
                        return
                    }
                    searchTimer.restart()
                }

                Keys.onReturnPressed: {
                    searchTimer.stop()
                    bar.searchCommitted(text)
                }
                Keys.onEnterPressed: {
                    searchTimer.stop()
                    bar.searchCommitted(text)
                }
                Keys.onUpPressed: bar.upRequested()
                Keys.onDownPressed: bar.downRequested()
                // 游標已經在最前面時，左邊回到目前的分頁；不在最前面就讓輸入框自己移游標
                Keys.onLeftPressed: function(event) {
                    if (cursorPosition === 0 && bar.focusCurrentTab()) {
                        event.accepted = true
                    }
                }
            }

            Button {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                height: 44
                visible: searchFieldInternal.text.length > 0
                // 只給滑鼠／雷射點：鍵盤與手把的左右要在分頁與搜尋框之間走，不多一站
                focusPolicy: Qt.NoFocus
                flat: true
                text: qsTr("Clear search")
                onClicked: bar.clearSearch()
            }
        }

        Label {
            Layout.preferredHeight: 44
            Layout.minimumHeight: 44
            verticalAlignment: Text.AlignVCenter
            text: qsTr("%1 of %2").arg(bar.appModel ? bar.appModel.shownCount : 0)
                                   .arg(bar.appModel ? bar.appModel.totalCount : 0)
            color: bar.theme.paper2
            font.family: bar.theme.fontMono
            font.pixelSize: 12
        }
    }
}
