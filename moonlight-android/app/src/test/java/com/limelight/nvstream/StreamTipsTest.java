package com.limelight.nvstream;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import com.limelight.nvstream.StreamTips.Device;
import com.limelight.nvstream.StreamTips.Tip;

import org.junit.Test;

import java.util.Arrays;
import java.util.Collections;
import java.util.EnumMap;
import java.util.List;
import java.util.Map;

public class StreamTipsTest {
    private static Device phone() {
        Device d = new Device();
        d.touch = true;
        d.trackpad = true;
        d.padMouse = true;
        return d;
    }

    private static void assertQuitTwice(Tip quit, List<Tip> list) {
        assertEquals(2, Collections.frequency(list, quit));
        int quits = 0;
        for (Tip t : list) {
            if (t.name().startsWith("QUIT_")) {
                quits++;
            }
            else {
                assertEquals(t + " listed once", 1, Collections.frequency(list, t));
            }
        }
        assertEquals("only one way to quit", 2, quits);
    }

    @Test
    public void phoneListsTouchOnly() {
        List<Tip> c = StreamTips.candidates(phone());
        assertQuitTwice(Tip.QUIT_BACK_GESTURE, c);
        assertEquals(Arrays.asList(Tip.QUIT_BACK_GESTURE, Tip.QUIT_BACK_GESTURE, Tip.TOUCH_KEYBOARD, Tip.TRACKPAD_TAP,
                Tip.TRACKPAD_SCROLL, Tip.TRACKPAD_DRAG, Tip.TOUCH_MODE), c);
    }

    @Test
    public void nativeTouchListsNoMouseGestures() {
        Device d = phone();
        d.trackpad = false;
        d.nativeTouch = true;
        List<Tip> c = StreamTips.candidates(d);
        assertQuitTwice(Tip.QUIT_BACK_GESTURE, c);
        assertEquals(Arrays.asList(Tip.QUIT_BACK_GESTURE, Tip.QUIT_BACK_GESTURE, Tip.TOUCH_KEYBOARD, Tip.NATIVE_TOUCH,
                Tip.TOUCH_MODE), c);
    }

    @Test
    public void externalDisplayIsAlwaysATrackpad() {
        Device d = phone();
        d.externalDisplay = true;
        assertFalse("the setting would change nothing", StreamTips.candidates(d).contains(Tip.TOUCH_MODE));
    }

    @Test
    public void directTouchHasNoTrackpadGestures() {
        Device d = phone();
        d.trackpad = false;
        List<Tip> c = StreamTips.candidates(d);
        assertTrue(c.contains(Tip.DIRECT_TAP));
        assertFalse(c.contains(Tip.TRACKPAD_TAP));
        assertFalse(c.contains(Tip.TRACKPAD_SCROLL));
        assertFalse(c.contains(Tip.TRACKPAD_DRAG));
    }

    @Test
    public void keyboardTipsNeedKeyboard() {
        assertFalse(StreamTips.candidates(phone()).contains(Tip.KEY_STATS));
        Device d = phone();
        d.keyboard = true;
        List<Tip> c = StreamTips.candidates(d);
        assertQuitTwice(Tip.QUIT_KEYBOARD, c);
        assertTrue(c.containsAll(Arrays.asList(Tip.KEY_STATS, Tip.KEY_GRAB, Tip.KEY_CURSOR)));
    }

    @Test
    public void gamepadWinsOverKeyboardForQuitting() {
        Device d = phone();
        d.keyboard = true;
        d.gamepad = true;
        List<Tip> c = StreamTips.candidates(d);
        assertQuitTwice(Tip.QUIT_GAMEPAD, c);
        assertTrue(c.contains(Tip.PAD_MOUSE));
        d.padMouse = false;
        assertFalse(StreamTips.candidates(d).contains(Tip.PAD_MOUSE));
    }

