import QtQuick 2.0
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.2

import Updater 1.0

// 四狀態對話框：confirm / downloading / failed / notify。
//
// §F9：notify＝本平台不能自動安裝（Linux arm64、Flatpak、非 AppImage 的
// Linux x64、其他架構）。只通知有新版＋Updater.manualUpdateHint，按鈕只有
// 「Open release page / Close」，不呼叫 startUpdate（不打 API、不下載）。
//
// 不用 standardButtons + DialogButtonBox，因為標準按鈕 emit accepted /
// rejected 後 Dialog 會 auto-close，從 confirm 切到 downloading 會閃。
// 改成自製 footer + closePolicy: NoAutoClose，狀態切換完全由 mode 控制。
//
// readyToRestart 觸發後立即 Qt.quit() — helper 已在等本 PID 退出，
// 多停留會撞 30s Wait-Process timeout。
NavigableDialog {
    id: dialog

    closePolicy: Popup.NoAutoClose
    modal: true

    property string newVersion: ""
    property string releasePageUrl: ""
    property string mode: "confirm"           // "confirm" / "downloading" / "failed" / "notify" / "installer"
    property string errorMessage: ""

    function openForVersion(version, pageUrl) {
        dialog.newVersion     = version
        dialog.releasePageUrl = pageUrl
        dialog.mode           = Updater.autoInstallSupported ? "confirm" : "notify"
        dialog.errorMessage   = ""
        Updater.fetchReleaseNotes(version)   // §UPDATE-NOTES：更新摘要
        dialog.open()
    }

    // §AUTO-UPDATE：自動安裝——直接進 downloading，下載驗證完成後照常 Qt.quit() 交給 helper 換檔重啟
    function startAutomatic(version, pageUrl) {
        // §UPDATE-PROBE：這版先前在這台機器試跑失敗（例如程式庫太舊）就不自動下載，
        // 右上角更新按鈕留著讓使用者手動再試；下一版照常。
        if (!Updater.autoInstallAllowed(version)) {
            return
        }
        dialog.newVersion     = version
        dialog.releasePageUrl = pageUrl
        dialog.mode           = "downloading"
        dialog.errorMessage   = ""
        dialog.open()
        Updater.startUpdate(version)
    }

    // §REVIEW-1215 R052：單次替換會被 "!![" 還原成圖片語法；反覆移除到沒有 "![" 為止
    function stripMarkdownImages(md) {
        var s = String(md)
        var next = s
        do {
            s = next
            next = s.split("![").join("[")
        } while (next !== s)
        return next
    }

    // 手把／鍵盤：焦點在按鈕上時，上下鍵捲動更新摘要
    function scrollNotes(step) {
        if (!notesView.visible) return
        var bar = notesView.ScrollBar.vertical
        bar.position = Math.max(0, Math.min(1 - bar.size, bar.position + step))
    }

    Connections {
        target: Updater
        function onUpdateFailed(msg) {
            dialog.errorMessage = msg
            dialog.mode         = "failed"
            if (!dialog.opened) dialog.open()
        }
        function onReadyToRestart() {
            Qt.quit()
        }
        // Quest：APK 已交給系統安裝程式，app 不結束；留在 VR 介面等使用者確認。
        function onInstallerOpened() {
            dialog.mode = "installer"
        }
    }

    ColumnLayout {
        spacing: 16

        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: 480
            wrapMode: Text.Wrap
            font.pixelSize: 16
            textFormat: Text.PlainText  // §REVIEW-1111（第二輪）：版號來自網路
            text: {
                if (dialog.mode === "confirm") {
                    return qsTr("Download and install VipleStream %1?").arg(dialog.newVersion)
                }
                if (dialog.mode === "downloading") {
                    return Updater.status || qsTr("Working…")
                }
                if (dialog.mode === "notify") {
                    return qsTr("VipleStream %1 is available.").arg(dialog.newVersion)
                }
                if (dialog.mode === "installer") {
                    return qsTr("The Android installer is open. Confirm there to finish updating to VipleStream %1.").arg(dialog.newVersion)
                }
                return qsTr("Update failed")
            }
        }

        // §UPDATE-NOTES：更新摘要（release notes 的開頭說明＋What's new）
        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: 560
            visible: (dialog.mode === "confirm" || dialog.mode === "notify") &&
                     (Updater.releaseNotesState === "loading" || Updater.releaseNotesState === "failed")
            font.pixelSize: 12
            opacity: 0.7
            text: Updater.releaseNotesState === "loading" ? qsTr("Loading release notes…")
                                                          : qsTr("Couldn't load the release notes.")
        }

        ScrollView {
            id: notesView
            Layout.fillWidth: true
            Layout.preferredWidth: 560
            Layout.maximumWidth: 560
            Layout.preferredHeight: Math.min(notesLabel.implicitHeight, 320)
            visible: (dialog.mode === "confirm" || dialog.mode === "notify") &&
                     Updater.releaseNotesState === "ready"
            clip: true
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

            Label {
                id: notesLabel
                width: notesView.availableWidth
                wrapMode: Text.Wrap
                textFormat: Text.MarkdownText
                // §REVIEW-1119：MarkdownText 排版就會去抓 ![alt](url)，不必點連結。
                // Windows 上 file:// 會連 UNC 並送出驗證。拿掉驚嘆號就變成一般連結，
                // 下面仍只放行 https，打開對話框時不會自己抓圖。
                // §REVIEW-1215 R052：改成重複移除到收斂，避免 "!![" 繞過
                text: dialog.stripMarkdownImages(Updater.releaseNotes)
                // §REVIEW-1111（第二輪）：release notes 來自網路，只開 https 連結
                onLinkActivated: function(link) {
                    if (String(link).indexOf("https://") === 0) {
                        Qt.openUrlExternally(link)
                    }
                }
            }
        }

        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: 480
            wrapMode: Text.Wrap
            visible: dialog.mode === "confirm"
            text: Updater.usesSystemInstaller
                  ? qsTr("VipleStream will download the new APK, verify it, and open the Android installer. Confirm there to finish updating.")
                  : qsTr("VipleStream will close and relaunch automatically after the update is applied. " +
                         "On Windows you may be prompted by UAC if installed to Program Files.")
        }

        // §F9：只通知模式的說明（例如 Flatpak／非 AppImage 該怎麼手動更新）
        Label {
            Layout.fillWidth: true
            Layout.maximumWidth: 480
            wrapMode: Text.Wrap
            visible: dialog.mode === "notify"
            text: Updater.manualUpdateHint
        }

        // 下載進度
        ColumnLayout {
            visible: dialog.mode === "downloading"
            Layout.fillWidth: true
            Layout.maximumWidth: 480
            spacing: 6

            ProgressBar {
                Layout.fillWidth: true
                from: 0
                to:   Updater.bytesTotal > 0 ? Updater.bytesTotal : 1
                value: Updater.bytesReceived
                indeterminate: Updater.bytesTotal <= 0
            }

            Label {
                Layout.fillWidth: true
                font.pixelSize: 12
                opacity: 0.7
                text: {
                    if (Updater.bytesTotal > 0) {
                        var mbDone  = (Updater.bytesReceived / (1024 * 1024)).toFixed(1)
                        var mbTotal = (Updater.bytesTotal    / (1024 * 1024)).toFixed(1)
                        return qsTr("%1 / %2 MB").arg(mbDone).arg(mbTotal)
                    }
                    return qsTr("Connecting…")
                }
            }
        }

        // 失敗訊息
        Label {
            visible: dialog.mode === "failed"
            Layout.fillWidth: true
            Layout.maximumWidth: 480
            wrapMode: Text.Wrap
            color: "#ff7070"
            textFormat: Text.PlainText  // §REVIEW-1111（第二輪）：錯誤訊息裡有伺服器回的字串
            text: dialog.errorMessage
        }

        Label {
            visible: dialog.mode === "failed"
            Layout.fillWidth: true
            Layout.maximumWidth: 480
            wrapMode: Text.Wrap
            font.pixelSize: 12
            opacity: 0.7
            text: qsTr("Click 'Open release page' to download manually.")
        }
    }

    footer: Item {
        implicitHeight: 56

        RowLayout {
            anchors.right: parent.right
            anchors.rightMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8

            // confirm mode: Yes / No
            Button {
                id: btnYes
                Keys.onUpPressed:   dialog.scrollNotes(-0.15)
                Keys.onDownPressed: dialog.scrollNotes(0.15)
                visible: dialog.mode === "confirm"
                flat: true
                text: qsTr("Yes")
                onClicked: {
                    dialog.mode = "downloading"
                    Updater.startUpdate(dialog.newVersion)
                }
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed:  clicked()
                Keys.onLeftPressed:   btnNo.forceActiveFocus(Qt.TabFocus)
            }
            Button {
                id: btnNo
                Keys.onUpPressed:   dialog.scrollNotes(-0.15)
                Keys.onDownPressed: dialog.scrollNotes(0.15)
                visible: dialog.mode === "confirm"
                flat: true
                text: qsTr("No")
                onClicked: dialog.close()
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed:  clicked()
                Keys.onRightPressed:  btnYes.forceActiveFocus(Qt.TabFocus)
            }

            // downloading mode: Cancel
            Button {
                id: btnCancel
                visible: dialog.mode === "downloading"
                flat: true
                text: qsTr("Cancel")
                onClicked: Updater.cancel()
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed:  clicked()
            }

            // failed / notify mode: Open release page / Close
            Button {
                id: btnOpen
                Keys.onUpPressed:   dialog.scrollNotes(-0.15)
                Keys.onDownPressed: dialog.scrollNotes(0.15)
                visible: dialog.mode === "failed" || dialog.mode === "notify"
                flat: true
                text: qsTr("Open release page")
                onClicked: {
                    // §REVIEW-1111（第二輪）：網址來自網路回應，只開我們自己的 GitHub 頁面
                    // §REVIEW-1119：只看前綴時，路徑裡的 /../、反斜線或 %2e%2e 會被瀏覽器折到別的 GitHub 專案。
                    // 只放行本專案的 release tag。tag 限版號用得到的字元，且不得含 ..。不符合就開我們自己的 latest。
                    var url = String(dialog.releasePageUrl)
                    var prefix = "https://github.com/finaltwinsen/VipleStream/releases/tag/"
                    var tag = url.indexOf(prefix) === 0 ? url.substring(prefix.length) : ""
                    var tagOk = tag.length > 0 && tag.length <= 200 && tag.indexOf("..") < 0
                    if (tagOk) {
                        for (var i = 0; i < tag.length; i++) {
                            var c = tag.charAt(i)
                            if (!((c >= "0" && c <= "9") || (c >= "A" && c <= "Z") ||
                                  (c >= "a" && c <= "z") || c === "." || c === "_" ||
                                  c === "-" || c === "+")) {
                                tagOk = false
                                break
                            }
                        }
                    }
                    if (tagOk) {
                        Qt.openUrlExternally(url)
                    }
                    else {
                        Qt.openUrlExternally("https://github.com/finaltwinsen/VipleStream/releases/latest")
                    }
                    dialog.close()
                }
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed:  clicked()
                Keys.onLeftPressed:   btnClose.forceActiveFocus(Qt.TabFocus)
            }
            Button {
                id: btnClose
                Keys.onUpPressed:   dialog.scrollNotes(-0.15)
                Keys.onDownPressed: dialog.scrollNotes(0.15)
                visible: dialog.mode === "failed" || dialog.mode === "notify" || dialog.mode === "installer"
                flat: true
                text: qsTr("Close")
                onClicked: dialog.close()
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed:  clicked()
                Keys.onRightPressed:  btnOpen.forceActiveFocus(Qt.TabFocus)
            }
        }
    }

    // Mode 切換時把焦點丟到該模式的第一顆 button，gamepad/keyboard 才能直接按 Enter
    onModeChanged: {
        Qt.callLater(function() {
            if (mode === "confirm")        btnYes.forceActiveFocus(Qt.TabFocus)
            else if (mode === "downloading") btnCancel.forceActiveFocus(Qt.TabFocus)
            else if (mode === "installer") btnClose.forceActiveFocus(Qt.TabFocus)
            else if (mode === "failed" || mode === "notify") btnOpen.forceActiveFocus(Qt.TabFocus)
        })
    }
    onOpened: {
        if (mode === "confirm") btnYes.forceActiveFocus(Qt.TabFocus)
        else if (mode === "notify") btnOpen.forceActiveFocus(Qt.TabFocus)
    }
}
