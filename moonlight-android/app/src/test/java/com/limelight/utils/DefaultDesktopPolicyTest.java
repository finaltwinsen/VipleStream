package com.limelight.utils;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import com.limelight.utils.DefaultDesktopPolicy.AppEntry;
import com.limelight.utils.DefaultDesktopPolicy.LaunchKind;

import java.util.Arrays;
import java.util.Collections;
import java.util.List;

import org.junit.Test;

public class DefaultDesktopPolicyTest {
    private static AppEntry manual(String name, int id) {
        return new AppEntry(name, id, "");
    }

    private static AppEntry steam(String name, int id) {
        return new AppEntry(name, id, "steam");
    }

    @Test
    public void settingOffNeverTriesDesktop() {
        assertFalse(DefaultDesktopPolicy.shouldTryDesktop(false, false, true, true));
        assertFalse(DefaultDesktopPolicy.shouldTryDesktop(false, true, true, true));
        assertFalse(DefaultDesktopPolicy.shouldTryDesktop(false, true, false, false));
    }

    @Test
    public void onlinePairedHostTriesDesktop() {
        assertTrue(DefaultDesktopPolicy.shouldTryDesktop(true, false, true, true));
    }

    @Test
    public void offlineOrUnpairedStaysOnOriginalFlow() {
        assertFalse(DefaultDesktopPolicy.shouldTryDesktop(true, false, false, true));
        assertFalse(DefaultDesktopPolicy.shouldTryDesktop(true, false, true, false));
        assertFalse(DefaultDesktopPolicy.shouldTryDesktop(true, false, false, false));
    }

    @Test
    public void newlyPairedTriesDesktopEvenWithStaleState() {
        // 剛配對完狀態被重設成 UNKNOWN、配對狀態還沒跟上，也直接進桌面。
        assertTrue(DefaultDesktopPolicy.shouldTryDesktop(true, true, false, false));
    }

    @Test
    public void manualDesktopWinsOverSameNameSteamGame() {
        List<AppEntry> apps = Arrays.asList(
                steam("Desktop", 10),
                manual("Some Game", 11),
                manual("Desktop", 12));
        assertEquals(2, DefaultDesktopPolicy.findDesktopIndex(apps));
        assertEquals(12, DefaultDesktopPolicy.findDesktop(apps).appId);
    }

    @Test
    public void firstManualDesktopWins() {
        List<AppEntry> apps = Arrays.asList(
                manual("Desktop", 10),
                manual("Desktop", 12));
        assertEquals(0, DefaultDesktopPolicy.findDesktopIndex(apps));
    }

    @Test
    public void sameNameSteamGameIsUsedWhenNoManualDesktop() {
        List<AppEntry> apps = Arrays.asList(
                manual("Some Game", 11),
                steam("Desktop", 10),
                steam("Desktop", 12));
        assertEquals(1, DefaultDesktopPolicy.findDesktopIndex(apps));
    }

    @Test
    public void nullSourceCountsAsManual() {
        List<AppEntry> apps = Arrays.asList(
                steam("Desktop", 10),
                new AppEntry("Desktop", 12, null));
        assertEquals(1, DefaultDesktopPolicy.findDesktopIndex(apps));
    }

    @Test
    public void noDesktopNoMatch() {
        assertEquals(-1, DefaultDesktopPolicy.findDesktopIndex(null));
        assertEquals(-1, DefaultDesktopPolicy.findDesktopIndex(Collections.<AppEntry>emptyList()));
        assertEquals(-1, DefaultDesktopPolicy.findDesktopIndex(
                Arrays.asList(manual("Some Game", 11), steam("Desktopy", 12))));
        assertNull(DefaultDesktopPolicy.findDesktop(
                Arrays.asList(manual("Some Game", 11))));
    }

    @Test
    public void nameMatchIsExactAndCaseSensitive() {
        assertEquals(-1, DefaultDesktopPolicy.findDesktopIndex(
                Arrays.asList(manual("desktop", 10), manual("DESKTOP", 11), manual(" Desktop", 12))));
    }

    @Test
    public void videoShortcutAndUninitializedIdsAreSkipped() {
        List<AppEntry> apps = Arrays.asList(
                manual("Desktop", DefaultDesktopPolicy.VIDEO_SHORTCUT_APP_ID),
                manual("Desktop", 0),
                steam("Desktop", 10));
        assertEquals(2, DefaultDesktopPolicy.findDesktopIndex(apps));
    }

    @Test
    public void nullEntriesAreSkipped() {
        List<AppEntry> apps = Arrays.asList(null, manual("Desktop", 10));
        assertEquals(1, DefaultDesktopPolicy.findDesktopIndex(apps));
    }

    @Test
    public void nothingRunningStarts() {
        assertEquals(LaunchKind.START,
                DefaultDesktopPolicy.decideLaunch(10, 0, false));
    }

    @Test
    public void runningDesktopResumes() {
        assertEquals(LaunchKind.RESUME,
                DefaultDesktopPolicy.decideLaunch(10, 10, false));
    }

    @Test
    public void otherRunningAppAsksBeforeQuit() {
        assertEquals(LaunchKind.CONFIRM_QUIT,
                DefaultDesktopPolicy.decideLaunch(10, 11, false));
    }

    @Test
    public void ownEndingSessionStartsDirectly() {
        // 自己剛結束的那一場還在收尾：不問、也不接續，跟 AppView 點 app 同一條。
        assertEquals(LaunchKind.START,
                DefaultDesktopPolicy.decideLaunch(10, 11, true));
        assertEquals(LaunchKind.START,
                DefaultDesktopPolicy.decideLaunch(10, 10, true));
    }
}