    @Test
    public void tvAndQuestPanelUseTheBackKey() {
        List<Tip> c = StreamTips.candidates(new Device());
        assertEquals(Arrays.asList(Tip.QUIT_BACK_KEY, Tip.QUIT_BACK_KEY), c);
    }

    @Test
    public void settingsAddTheirTips() {
        Device d = phone();
        d.onscreenPad = true;
        d.pip = true;
        List<Tip> c = StreamTips.candidates(d);
        assertTrue(c.contains(Tip.OSC_LAYOUT));
        assertTrue(c.contains(Tip.PIP));
    }

    @Test
    public void externalDisplayTurnsThePhoneIntoATouchpad() {
        Device d = phone();
        d.trackpad = false;  // 接了外接顯示器就一律是觸控板，不管設定
        d.pip = true;
        d.externalDisplay = true;
        List<Tip> c = StreamTips.candidates(d);
        assertQuitTwice(Tip.QUIT_EXTERNAL_BUTTON, c);
        assertTrue(c.contains(Tip.TRACKPAD_TAP));
        assertFalse(c.contains(Tip.DIRECT_TAP));
        assertFalse(c.contains(Tip.PIP));
    }

    @Test
    public void glassesVrListsOnlyThePhoneButtons() {
        Device d = phone();
        d.externalDisplay = true;
        d.glassesVr = true;
        d.gamepad = true;
        List<Tip> c = StreamTips.candidates(d);
        assertEquals(Arrays.asList(Tip.QUIT_GLASSES_BUTTON, Tip.QUIT_GLASSES_BUTTON, Tip.GLASSES_RECENTER, Tip.GLASSES_TRIGGER), c);
    }

    @Test
    public void questDashboardOnlyInPcvr() {
        Device d = new Device();
        d.questImmersive = true;
        d.gamepad = true;
        assertEquals(Arrays.asList(Tip.QUIT_QUEST_MENU, Tip.QUIT_QUEST_MENU), StreamTips.candidates(d));
        d.pcvr = true;
        assertTrue(StreamTips.candidates(d).contains(Tip.QUEST_DASHBOARD));
    }

    @Test
    public void pickIsBoundedAndQuitIsTwiceAsLikely() {
        assertNull(StreamTips.pick(Collections.<Tip>emptyList(), 0.5));
        List<Tip> c = StreamTips.candidates(phone());
        assertEquals(c.get(0), StreamTips.pick(c, -1));
        assertEquals(c.get(c.size() - 1), StreamTips.pick(c, 1.0));
        Map<Tip, Integer> hits = new EnumMap<>(Tip.class);
        int steps = c.size() * 100;
        for (int i = 0; i < steps; i++) {
            hits.merge(StreamTips.pick(c, (i + 0.5) / steps), 1, Integer::sum);
        }
        for (Map.Entry<Tip, Integer> e : hits.entrySet()) {
            assertEquals(e.getKey() == Tip.QUIT_BACK_GESTURE ? 200 : 100, (int) e.getValue());
        }
    }

    @Test
    public void composeKeepsTheTipBelowTheStage() {
        assertEquals("Starting x\n\nTip: y", StreamTips.compose("Starting x", "Tip: y"));
        assertEquals("Starting x", StreamTips.compose("Starting x", null));
        assertEquals("Starting x", StreamTips.compose("Starting x", ""));
        assertEquals("Tip: y", StreamTips.compose("", "Tip: y"));
    }

    @Test
    public void unreadOnlyWhenSeenTooBriefly() {
        assertTrue(StreamTips.unread("x", 1000, 1400));
        assertTrue(StreamTips.unread("x", 1000, 1000 + StreamTips.MIN_READ_MS - 1));
        assertFalse(StreamTips.unread("x", 1000, 1000 + StreamTips.MIN_READ_MS));
        assertFalse(StreamTips.unread("x", 0, 1400));
        assertFalse(StreamTips.unread(null, 1000, 1400));
        assertFalse(StreamTips.unread("", 1000, 1400));
    }
}
