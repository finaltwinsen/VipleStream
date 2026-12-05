// §SCUT-TOKEN：跟 LogRedactorTest 一樣，gradle 還沒掛 junit，這個檔用 javac＋JUnit 4 直接跑。
package com.limelight.utils;

import org.junit.Assert;
import org.junit.Test;

import java.nio.charset.StandardCharsets;

public class ShortcutTokenTest {
    private static final byte[] SECRET = "0123456789abcdef0123456789abcdef".getBytes(StandardCharsets.UTF_8);
    private static final byte[] OTHER_SECRET = "fedcba9876543210fedcba9876543210".getBytes(StandardCharsets.UTF_8);
    private static final String UUID_A = "0A1B2C3D-0000-4000-8000-00000000000A";
    private static final String UUID_B = "0A1B2C3D-0000-4000-8000-00000000000B";

    @Test
    public void knownVector() {
        // 值由獨立實作算出：
        // python -c "import hmac,hashlib;print(hmac.new(b'Jefe',b'viple-scut-v1\nabc\n7',hashlib.sha256).hexdigest())"
        // 訊息格式一改這個值就會變，已經發出去的捷徑全部要重新確認，所以釘住。
        byte[] jefe = "Jefe".getBytes(StandardCharsets.UTF_8);
        Assert.assertEquals("ae588ea01d441aef9d5fba4b30a104cc3089866098d7a9cac67d59a08dcf9066",
                ShortcutToken.compute(jefe, "abc", "7"));
    }

    @Test
    public void validTokenIsAccepted() {
        String pc = ShortcutToken.compute(SECRET, UUID_A, null);
        String game = ShortcutToken.compute(SECRET, UUID_A, "123");
        Assert.assertNotNull(pc);
        Assert.assertNotNull(game);
        Assert.assertEquals(64, pc.length());
        Assert.assertTrue(ShortcutToken.verify(SECRET, UUID_A, null, pc));
        Assert.assertTrue(ShortcutToken.verify(SECRET, UUID_A, "", pc));
        Assert.assertTrue(ShortcutToken.verify(SECRET, UUID_A, "123", game));
    }

    @Test
    public void missingOrWrongTokenIsRejected() {
        String pc = ShortcutToken.compute(SECRET, UUID_A, null);
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, null));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, ""));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, "00"));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, pc.substring(1) + "0"));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, pc.toUpperCase()));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, pc + "00"));
    }

    @Test
    public void tokenIsBoundToHostAndApp() {
        String pcA = ShortcutToken.compute(SECRET, UUID_A, null);
        String gameA = ShortcutToken.compute(SECRET, UUID_A, "123");

        // 主機捷徑的碼不能拿來開遊戲，遊戲的碼不能換成別的遊戲或別台主機
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, "123", pcA));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, gameA));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, "124", gameA));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, "0", pcA));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, "-1", pcA));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_B, null, pcA));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_B, "123", gameA));
    }

    @Test
    public void tokenIsBoundToInstallSecret() {
        String pc = ShortcutToken.compute(SECRET, UUID_A, null);
        Assert.assertFalse(ShortcutToken.verify(OTHER_SECRET, UUID_A, null, pc));
        Assert.assertNotEquals(pc, ShortcutToken.compute(OTHER_SECRET, UUID_A, null));
    }

    @Test
    public void equivalentSpellingsOfTheSameTargetMatch() {
        // UUID 大小寫、app ID 的寫法不同但指同一個目標：同一個碼
        String game = ShortcutToken.compute(SECRET, UUID_A, "123");
        Assert.assertTrue(ShortcutToken.verify(SECRET, UUID_A.toLowerCase(), "123", game));
        Assert.assertTrue(ShortcutToken.verify(SECRET, UUID_A, "+123", game));
        Assert.assertTrue(ShortcutToken.verify(SECRET, UUID_A, "0123", game));
    }

    @Test
    public void malformedInputNeverVerifies() {
        Assert.assertNull(ShortcutToken.compute(null, UUID_A, null));
        Assert.assertNull(ShortcutToken.compute(new byte[0], UUID_A, null));
        Assert.assertNull(ShortcutToken.compute(SECRET, null, null));
        Assert.assertNull(ShortcutToken.compute(SECRET, "", null));
        Assert.assertNull(ShortcutToken.compute(SECRET, UUID_A, "abc"));
        Assert.assertNull(ShortcutToken.compute(SECRET, UUID_A, "12 "));
        Assert.assertNull(ShortcutToken.compute(SECRET, UUID_A, "99999999999"));
        // UUID 裡夾換行，想讓「主機＋app」拼出跟別的輸入一樣的訊息
        Assert.assertNull(ShortcutToken.compute(SECRET, UUID_A + "\n123", null));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A + "\n123", null,
                ShortcutToken.compute(SECRET, UUID_A, "123")));
        Assert.assertFalse(ShortcutToken.verify(SECRET, null, null, "anything"));
        Assert.assertFalse(ShortcutToken.verify(null, UUID_A, null, "anything"));
    }

    @Test
    public void appIdNormalisationMatchesTheEntryPoint() {
        // 入口用 Integer.parseInt 解析 app ID 再轉回字串來驗；簽的一方不管收到哪種寫法都要得到同一個碼
        String game = ShortcutToken.compute(SECRET, UUID_A, "123");
        Assert.assertEquals(game, ShortcutToken.compute(SECRET, UUID_A, "\uFF11\uFF12\uFF13"));
        Assert.assertEquals(ShortcutToken.compute(SECRET, UUID_A, "0"), ShortcutToken.compute(SECRET, UUID_A, "-0"));
        // 負數 ID 自成一個目標，不會跟正數或「沒有 app」混在一起
        String negative = ShortcutToken.compute(SECRET, UUID_A, "-123");
        Assert.assertNotNull(negative);
        Assert.assertNotEquals(game, negative);
        Assert.assertNotEquals(ShortcutToken.compute(SECRET, UUID_A, null), ShortcutToken.compute(SECRET, UUID_A, "0"));
    }

    @Test
    public void tokenIsComparedExactly() {
        String pc = ShortcutToken.compute(SECRET, UUID_A, null);
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, " " + pc));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, pc + "\n"));
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, pc.substring(0, 32)));
        // 非 ASCII 的碼不可丟例外
        Assert.assertFalse(ShortcutToken.verify(SECRET, UUID_A, null, "\u78BC\u78BC"));
        // 另一個主機 UUID 是這個的前綴加字元時，碼不同（欄位有分隔）
        Assert.assertNotEquals(ShortcutToken.compute(SECRET, "abc", "12"), ShortcutToken.compute(SECRET, "abc1", "2"));
    }

    @Test
    public void hexRoundTrip() {
        byte[] data = new byte[] {0, 1, 0x7f, (byte) 0x80, (byte) 0xff};
        Assert.assertEquals("00017f80ff", ShortcutToken.toHex(data));
        Assert.assertArrayEquals(data, ShortcutToken.fromHex("00017f80ff"));
        Assert.assertArrayEquals(data, ShortcutToken.fromHex("00017F80FF"));
        Assert.assertNull(ShortcutToken.fromHex(null));
        Assert.assertNull(ShortcutToken.fromHex(""));
        Assert.assertNull(ShortcutToken.fromHex("abc"));
        Assert.assertNull(ShortcutToken.fromHex("zz"));
    }
}
