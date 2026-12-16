pragma Singleton
import QtQuick 2.9

// §HOST-ASLEEP 測試用替身。主機的狀態放在這裡（同一台主機給 ComputerModel、AppModel、MediaLibrary 的替身共用）
QtObject {
    property bool online: true
    property bool paired: true
    property bool wakeable: true
    property bool directLaunchDesktop: false
    property string openHost: ""
    property int wakeCalls: 0
    // 開串流前的確認：hostCheckNeeded＝false 時不必確認
    property bool hostCheckNeeded: false
    property int hostChecks: 0

    signal computerAddCompleted(var success, var detectedPortBlocking)
    signal computerStateChanged()
    signal hostCheckFinished(int token, bool responding)

    function setOpenHost(uuid) { openHost = uuid }
    function setState(isOnline, isPaired) {
        online = isOnline
        paired = isPaired
        computerStateChanged()
    }
    // 同 AppModel::hostCheckDone()：沒回應時先標成離線再發結果
    function finishCheck(token, responding) {
        if (!responding) {
            setState(false, paired)
        }
        hostCheckFinished(token, responding)
    }
    function reset() {
        online = true
        paired = true
        wakeable = true
        directLaunchDesktop = false
        openHost = ""
        wakeCalls = 0
        hostCheckNeeded = false
        hostChecks = 0
    }
}
