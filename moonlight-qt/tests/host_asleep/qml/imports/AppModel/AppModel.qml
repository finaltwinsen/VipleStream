import QtQuick 2.9

import ComputerManager 1.0

ListModel {
    id: model
    property int runningAppId: 0
    property int directLaunchIndex: -1

    // §APP-FILTER：過濾狀態（項目只有 2 個，過濾列 filterBarVisible 是假）
    property string filterTab: "all"
    property string filterText: ""
    property var filterTabs: ["all"]
    property bool filterBarVisible: false
    property int shownCount: 2
    property int totalCount: 2
    property bool filterActive: false
    property bool vrAvailable: false

    signal filterChanged()
    signal computerLost(bool offline)
    signal hostCheckFinished(int token, bool responding)
    signal peerIsVipleChanged()
    signal steamSwitchProgress(string state, string message)

    property Connections link: Connections {
        target: ComputerManager
        function onComputerStateChanged() {
            if (!ComputerManager.online || !ComputerManager.paired) {
                model.computerLost(!ComputerManager.online)
            }
        }
        function onHostCheckFinished(token, responding) { model.hostCheckFinished(token, responding) }
    }

    function initialize(cm, index, showHidden, vrOnly, unified, video) {
        append({"name": "Desktop", "appid": 1, "source": "", "running": false, "boxart": "", "hidden": false, "directLaunch": false,
                "appCollectorGame": false, "isVr": false, "vrKind": "flat", "videoShortcut": false})
        append({"name": "Game", "appid": 2, "source": "steam", "running": false, "boxart": "", "hidden": false, "directLaunch": false,
                "appCollectorGame": false, "isVr": false, "vrKind": "flat", "videoShortcut": false})
    }
    function hostUuid() { return "uuid-1" }
    function hostLostState() { return !ComputerManager.online ? 1 : (ComputerManager.paired ? 0 : 2) }
    function checkHostResponding() { return ComputerManager.hostCheckNeeded ? ++ComputerManager.hostChecks : 0 }
    function vrLaunchTarget() {
        return {"address": "192.0.2.1:47989", "host": "192.0.2.1", "port": 47989, "uuid": "uuid-1", "name": "Host"}
    }
    function vrUnavailableReason() { return "" }
    function indexForAppId(id) {
        for (var i = 0; i < count; i++) {
            if (get(i).appid === id) {
                return i
            }
        }
        return -1
    }
    function appIdAt(i) { return get(i).appid }
    function setFilter(tab, text) {
        filterTab = tab
        filterText = text
        filterActive = tab !== "all" || text !== ""
        filterChanged()
    }
    function clearFilter() { setFilter("all", "") }
    function applyRememberedTab() {}
    function nameAt(i) { return i >= 0 && i < count ? get(i).name : "" }
    function featuredAppIndex() { return 0 }
    function getDirectLaunchAppIndex() { return directLaunchIndex }
    function getRunningAppId() { return runningAppId }
    function getRunningAppName() { return "" }
    function getSessionOwnerUuid() { return "" }
    function getSessionOwnerName() { return "" }
    function isSessionOwnedByCaller() { return true }
    function getLocalUniqueId() { return "" }
    function peerSupportsSteamProfiles() { return false }
    function noteRunningMode(id, vr) {}
    function notedRunningMode(id) { return -1 }
}
