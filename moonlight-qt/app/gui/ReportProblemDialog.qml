import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Layouts 1.3

import ComputerManager 1.0
import LogDrop 1.0
import ProblemReporter 1.0
import SystemProperties 1.0
import VrLauncher 1.0

// §VIPLE-REPORT：跨桌面／頭盔 VR 介面的「問題回報」對話框。
// - 預設不勾選「附上最近的 log」，只有單次明確同意後才呼叫 LogDrop.uploadNow("")（不動常駐同意設定）
// - 上傳失敗時仍照樣產生／開啟 issue 並註明失敗原因
// - VR 介面（window.vrShell）或無瀏覽器環境顯示離線 QR code（網址過長自動精簡為版本＋log 代碼）與「複製網址」
NavigableDialog {
    id: reportDialog

    property bool vrMode: (typeof window !== "undefined" && window.vrShell === true) || VrLauncher.available
    property bool browserAvailable: SystemProperties.hasBrowser && !(typeof window !== "undefined" && window.vrShell === true)

    property bool uploading: false
    property bool uploadAttempted: false
    property string uploadCode: ""
    property string uploadError: ""
    property string statusText: ""
    property bool copiedNotice: false
    property bool openBrowserAfterUpload: false

    property string currentBrowserUrl: ""
    property string currentQrUrl: ""
    property bool currentQrCompact: false
    property string currentPreview: ""

    title: qsTr("Report a problem")
    modal: true
    closePolicy: uploading ? Popup.NoAutoClose : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)

    function openDialog() {
        // 先清快取：下面清空輸入框會觸發 refreshPreview，從這裡起到關閉都用同一份 GPU／OS／主機名稱
        ProblemReporter.resetDiagnosticsCache()
        titleInput.text = ""
        descInput.text = ""
        // 每次開啟預設必為不勾選，不沿用上次狀態，也不更動常駐設定
        attachLogCheck.checked = false
        uploading = false
        uploadAttempted = false
        uploadCode = ""
        uploadError = ""
        statusText = ""
        copiedNotice = false
        openBrowserAfterUpload = false
        refreshPreview()
        ProblemReporter.logAction("dialog opened vr=" + (vrMode ? "1" : "0"))
        open()
    }

    function refreshPreview() {
        var srvVer = ComputerManager.firstOnlineVipleServerVersion()
        var res = ProblemReporter.prepareIssueUrls(
                    titleInput.text,
                    descInput.text,
                    vrMode || VrLauncher.vrMode || VrLauncher.shellActive,
                    srvVer,
                    uploadCode,
                    uploadAttempted,
                    uploadError)
        currentBrowserUrl = res.browserUrl || ""
        currentQrUrl = res.qrUrl || ""
        currentQrCompact = res.qrCompact === true
        currentPreview = res.previewText || ""
    }

    function submitReport() {
        if (uploading) {
            return
        }
        // §VIPLE-REPORT-ABUSE：描述太短先擋下（issue form 也要求必填），避免空回報。
        if (descInput.text.trim().length < 10) {
            statusText = qsTr("Please describe the problem first (at least 10 characters).")
            ProblemReporter.logAction("blocked short description")
            return
        }
        var needsUpload = attachLogCheck.checked && uploadCode === "" && !uploadAttempted
        // 開啟 issue 頁與附 log 上傳各自冷卻；被擋時明確顯示剩餘秒數，不靜默失敗。
        var gate = ProblemReporter.checkRateLimit(needsUpload ? "upload" : "open", true)
        if (!gate.allowed) {
            statusText = qsTr("Report limit reached. Try again in %1 seconds.").arg(gate.retryAfterSeconds)
            ProblemReporter.logAction("blocked rate limit kind=" + (needsUpload ? "upload" : "open"))
            return
        }
        refreshPreview()
        if (needsUpload) {
            uploading = true
            uploadAttempted = true
            uploadError = ""
            statusText = qsTr("Uploading recent log...")
            openBrowserAfterUpload = browserAvailable
            ProblemReporter.logAction("upload requested")
            LogDrop.uploadNow("")
            return
        }
        if (browserAvailable) {
            ProblemReporter.openIssueUrl(currentBrowserUrl)
            close()
        }
        else {
            ProblemReporter.logAction("qr ready compact=" + (currentQrCompact ? "1" : "0"))
        }
    }

    onOpened: {
        titleInput.forceActiveFocus(Qt.TabFocus)
    }

    Connections {
        target: LogDrop

        function onUploadFinished(ok, code, error) {
            if (!reportDialog.uploading) {
                return
            }
            reportDialog.uploading = false
            if (ok && code !== "") {
                reportDialog.uploadCode = code
                reportDialog.uploadError = ""
                reportDialog.statusText = qsTr("Log uploaded (code: %1)").arg(code)
                ProblemReporter.logAction("upload ok code=" + code)
            }
            else {
                reportDialog.uploadCode = ""
                reportDialog.uploadError = error || "error"
                reportDialog.statusText = qsTr("Couldn't upload log (%1). You can still report the issue.").arg(reportDialog.uploadError)
                ProblemReporter.logAction("upload failed error=" + reportDialog.uploadError)
            }
            reportDialog.refreshPreview()
            if (reportDialog.openBrowserAfterUpload) {
                reportDialog.openBrowserAfterUpload = false
                ProblemReporter.openIssueUrl(reportDialog.currentBrowserUrl)
                reportDialog.close()
            }
        }
    }

    ColumnLayout {
        spacing: 10
        width: 560

        TextField {
            id: titleInput
            Layout.fillWidth: true
            enabled: !reportDialog.uploading
            placeholderText: qsTr("Short summary (optional)")
            onTextChanged: reportDialog.refreshPreview()
            Keys.onDownPressed: descInput.forceActiveFocus(Qt.TabFocus)
        }

        ScrollView {
            Layout.fillWidth: true
            Layout.preferredHeight: 84
            clip: true

            TextArea {
                id: descInput
                width: parent.width
                enabled: !reportDialog.uploading
                wrapMode: TextArea.Wrap
                placeholderText: qsTr("What happened? Steps to reproduce (at least 10 characters)")
                onTextChanged: reportDialog.refreshPreview()
            }
        }

        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            font.pointSize: 9
            opacity: 0.78
            text: qsTr("Included automatically: platform, version, OS, GPU, stream settings, locale. No IP addresses, hostnames, usernames, or account details are included.")
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: reportDialog.browserAvailable ? 120 : 88
            color: "#141711"
            border.color: "#2E3427"
            border.width: 1
            radius: 4

            ScrollView {
                anchors.fill: parent
                anchors.margins: 8
                clip: true

                TextEdit {
                    width: parent.width
                    readOnly: true
                    selectByMouse: !reportDialog.vrMode
                    textFormat: TextEdit.PlainText
                    wrapMode: TextEdit.Wrap
                    font.family: "IBM Plex Mono"
                    font.pointSize: 9
                    color: "#D8DDC9"
                    text: reportDialog.currentPreview
                }
            }
        }

        CheckBox {
            id: attachLogCheck
            Layout.fillWidth: true
            enabled: !reportDialog.uploading
            checked: false
            text: qsTr("Attach recent log (anonymous upload for this report only)")
            onCheckedChanged: {
                if (!checked) {
                    reportDialog.uploadAttempted = false
                    reportDialog.uploadCode = ""
                    reportDialog.uploadError = ""
                    reportDialog.statusText = ""
                }
                reportDialog.refreshPreview()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            visible: reportDialog.uploading || reportDialog.statusText !== ""
            spacing: 8

            BusyIndicator {
                visible: reportDialog.uploading
                // §REVIEW-1215 R051：不修——Material 的 BusyIndicator 停轉就整個透明，頭盔介面會完全沒有進行中的指示
                running: reportDialog.uploading
                Layout.preferredWidth: 24
                Layout.preferredHeight: 24
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                // §REVIEW-1215 R051：statusText 含上傳端點回傳的 code／error，不可用預設 AutoText 解析 HTML
                textFormat: Text.PlainText
                font.pointSize: 10
                color: reportDialog.uploadError !== "" ? "#FFB74D" : "#D4FF3A"
                text: reportDialog.statusText
            }
        }

        // VR 介面或無瀏覽器環境：離線 QR code（永遠白底留白邊方便手機掃描）
        ColumnLayout {
            Layout.fillWidth: true
            visible: !reportDialog.browserAvailable && reportDialog.currentQrUrl !== ""
            spacing: 6

            RowLayout {
                Layout.fillWidth: true
                spacing: 14

                Rectangle {
                    color: "#FFFFFF"
                    radius: 6
                    Layout.preferredWidth: 168
                    Layout.preferredHeight: 168

                    Image {
                        id: qrImage
                        anchors.fill: parent
                        anchors.margins: 6
                        fillMode: Image.PreserveAspectFit
                        smooth: false
                        cache: false
                        source: reportDialog.visible && !reportDialog.browserAvailable
                                ? ProblemReporter.qrImageSource(reportDialog.currentQrUrl)
                                : ""
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        font.pointSize: 10
                        text: qsTr("Scan this QR code with your phone to open the pre-filled GitHub issue page, or use Copy URL.")
                    }

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        visible: reportDialog.currentQrCompact
                        font.pointSize: 9
                        color: "#D4FF3A"
                        text: qsTr("QR code uses a compact summary (version + log code) due to URL length limits. Use Copy URL for full details.")
                    }

                    Label {
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        visible: reportDialog.copiedNotice
                        font.pointSize: 10
                        color: "#D4FF3A"
                        text: qsTr("URL copied to clipboard.")
                    }
                }
            }
        }
    }

    footer: DialogButtonBox {
        Button {
            id: copyUrlButton
            flat: true
            enabled: !reportDialog.uploading && reportDialog.currentBrowserUrl !== ""
            text: reportDialog.copiedNotice ? qsTr("Copied!") : qsTr("Copy URL")
            DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: {
                ProblemReporter.copyToClipboard(reportDialog.currentBrowserUrl)
                reportDialog.copiedNotice = true
                copyResetTimer.restart()
            }
        }

        Button {
            id: cancelButton
            flat: true
            enabled: !reportDialog.uploading
            text: qsTr("Close")
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: reportDialog.close()
        }

        Button {
            id: primaryActionButton
            flat: true
            enabled: !reportDialog.uploading
            visible: reportDialog.browserAvailable || (attachLogCheck.checked && reportDialog.uploadCode === "" && !reportDialog.uploadAttempted)
            text: reportDialog.browserAvailable
                  ? (attachLogCheck.checked && reportDialog.uploadCode === "" && !reportDialog.uploadAttempted
                     ? qsTr("Upload log & open GitHub")
                     : qsTr("Open GitHub Issue"))
                  : qsTr("Upload log & refresh QR")
            // 使用 ActionRole 避免 DialogButtonBox 觸發 accepted() 自動關閉對話框，
            // 改由 submitReport() / onUploadFinished 依 VR 或瀏覽器模式決定何時關閉。
            DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
            Keys.onReturnPressed: clicked()
            Keys.onEnterPressed: clicked()
            onClicked: reportDialog.submitReport()
        }
    }

    Timer {
        id: copyResetTimer
        interval: 2500
        onTriggered: reportDialog.copiedNotice = false
    }
}
