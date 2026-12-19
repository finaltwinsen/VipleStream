package com.limelight.preferences;

/** §SETTINGS-SCROLL：重建清單前後要對齊哪一列。純計算，不碰 Android，給 JVM 單元測試直接跑。 */
final class ListScrollPolicy {
    private ListScrollPolicy() {
    }

    /**
     * 記哪一列：用方向鍵或手把操作時記選取的那一列（還原後焦點要留在上面），否則記畫面上第一列。
     * 選取的那一列不在畫面上時沒有座標可記，也用第一列。
     */
    static int anchorPosition(int firstVisible, int visibleCount, int selected) {
        if (selected >= firstVisible && selected < firstVisible + visibleCount) {
            return selected;
        }
        return firstVisible;
    }

    /** 還原到哪一列；-1＝不必還原。重建後項目可能變少（換顯示器），夾在最後一列。 */
    static int restorePosition(int saved, int count) {
        if (saved < 0 || count <= 0) {
            return -1;
        }
        return Math.min(saved, count - 1);
    }
}
