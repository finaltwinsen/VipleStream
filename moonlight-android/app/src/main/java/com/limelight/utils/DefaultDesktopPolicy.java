package com.limelight.utils;

import java.util.List;

/**
 * 「預設桌面模式」的純邏輯：點主機時該不該直接進桌面、要挑哪一個 app、啟動前要不要先問。
 *
 * <p>不碰 Android 類別，規則對齊桌面版 {@code AppModel::desktopAppIndex()} 找 Desktop 的方式
 * 與 DesktopLaunchSegue 的決策：手寫的 Desktop（source 是空的）優先，同名自動匯入的只在
 * 沒有手寫時才用；主機上有別的 app 在跑時先問，正在跑的就是 Desktop 時直接接續。</p>
 */
public final class DefaultDesktopPolicy {
    public static final String DESKTOP_APP_NAME = "Desktop";

    // 桌面版融合清單的 Video 捷徑 id（appmodel.h 的 kVideoShortcutId）。Android 的清單不會有
    // 這一項，仍照桌面版排除，避免同名項目被當成 Desktop。
    public static final int VIDEO_SHORTCUT_APP_ID = -2100000001;

    private DefaultDesktopPolicy() {
    }

    /** 清單裡一項 app 的最小資料。policy 只需要這三項，不必碰 NvApp。 */
    public static final class AppEntry {
        public final String name;
        public final int appId;
        public final String source;

        public AppEntry(String name, int appId, String source) {
            this.name = name;
            this.appId = appId;
            this.source = source == null ? "" : source;
        }

        /** 手寫的 app（apps.json）：source 是空的。 */
        public boolean isManual() {
            return source.isEmpty();
        }
    }

    public enum LaunchKind {
        /** 直接開始串流 Desktop。 */
        START,
        /** Desktop 已經在跑，直接接續。 */
        RESUME,
        /** 別的 app 在跑，先問使用者要不要結束它。 */
        CONFIRM_QUIT
    }

    /**
     * 點主機（或剛配對完成）時，要不要試著直接進桌面。
     * 設定關著、主機離線或未配對時回 false，呼叫端照原本的流程走。
     */
    public static boolean shouldTryDesktop(boolean settingEnabled, boolean newlyPaired,
                                           boolean online, boolean paired) {
        if (!settingEnabled) {
            return false;
        }
        // 剛配對成功的當下，主機狀態常被重設成 UNKNOWN，配對狀態也要等下一輪輪詢才跟上；
        // 但配對成功本身就是「主機在線且已配對」的證明（同 PcView 的主機過舊提醒）。
        if (newlyPaired) {
            return true;
        }
        return online && paired;
    }

    /** 清單裡 Desktop 的位置；手寫的優先，同名自動匯入的其次。找不到回 -1。 */
    public static int findDesktopIndex(List<AppEntry> apps) {
        if (apps == null) {
            return -1;
        }
        int firstSameName = -1;
        for (int i = 0; i < apps.size(); i++) {
            AppEntry app = apps.get(i);
            if (app == null || app.appId == 0 || app.appId == VIDEO_SHORTCUT_APP_ID) {
                continue;
            }
            if (!DESKTOP_APP_NAME.equals(app.name)) {
                continue;
            }
            // 手寫的 Desktop（source 是空的）優先；同名的 Steam 遊戲只在沒有手寫時才用，
            // 與桌面版 desktopAppIndex() 同一條規則。名稱比對區分大小寫，只認全字 Desktop。
            if (app.isManual()) {
                return i;
            }
            if (firstSameName < 0) {
                firstSameName = i;
            }
        }
        return firstSameName;
    }

    /** 清單裡的 Desktop 本身；找不到回 null。 */
    public static AppEntry findDesktop(List<AppEntry> apps) {
        int index = findDesktopIndex(apps);
        return index < 0 ? null : apps.get(index);
    }

    /**
     * 找到 Desktop 之後怎麼啟動。{@code desktopAppId} 來路必須是 {@link #findDesktop} 的結果。
     * 自己剛結束的那一場（runningIsOwnEndingSession）主機還回報它在跑，但那是收尾中：
     * 跟 AppView 一樣直接開始，不問也不接續。
     */
    public static LaunchKind decideLaunch(int desktopAppId, int runningAppId,
                                          boolean runningIsOwnEndingSession) {
        if (runningAppId == 0 || runningIsOwnEndingSession) {
            return LaunchKind.START;
        }
        if (runningAppId == desktopAppId) {
            return LaunchKind.RESUME;
        }
        return LaunchKind.CONFIRM_QUIT;
    }
}
