// §XFER-STORAGE：DownloadStoragePolicy 的單元測試（純邏輯，在開發機跑）。
package com.limelight.transfer;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class DownloadStoragePolicyTest {
    @Test
    public void api29AndAboveAlwaysUsePublicDownloads() {
        for (int sdk = 29; sdk <= 34; sdk++) {
            assertEquals(DownloadStoragePolicy.Destination.PUBLIC_DOWNLOADS,
                    DownloadStoragePolicy.beforeSave(sdk, false, false));
            assertEquals(DownloadStoragePolicy.Destination.PUBLIC_DOWNLOADS,
                    DownloadStoragePolicy.beforeSave(sdk, false, true));
            assertEquals(DownloadStoragePolicy.Destination.PUBLIC_DOWNLOADS,
                    DownloadStoragePolicy.beforeSave(sdk, true, true));
        }
    }

    @Test
    public void api28AndBelowWithoutPermissionAsksOnlyUntilDenied() {
        for (int sdk = 26; sdk <= 28; sdk++) {
            assertEquals(DownloadStoragePolicy.Destination.REQUEST_PERMISSION,
                    DownloadStoragePolicy.beforeSave(sdk, false, false));
            assertEquals(DownloadStoragePolicy.Destination.APP_EXTERNAL_FILES,
                    DownloadStoragePolicy.beforeSave(sdk, false, true));
        }
    }

    @Test
    public void grantedPermissionKeepsPublicDownloadsEvenAfterEarlierDenial() {
        for (int sdk = 26; sdk <= 28; sdk++) {
            assertEquals(DownloadStoragePolicy.Destination.PUBLIC_DOWNLOADS,
                    DownloadStoragePolicy.beforeSave(sdk, true, false));
            assertEquals(DownloadStoragePolicy.Destination.PUBLIC_DOWNLOADS,
                    DownloadStoragePolicy.beforeSave(sdk, true, true));
        }
    }

    @Test
    public void permissionDialogOutcomeChoosesStorage() {
        assertEquals(DownloadStoragePolicy.Destination.PUBLIC_DOWNLOADS,
                DownloadStoragePolicy.afterPermissionRequest(DownloadStoragePolicy.PermissionOutcome.GRANTED));
        assertEquals(DownloadStoragePolicy.Destination.APP_EXTERNAL_FILES,
                DownloadStoragePolicy.afterPermissionRequest(DownloadStoragePolicy.PermissionOutcome.DENIED));
        assertEquals(DownloadStoragePolicy.Destination.APP_EXTERNAL_FILES,
                DownloadStoragePolicy.afterPermissionRequest(DownloadStoragePolicy.PermissionOutcome.UNAVAILABLE));
    }

    @Test
    public void onlyRealDenialIsRemembered() {
        assertTrue(DownloadStoragePolicy.rememberDenial(DownloadStoragePolicy.PermissionOutcome.DENIED));
        assertFalse(DownloadStoragePolicy.rememberDenial(DownloadStoragePolicy.PermissionOutcome.GRANTED));
        assertFalse(DownloadStoragePolicy.rememberDenial(DownloadStoragePolicy.PermissionOutcome.UNAVAILABLE));
    }

    @Test
    public void numberedNameKeepsTheExtension() {
        assertEquals("a.zip", DownloadStoragePolicy.numberedName("a.zip", 0));
        assertEquals("a (2).zip", DownloadStoragePolicy.numberedName("a.zip", 2));
        assertEquals("README (1)", DownloadStoragePolicy.numberedName("README", 1));
        assertEquals(".env (1)", DownloadStoragePolicy.numberedName(".env", 1));
    }

    @Test
    public void longNamesAreTrimmedButKeepTheExtension() {
        StringBuilder zh = new StringBuilder();
        for (int i = 0; i < 120; i++) zh.append('\u5f71');
        String name = DownloadStoragePolicy.numberedName(zh + ".mp4", 12);
        assertTrue(name.endsWith(" (12).mp4"));
        assertTrue(name.getBytes(java.nio.charset.StandardCharsets.UTF_8).length <= DownloadStoragePolicy.MAX_NAME_BYTES);
        assertTrue(DownloadStoragePolicy.numberedName(zh + ".mp4", 0).endsWith(".mp4"));
    }

    @Test
    public void overlongExtensionIsStillTrimmedToTheByteLimit() {
        StringBuilder ext = new StringBuilder("a.");
        for (int i = 0; i < 250; i++) ext.append('x');
        String original = DownloadStoragePolicy.numberedName(ext.toString(), 0);
        String numbered = DownloadStoragePolicy.numberedName(ext.toString(), 1);
        assertTrue(original.getBytes(java.nio.charset.StandardCharsets.UTF_8).length <= DownloadStoragePolicy.MAX_NAME_BYTES);
        assertTrue(numbered.getBytes(java.nio.charset.StandardCharsets.UTF_8).length <= DownloadStoragePolicy.MAX_NAME_BYTES);
        assertTrue(numbered.endsWith(" (1)"));
        assertFalse(numbered.equals(original));
    }
}
