import QtQuick 2.9

import ComputerManager 1.0

// 一台主機 "Host"（uuid-1）
ListModel {
    signal pairingCompleted(var error, int token)
    signal connectionTestCompleted(int result, string blockedPorts)

    function initialize(cm) {
        append({"name": "Host", "uuid": "uuid-1", "online": true, "paired": true, "wakeable": true, "statusUnknown": false,
                "serverSupported": true, "busy": false, "isVipleStreamPeer": true, "directLaunchDesktop": false, "details": "",
                "serverVersion": "", "multiLink": false, "certMismatch": false})
    }
    function hostState(uuid) {
        if (uuid !== "uuid-1") {
            return {"found": false}
        }
        return {"found": true, "index": 0, "managerIndex": 0, "name": "Host", "online": ComputerManager.online,
                "statusUnknown": false, "certMismatch": false, "paired": ComputerManager.paired, "wakeable": ComputerManager.wakeable,
                "serverSupported": true, "directLaunchDesktop": ComputerManager.directLaunchDesktop, "appListCount": 2}
    }
    function managerIndex(i) { return i }
    function indexForUuid(uuid) { return uuid === "uuid-1" ? 0 : -1 }
    function featuredComputerIndex() { return 0 }
    function nameAt(i) { return "Host" }
    function wakeComputer(i) { ComputerManager.wakeCalls++ }
}
