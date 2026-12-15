import QtQuick 2.0
import QtQuick.Controls 2.2

import ComputerManager 1.0
import Session 1.0

Item {
    id: quitSegue
    property string appName
    property var quitRunningAppFn
    property Session nextSession : null
    property string nextAppName : ""
    // §VR-LAUNCHER：VR 模式結束舊 app 後改呼叫這個（另開 VR 串流子行程），不在 GUI 行程裡串流
    property var nextLaunchFn : null

    property string stageText : qsTr("Quitting %1...").arg(appName)
    // §REVIEW-1104：失敗時先留在這一頁，等錯誤對話框關掉才 pop
    property bool popAfterErrorDialog : false
    // §REVIEW-1203：離開 StackView 後要做的收尾（DesktopLaunchSegue 用它銷毀自己與它的 AppModel）。
    // 設了這個的建立者也要求這一頁自己銷毀（createObject 建的頁 StackView 不會銷毀）。
    property var cleanupFn : null

    function quitAppCompleted(error)
    {
        // Display a failed dialog if we got an error
        if (error !== undefined) {
            errorDialog.text = error
            errorDialog.open()
            console.error(error)
            // §REVIEW-1104：錯誤對話框是這一頁的子物件，立刻 pop 會把失敗原因一起拆掉
            popAfterErrorDialog = true
            return
        }

        // If we're supposed to launch another game after this, do so now
        if (error === undefined && nextSession !== null) {
            var component = Qt.createComponent("StreamSegue.qml")
            var segue = component.createObject(stackView, {"appName": nextAppName, "session": nextSession})
            stackView.replace(segue)
        }
        else {
            // Exit this view
            stackView.pop()
            if (error === undefined && nextLaunchFn) {
                nextLaunchFn()
            }
        }
    }

    StackView.onActivated: {
        // Hide the toolbar before we start loading
        toolBar.visible = false

        // Connect the quit completion signal
        ComputerManager.quitAppCompleted.connect(quitAppCompleted)

        // Start the quit operation if requested
        if (quitRunningAppFn) {
            quitRunningAppFn()
        }
    }

    StackView.onDeactivating: {
        // Show the toolbar again
        toolBar.visible = true

        // Disconnect the signal
        ComputerManager.quitAppCompleted.disconnect(quitAppCompleted)
    }

    StackView.onRemoved: {
        // §REVIEW-1215 R051：不修——沒設 cleanupFn 的呼叫端在這一頁的 context 建下一頁，這裡自毀會讓 StreamSegue 跟著失效
        if (cleanupFn) {
            var fn = cleanupFn
            cleanupFn = null
            Qt.callLater(function() {
                fn()
                quitSegue.destroy()
            })
        }
    }

    Row {
        anchors.centerIn: parent
        spacing: 5

        BusyIndicator {
            id: stageSpinner
            // §REVIEW-1215 R051：不修——Material 的 BusyIndicator 停轉就整個透明，頭盔介面會完全沒有進行中的指示
            running: visible
        }

        Label {
            id: stageLabel
            height: stageSpinner.height
            text: stageText
            textFormat: Text.PlainText  // §REVIEW-1213 M8：含主機給的 app 名稱
            font.pointSize: 20
            verticalAlignment: Text.AlignVCenter

            wrapMode: Text.Wrap
        }
    }

    ErrorMessageDialog {
        id: errorDialog

        onClosed: {
            // §REVIEW-1104：看完失敗原因才離開；延後 pop，避免在對話框的 closed 裡面拆掉自己
            if (popAfterErrorDialog) {
                popAfterErrorDialog = false
                Qt.callLater(function() { stackView.pop() })
            }
        }
    }
}
