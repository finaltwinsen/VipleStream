import QtQuick 2.9
import QtQuick.Controls 2.2

GridView {
    property int minMargin: 10
    property real availableWidth: (parent.width - 2 * minMargin)
    property int itemsPerRow: availableWidth / cellWidth
    // 決定要不要置中時用幾個項目算。會被過濾的清單給總數：過濾到剩幾個時左右邊界才不會變、整排不會跳
    property int marginItemCount: count
    property real horizontalMargin: itemsPerRow < marginItemCount && availableWidth >= cellWidth ?
                                        (availableWidth % cellWidth) / 2 : minMargin

    function updateMargins() {
        leftMargin = horizontalMargin
        rightMargin = horizontalMargin
    }

    onHorizontalMarginChanged: {
        updateMargins()
    }

    Component.onCompleted: {
        updateMargins()
    }

    boundsBehavior: Flickable.OvershootBounds

    // §VR-SHELL-SMOOTH：上下各先建好約兩列（非同步，分攤到捲動之前），捲到時不用當場建
    cacheBuffer: Math.max(320, cellHeight * 2)
}
