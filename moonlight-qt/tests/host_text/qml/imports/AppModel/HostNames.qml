pragma Singleton
import QtQuick 2.9

// 測試在建頁面之前填的主機資料，以及送回主機的紀錄
QtObject {
    property int runningAppId: 0
    property string runningAppName: "Game"
    property var steamProfiles: []
    property var switchedTo: []
}
