package com.limelight.transfer;

/**
 * §XFER-STORAGE：API 28 以下下載到公共 Downloads 要 WRITE_EXTERNAL_STORAGE；
 * 依 SDK、目前授權與是否拒絕過決定這次存哪裡（純邏輯，不碰 Android API）。
 */
final class DownloadStoragePolicy {
    /** API 29 起 MediaStore Downloads 不需要 WRITE_EXTERNAL_STORAGE。 */
    static final int PUBLIC_DOWNLOADS_FROM_API = 29;

    enum Destination {
        PUBLIC_DOWNLOADS,
        REQUEST_PERMISSION,
        APP_EXTERNAL_FILES
    }

    enum PermissionOutcome {
        GRANTED,
        DENIED,
        UNAVAILABLE
    }

    private DownloadStoragePolicy() {}

    /**
     * 第一次要存檔前的判斷：API 29+ 一律公共 Downloads；API 28 以下已授權就公共 Downloads，
     * 拒絕過就不要再問、直接用 App 自己的外部資料夾，從未問過才要求權限。
     */
    static Destination beforeSave(int sdkInt, boolean permissionGranted, boolean deniedBefore) {
        if (sdkInt >= PUBLIC_DOWNLOADS_FROM_API || permissionGranted) {
            return Destination.PUBLIC_DOWNLOADS;
        }
        return deniedBefore ? Destination.APP_EXTERNAL_FILES : Destination.REQUEST_PERMISSION;
    }

    /** 系統權限框的結果：只有明確授權才寫公共 Downloads，其餘（拒絕／無法要求）都改存 App 資料夾。 */
    static Destination afterPermissionRequest(PermissionOutcome outcome) {
        return outcome == PermissionOutcome.GRANTED
                ? Destination.PUBLIC_DOWNLOADS
                : Destination.APP_EXTERNAL_FILES;
    }

    /** 只有使用者真的拒絕（或「不再詢問」）才記下來，之後不再彈框。 */
    static boolean rememberDenial(PermissionOutcome outcome) {
        return outcome == PermissionOutcome.DENIED;
    }

    /** 檔案系統的檔名上限是 255 位元組（中文一個字 3 位元組），留一點餘裕。 */
    static final int MAX_NAME_BYTES = 240;

    /** 同名檔已存在時的第 n 個名字：n=0 是原名，之後是「名稱 (n).副檔名」；太長時截短主檔名、盡量保留副檔名。 */
    static String numberedName(String name, int n) {
        String suffix = n <= 0 ? "" : " (" + n + ")";
        String stem = name;
        String tail = suffix;
        int dot = name.lastIndexOf('.');
        if (dot > 0) {
            String ext = name.substring(dot);
            String prefix = name.substring(0, dot);
            int firstCharBytes = utf8Bytes(prefix.substring(0, prefix.offsetByCodePoints(0, 1)));
            if (utf8Bytes(suffix) + utf8Bytes(ext) + firstCharBytes <= MAX_NAME_BYTES) {
                stem = prefix;
                tail = suffix + ext;
            }
        }
        int end = stem.length();
        while (end > 0 && utf8Bytes(stem.substring(0, end) + tail) > MAX_NAME_BYTES) {
            end = stem.offsetByCodePoints(end, -1);
        }
        return stem.substring(0, end) + tail;
    }

    private static int utf8Bytes(String s) {
        return s.getBytes(java.nio.charset.StandardCharsets.UTF_8).length;
    }
}
