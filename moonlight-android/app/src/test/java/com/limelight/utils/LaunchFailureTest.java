package com.limelight.utils;

import org.junit.Assert;
import org.junit.Test;

/**
 * §LOGFIX-1215 LD-010：LaunchFailure 的 JVM 單元測試。
 * 釘住原因清理、截斷、hint 判斷、log 行格式與裝置名稱遮罩。
 */
public class LaunchFailureTest {
    @Test
    public void nullEmptyAndBlankReturnEmpty() {
        Assert.assertEquals("", LaunchFailure.cleanReason(null));
        Assert.assertEquals("", LaunchFailure.cleanReason(""));
        Assert.assertEquals("", LaunchFailure.cleanReason("   "));
        Assert.assertEquals("", LaunchFailure.cleanReason("\t\r\n  \u3000"));
    }

    @Test
    public void controlWhitespaceCollapsesToSingleSpaces() {
        Assert.assertEquals("a b c", LaunchFailure.cleanReason("a\r\n\t b   c"));
        Assert.assertEquals("Hello world", LaunchFailure.cleanReason("  Hello\n\nworld  "));
    }

    @Test
    public void invisibleAndControlCharactersAreRemoved() {
        Assert.assertEquals("a b c d", LaunchFailure.cleanReason("a\u202Eb\u200Bc\u0000d\u001B"));
        Assert.assertEquals("hello", LaunchFailure.cleanReason("\u202Ehello\u200B"));
    }

    @Test
    public void plainTextMetacharactersArePreserved() {
        String raw = "%s %n <b>x</b> &amp;";
        Assert.assertEquals(raw, LaunchFailure.cleanReason(raw));
        // 中文與表情符號（寫成跳脫字元，不依賴編譯時的檔案編碼）
        String cjkEmoji = "\u4E2D\u6587 \uD83D\uDE00 \u8868\u60C5";
        Assert.assertEquals(cjkEmoji, LaunchFailure.cleanReason(cjkEmoji));
    }

    @Test
    public void truncationBoundaryAndEllipsis() {
        String exactly300 = repeat('a', 300);
        Assert.assertEquals(exactly300, LaunchFailure.cleanReason(exactly300));

        String over300 = repeat('a', 301);
        String result = LaunchFailure.cleanReason(over300);
        Assert.assertEquals(repeat('a', 300) + "\u2026", result);

        String withTrailingSpace = repeat('a', 299) + " " + repeat('b', 10);
        // 第 300 個 code point 是空白：截斷後去尾端空白再接「…」。
        Assert.assertEquals(repeat('a', 299) + "\u2026",
                LaunchFailure.cleanReason(withTrailingSpace));
    }

    @Test
    public void truncationDoesNotSplitSurrogatePair() {
        String emoji = "\uD83D\uDE00";
        String raw = "ab" + emoji + emoji + "cd";
        // 上限 3 個 code point：a、b、第一個表情符號，完整保留 pair。
        String result = LaunchFailure.cleanReason(raw, 3);
        Assert.assertEquals("ab" + emoji + "\u2026", result);
        assertNoLoneSurrogate(result);
    }

    @Test
    public void loneSurrogateIsTreatedAsSpaceAndTrimmedOrCollapsed() {
        Assert.assertEquals("", LaunchFailure.cleanReason("\uD83D"));
        Assert.assertEquals("a b", LaunchFailure.cleanReason("a\uD83Db"));
        Assert.assertEquals("a", LaunchFailure.cleanReason("a\uD83D\uD83D"));
        // 合法的 surrogate pair 要保留。
        Assert.assertEquals("\uD83D\uDE00", LaunchFailure.cleanReason("\uD83D\uDE00"));
    }

    @Test
    public void nonPositiveLimitReturnsEmpty() {
        Assert.assertEquals("", LaunchFailure.cleanReason("abc", 0));
        Assert.assertEquals("", LaunchFailure.cleanReason("abc", -5));
    }

    @Test
    public void hintForMapsHttpCodesAndVrPrefix() {
        Assert.assertEquals(LaunchFailure.Hint.FORBIDDEN,
                LaunchFailure.hintFor(403, "denied"));
        Assert.assertEquals(LaunchFailure.Hint.UNAVAILABLE,
                LaunchFailure.hintFor(503, "busy"));
        Assert.assertEquals(LaunchFailure.Hint.NONE,
                LaunchFailure.hintFor(400, "bad request"));
        Assert.assertEquals(LaunchFailure.Hint.NONE,
                LaunchFailure.hintFor(200, "ok"));
        // host 沒給原因（null／空字串）時仍照代碼附說明：這時說明是使用者唯一看得懂的東西。
        Assert.assertEquals(LaunchFailure.Hint.FORBIDDEN,
                LaunchFailure.hintFor(403, null));
        Assert.assertEquals(LaunchFailure.Hint.UNAVAILABLE,
                LaunchFailure.hintFor(503, ""));
    }

