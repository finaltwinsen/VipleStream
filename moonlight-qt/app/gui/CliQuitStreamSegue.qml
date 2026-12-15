import QtQuick 2.0
import QtQuick.Controls 2.2

import ComputerManager 1.0
import Session 1.0

Item {
    // §REVIEW-1104：這頁沒有 stageText，text 綁定會 ReferenceError，階段文字一直是空的
    property string stageText : qsTr("Establishing connection to PC...")

    function onSearchingComputer() {
        stageLabel.text = qsTr("Establishing connection to PC...")
    }

    function onQuittingApp() {
        stageLabel.text = qsTr("Quitting app...")
    }

    // §REVIEW-1214 U410#1／U414#1：失敗時不再開等待點擊的錯誤對話框（關掉時的 Qt.quit() 會把失敗變成結束碼 0）。
    // main.cpp 在 execute() 之前已接上 failed：印到 stderr 並以 1 結束；這裡只把原因顯示在畫面上。
    function onFailure(message) {
        stageSpinner.visible = false
        stageLabel.text = message
    }

    // §REVIEW-1214：訊號在頁面建好時就接，不包在 isExecuted() 裡——main 的 singleShot 可能先 execute()，
    // 之後 onActivated 整段跳過，階段文字就永遠不會更新
    Component.onCompleted: {
        launcher.searchingComputer.connect(onSearchingComputer)
        launcher.quittingApp.connect(onQuittingApp)
        launcher.failed.connect(onFailure)
    }

    StackView.onActivated: {
        toolBar.visible = false
        if (!launcher.isExecuted()) {
            launcher.execute(ComputerManager)
        }
    }

    Row {
        anchors.centerIn: parent
        spacing: 5

        BusyIndicator {
            id: stageSpinner
            running: visible
        }

        Label {
            id: stageLabel
            height: stageSpinner.height
            text: stageText
            // §REVIEW-1215 R051：失敗訊息含命令列給的主機名稱／主機回傳文字，固定純文字避免 AutoText
            textFormat: Text.PlainText
            font.pointSize: 20
            verticalAlignment: Text.AlignVCenter

            wrapMode: Text.Wrap
        }
    }
}
