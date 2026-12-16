pragma Singleton
import QtQuick 2.9

import ComputerManager 1.0

QtObject {
    property bool opBusy: false
    signal webSearchFinished(var results, string error)
    signal webUpdateFinished(bool ok, string message)
    signal hostBrowseFinished(int requestId, var entries, string error)
    signal opProgress(real done, real total)
    signal opFinished(string error)

    function mediaPermissionGranted() { return true }
    function requestMediaPermission() {}
    function roots() { return [] }
    function listDir(path) { return [] }
    function parentDir(path) { return "" }
    function localWritable(path) { return false }
    function hosts(cm) { return ComputerManager.paired ? [{"uuid": "uuid-1", "name": "Host", "online": ComputerManager.online}] : [] }
    function hostBrowse(cm, host, root, path, id) {}
    function hostThumbId(cm, host, root, path, stamp) { return "" }
    function isUrl(text) { return false }
    function webVersion() { return "" }
}