    @Test
    public void hintForDetectsVrNeedsVrClientPrefix() {
        Assert.assertEquals(LaunchFailure.Hint.NEEDS_VR_CLIENT,
                LaunchFailure.hintFor(400, "VR_NEEDS_VR_CLIENT"));
        Assert.assertEquals(LaunchFailure.Hint.NEEDS_VR_CLIENT,
                LaunchFailure.hintFor(403, "  \t VR_NEEDS_VR_CLIENT: need headset"));
        Assert.assertEquals(LaunchFailure.Hint.NEEDS_VR_CLIENT,
                LaunchFailure.hintFor(503, "\tVR_NEEDS_VR_CLIENT retry with VR"));
        // 後面直接接別的字元不算。
        Assert.assertEquals(LaunchFailure.Hint.FORBIDDEN,
                LaunchFailure.hintFor(403, "NEEDS_VR_CLIENTX"));
        Assert.assertEquals(LaunchFailure.Hint.NONE,
                LaunchFailure.hintFor(400, "prefix VR_NEEDS_VR_CLIENT"));
    }

    @Test
    public void logLineFormatsReasonAndBoundsLength() {
        Assert.assertEquals("[VIPLE-LAUNCH-FAIL] code=403 reason=<none>",
                LaunchFailure.logLine(403, null));
        Assert.assertEquals("[VIPLE-LAUNCH-FAIL] code=503 reason=<none>",
                LaunchFailure.logLine(503, "   \r\n "));
        Assert.assertEquals("[VIPLE-LAUNCH-FAIL] code=403 reason=Cannot resume session",
                LaunchFailure.logLine(403, "Cannot\r\nresume\t session"));

        String longReason = repeat('a', 500);
        String line = LaunchFailure.logLine(403, longReason);
        String expected = "[VIPLE-LAUNCH-FAIL] code=403 reason="
                + repeat('a', LaunchFailure.MAX_LOG_REASON_CHARS) + "\u2026";
        Assert.assertEquals(expected, line);
        Assert.assertFalse(line.contains("\n"));
        Assert.assertFalse(line.contains("\r"));
        Assert.assertTrue(line.length() <= 36 + LaunchFailure.MAX_LOG_REASON_CHARS + 1);
    }

    @Test
    public void redactOwnerHidesDeviceNamesAndUuid() {
        Assert.assertEquals("Cannot resume session owned by <device>",
                LaunchFailure.redactOwner("Cannot resume session owned by Living Room TV"));
        Assert.assertEquals(
                "Server in use by <device>. Confirm takeover and retry.",
                LaunchFailure.redactOwner(
                        "Server in use by Bob's Phone. Confirm takeover and retry."));
        Assert.assertEquals("Server in use by <device>",
                LaunchFailure.redactOwner("Server in use by Bob's Phone"));
        Assert.assertEquals("denied (caller uuid=<id>)",
                LaunchFailure.redactOwner("denied (caller uuid=ABCD-1234)"));
        Assert.assertEquals("plain message", LaunchFailure.redactOwner("plain message"));
    }

    @Test
    public void logLineRedactsDeviceOwner() {
        Assert.assertEquals(
                "[VIPLE-LAUNCH-FAIL] code=403 reason=Cannot resume session owned by <device>",
                LaunchFailure.logLine(403,
                        "Cannot resume session owned by Living Room TV"));
    }

    @Test
    public void realHostMessagesPassThroughUnchanged() {
        // Sunshine nvhttp.cpp 目前會回的字串，清理後要一字不差
        String[] real = {
                "Host has no usable video encoder for the requested codec and resolution. Check the GPU driver and encoder settings on the host.",
                "Failed to initialize video capture/encoding. Is a display connected and turned on?",
                "Cannot resume session owned by another paired device",
                "VR_NEEDS_VR_CLIENT: \"Beat Saber\" needs a VR client (launch with vr=1)"
        };
        for (String s : real) {
            Assert.assertEquals(s, LaunchFailure.cleanReason(s));
        }
        Assert.assertEquals(LaunchFailure.Hint.UNAVAILABLE, LaunchFailure.hintFor(503, real[0]));
        Assert.assertEquals(LaunchFailure.Hint.FORBIDDEN, LaunchFailure.hintFor(403, real[2]));
        Assert.assertEquals(LaunchFailure.Hint.NEEDS_VR_CLIENT, LaunchFailure.hintFor(400, real[3]));
    }

