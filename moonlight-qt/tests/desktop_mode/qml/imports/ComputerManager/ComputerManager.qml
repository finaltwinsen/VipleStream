pragma Singleton
import QtQuick 2.9

// §UI-DESKTOP-MODE 測試用的 ComputerManager 替身：DesktopLaunchSegue 只把它傳給 AppModel.initialize()
QtObject {
    signal quitAppCompleted(var error)
}
