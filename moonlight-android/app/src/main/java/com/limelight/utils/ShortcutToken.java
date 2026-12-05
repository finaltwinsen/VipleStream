package com.limelight.utils;

import android.content.Context;
import android.content.SharedPreferences;

import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.Locale;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

/**
 * §SCUT-TOKEN：捷徑入口（ShortcutTrampoline）對所有 App 匯出，啟動器與電視首頁要能叫它。
 * 沒有任何憑據的話，別的 App 只要知道主機的 UUID 就能叫它喚醒主機、開遊戲。
 *
 * 我們自己建立的捷徑都帶一個碼：HMAC-SHA256(這次安裝的隨機金鑰, 主機 UUID＋app ID)。
 * 金鑰只存在 App 私有的設定檔；每個捷徑的碼不同，某一個捷徑的內容被看到也開不了別的目標。
 * 入口驗不過（沒有碼的舊捷徑、別的 App 自己組的 intent）就先問使用者。
 *
 * compute／verify 不碰 Android API，單元測試直接跑。
 */
public final class ShortcutToken {
    // 捷徑 intent 裡放碼的 extra 名稱
    public static final String EXTRA = "ScutToken";

    private static final String PREFS_NAME = "ShortcutToken";
    private static final String PREF_SECRET = "secret";
    private static final int SECRET_BYTES = 32;
    // 訊息格式改版時換掉這個前綴，舊碼就全部失效（會走確認再補發）
    private static final String DOMAIN = "viple-scut-v1";

    private static final Object secretLock = new Object();
    private static byte[] cachedSecret;

    private ShortcutToken() {}

    /**
     * appId 是 null 或空字串＝只開主機的 app 清單；否則要是十進位整數字串。
     * 參數不合法時回 null（呼叫端當成沒有碼）。
     */
    static String compute(byte[] secret, String uuid, String appId) {
        // UUID 不含換行：欄位之間用換行分隔，就不會有兩組不同的輸入拼出同一個訊息
        if (secret == null || secret.length == 0 || uuid == null || uuid.isEmpty() || uuid.indexOf('\n') >= 0) {
            return null;
        }

        String normalizedAppId = "";
        if (appId != null && !appId.isEmpty()) {
            try {
                // "+5"、"05" 跟 "5" 是同一個 app：正規化後才簽
                normalizedAppId = Integer.toString(Integer.parseInt(appId));
            } catch (NumberFormatException e) {
                return null;
            }
        }

        String message = DOMAIN + "\n" + uuid.toLowerCase(Locale.ROOT) + "\n" + normalizedAppId;

        try {
            Mac mac = Mac.getInstance("HmacSHA256");
            mac.init(new SecretKeySpec(secret, "HmacSHA256"));
            return toHex(mac.doFinal(message.getBytes(StandardCharsets.UTF_8)));
        } catch (GeneralSecurityException e) {
            return null;
        }
    }

    static boolean verify(byte[] secret, String uuid, String appId, String token) {
        if (token == null || token.isEmpty()) {
            return false;
        }
        String expected = compute(secret, uuid, appId);
        if (expected == null) {
            return false;
        }
        // 比對時間不隨內容變
        return MessageDigest.isEqual(expected.getBytes(StandardCharsets.UTF_8),
                token.getBytes(StandardCharsets.UTF_8));
    }

    static String toHex(byte[] data) {
        final char[] digits = "0123456789abcdef".toCharArray();
        char[] out = new char[data.length * 2];
        for (int i = 0; i < data.length; i++) {
            out[i * 2] = digits[(data[i] >> 4) & 0xf];
            out[i * 2 + 1] = digits[data[i] & 0xf];
        }
        return new String(out);
    }

    static byte[] fromHex(String hex) {
        if (hex == null || hex.isEmpty() || (hex.length() & 1) != 0) {
            return null;
        }
        byte[] out = new byte[hex.length() / 2];
        for (int i = 0; i < out.length; i++) {
            int hi = Character.digit(hex.charAt(i * 2), 16);
            int lo = Character.digit(hex.charAt(i * 2 + 1), 16);
            if (hi < 0 || lo < 0) {
                return null;
            }
            out[i] = (byte) ((hi << 4) | lo);
        }
        return out;
    }

    private static byte[] getSecret(Context context) {
        synchronized (secretLock) {
            if (cachedSecret != null) {
                return cachedSecret;
            }

            SharedPreferences prefs = context.getApplicationContext()
                    .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            byte[] secret = fromHex(prefs.getString(PREF_SECRET, null));
            if (secret == null || secret.length != SECRET_BYTES) {
                secret = new byte[SECRET_BYTES];
                new SecureRandom().nextBytes(secret);
                // commit：要先確定寫進去才發出帶碼的捷徑，否則行程被砍後捷徑全部驗不過
                if (!prefs.edit().putString(PREF_SECRET, toHex(secret)).commit()) {
                    // 寫不進去：這個行程內照用，下次啟動會重新產生（舊捷徑走確認再補發）
                    android.util.Log.w("ShortcutToken", "[VIPLE-SCUT] could not persist the shortcut secret");
                }
            }
            cachedSecret = secret;
            return secret;
        }
    }

    /** 給捷徑 intent 用的碼；appId 為 null＝主機捷徑。 */
    public static String forShortcut(Context context, String uuid, String appId) {
        return compute(getSecret(context), uuid, appId);
    }

    public static boolean isValid(Context context, String uuid, String appId, String token) {
        if (token == null || token.isEmpty()) {
            // 沒有碼就不必為了驗證去產生金鑰
            return false;
        }
        return verify(getSecret(context), uuid, appId, token);
    }
}