    @Test
    public void otherVrCodesGetNoGenericHint() {
        Assert.assertEquals(LaunchFailure.Hint.NONE,
                LaunchFailure.hintFor(403, "VR_DISABLED: PCVR is disabled on this host (vr_pcvr=disabled)"));
        Assert.assertEquals(LaunchFailure.Hint.NONE,
                LaunchFailure.hintFor(503, "VR_BUSY: selftest running on this host"));
        Assert.assertEquals(LaunchFailure.Hint.NONE,
                LaunchFailure.hintFor(503, " VR_VRLINK_ACTIVE: kind=vrlink (retry with vrForce=1 to let the host restart SteamVR)"));
        // 不是開頭的 VR_ 不算
        Assert.assertEquals(LaunchFailure.Hint.UNAVAILABLE,
                LaunchFailure.hintFor(503, "Host busy with VR_ something"));
    }

    @Test
    public void noRunningAppToResumeNeedsCodeAndWholePhrase() {
        // §RESUME-STALE（LD-020）：和 Qt 的 launcherrorpolicy 測試同一組案例
        Assert.assertTrue(LaunchFailure.isNoRunningAppToResume(503, "No running app to resume"));
        Assert.assertTrue(LaunchFailure.isNoRunningAppToResume(503, " No running app to resume "));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResume(400, "No running app to resume"));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResume(503, "No running app to resume2"));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResume(503, null));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResume(503, ""));
        // 其他 503（別台裝置的 VR、沒有編碼器）不可被當成這一種
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResume(503, "VR_BUSY: selftest running on this host"));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResume(503,
                "Failed to initialize video capture/encoding. Is a display connected and turned on?"));
    }

    @Test
    public void noRunningAppToResumeXmlLooksOnlyAtRootAttributes() {
        // host 實際回的本文（匿名 log 裡的原文）
        String real = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                + "<root status_code=\"503\" status_message=\"No running app to resume\"><resume>0</resume></root>";
        Assert.assertTrue(LaunchFailure.isNoRunningAppToResumeXml(real));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResumeXml(null));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResumeXml(""));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResumeXml(
                "<root status_code=\"200\"><sessionUrl0>rtspenc://h:48010</sessionUrl0><resume>1</resume></root>"));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResumeXml(
                "<root status_code=\"403\" status_message=\"No running app to resume\"><resume>0</resume></root>"));
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResumeXml(
                "<root status_code=\"503\" status_message=\"VR_BUSY: x\"><resume>0</resume></root>"));
        // 同一句出現在本文、不在 root 屬性裡不算
        Assert.assertFalse(LaunchFailure.isNoRunningAppToResumeXml(
                "<root status_code=\"200\"><note>status_code=\"503\" status_message=\"No running app to resume\"</note></root>"));
    }

    private static String repeat(char c, int count) {
        StringBuilder sb = new StringBuilder(count);
        for (int i = 0; i < count; i++) {
            sb.append(c);
        }
        return sb.toString();
    }

    @Test
    public void otherOwnerIsReadFromTheHostRefusal() {
        Assert.assertEquals("Browser", LaunchFailure.otherOwner(403, "Cannot resume session owned by Browser"));
        Assert.assertEquals("Pixel 9", LaunchFailure.otherOwner(403, "Cannot cancel session owned by Pixel 9"));
        Assert.assertEquals("A. Confirm B", LaunchFailure.otherOwner(503,
                "Server in use by A. Confirm B. Confirm takeover and retry."));
    }

    @Test
    public void otherRefusalsDoNotOfferTakeover() {
        Assert.assertNull(LaunchFailure.otherOwner(503, "No running app to resume"));
        Assert.assertNull(LaunchFailure.otherOwner(503, "VR_BUSY: another headset"));
        Assert.assertNull(LaunchFailure.otherOwner(403, "Permission denied"));
        Assert.assertNull(LaunchFailure.otherOwner(403, "Cannot resume session owned by "));
        Assert.assertNull(LaunchFailure.otherOwner(403, null));
        Assert.assertNull(LaunchFailure.otherOwner(200, "Cannot resume session owned by Browser"));
    }

    private static void assertNoLoneSurrogate(String s) {
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (Character.isHighSurrogate(c)) {
                Assert.assertTrue("high surrogate must be followed by low surrogate",
                        i + 1 < s.length() && Character.isLowSurrogate(s.charAt(i + 1)));
                i++;
            }
            else {
                Assert.assertFalse("unexpected lone low surrogate", Character.isLowSurrogate(c));
            }
        }
    }
}
