import QtQuick 2.0
import QtQuick.Controls 2.2

ItemDelegate {
    property GridView grid
    // 選用：AppView 的過濾列（AppFilterBar）。有設的時候，最上面一列按上先到目前的分頁；
    // 主機清單頁（PcView）沒設，行為不變，照原本往工具列走
    property var filterBar: null

    highlighted: grid.activeFocus && grid.currentItem === this

    Keys.onLeftPressed: {
        grid.moveCurrentIndexLeft()
    }
    Keys.onRightPressed: {
        grid.moveCurrentIndexRight()
    }
    Keys.onDownPressed: {
        grid.moveCurrentIndexDown()
    }
    Keys.onUpPressed: {
        grid.moveCurrentIndexUp()

        // If we've reached the top of the grid, move focus to the toolbar
        // （用滑鼠進頁面時，第一格拿著焦點但格線沒有選取，這時也要到得了過濾列）
        if (grid.currentItem === this || (filterBar && grid.currentIndex < 0)) {
            if (!filterBar || !filterBar.visible || !filterBar.focusCurrentTab()) {
                nextItemInFocusChain(false).forceActiveFocus(Qt.TabFocus)
            }
        }
    }
    Keys.onReturnPressed: {
        clicked()
    }
    Keys.onEnterPressed: {
        clicked()
    }
}
