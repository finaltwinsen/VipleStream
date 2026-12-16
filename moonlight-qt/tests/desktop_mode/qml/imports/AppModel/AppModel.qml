import QtQuick 2.9

// §UI-DESKTOP-MODE 測試用的 AppModel 替身（真的是 C++：app/gui/appmodel.h）。只做 DesktopLaunchSegue.qml 用到的部分。
// initialize() 之後清單是空的（＝主機還沒有快取清單）；測試直接 append() 放 app、改下面的屬性。
ListModel {
    property int runningAppId: 0
    property string runningAppName: ""
    property string ownerUuid: ""
    property string ownerName: ""
    property string localUuid: "this-device"
    property bool ownedByCaller: false

    // 給測試看的紀錄
    property int initializeCalls: 0
    property int quitCalls: 0
    property var sessions: []

    signal computerLost(bool offline)

    // §HOST-ASLEEP：開串流前的確認。hostCheckNeeded＝false 時回 0（不必確認）；否則回編號，由測試發 hostCheckFinished
    property bool hostCheckNeeded: false
    property int hostChecks: 0
    signal hostCheckFinished(int token, bool responding)
    function checkHostResponding() {
        if (!hostCheckNeeded) {
            return 0
        }
        hostChecks++
        return hostChecks
    }

    function initialize(computerManager, computerIndex, showHiddenGames) {
        initializeCalls++
    }

    function appCount() { return count }
    function nameAt(index) { return (index >= 0 && index < count) ? get(index).name : "" }
    function desktopAppIndex() {
        var sameName = -1
        for (var i = 0; i < count; i++) {
            if (get(i).name === "Desktop") {
                if (get(i).source === "") {
                    return i
                }
                if (sameName < 0) {
                    sameName = i
                }
            }
        }
        return sameName
    }
    function indexForAppId(appId) {
        if (appId === 0) {
            return -1
        }
        for (var i = 0; i < count; i++) {
            if (get(i).appid === appId) {
                return i
            }
        }
        return -1
    }
    function appIdAt(index) { return (index >= 0 && index < count) ? get(index).appid : 0 }
    function getRunningAppId() { return runningAppId }
    function getRunningAppName() { return runningAppName }
    function getSessionOwnerUuid() { return ownerUuid }
    function getSessionOwnerName() { return ownerName }
    function isSessionOwnedByCaller() { return ownedByCaller }
    function getLocalUniqueId() { return localUuid }
    function createSessionForApp(appIndex, takeover) {
        var s = {"index": appIndex, "name": nameAt(appIndex), "takeover": takeover === true}
        sessions = sessions.concat([s])
        // 真的回傳 Session*；這裡回傳紀錄本身，測試從下一頁的 props 讀（連線畫面換掉後這個替身會跟著被銷毀）
        return s
    }
    function quitRunningApp() { quitCalls++ }
}
