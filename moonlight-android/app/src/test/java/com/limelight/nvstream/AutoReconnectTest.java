package com.limelight.nvstream;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

// §AUTO-RECONNECT：只有網路斷掉才自動接回，而且不可以一直循環
public class AutoReconnectTest {
    @Test
    public void onlyNetworkLossCounts() {
        assertTrue(AutoReconnect.isNetworkLoss(-1));
        assertTrue(AutoReconnect.isNetworkLoss(101));
        assertFalse(AutoReconnect.isNetworkLoss(0));                 // 正常結束
        assertFalse(AutoReconnect.isNetworkLoss(-100));              // 一直沒有影像
        assertFalse(AutoReconnect.isNetworkLoss(-104));              // 轉檔失敗
        assertFalse(AutoReconnect.isNetworkLoss(0x80030023));        // 主機主動結束
        assertFalse(AutoReconnect.isNetworkLoss(Integer.MIN_VALUE));
    }

    @Test
    public void shortOrSpecialSessionsAreLeftAlone() {
        assertTrue(AutoReconnect.shouldTry(-1, 30, true));
        assertFalse(AutoReconnect.shouldTry(-1, 29, true));
        assertFalse(AutoReconnect.shouldTry(-1, 600, false));
        assertFalse(AutoReconnect.shouldTry(0, 600, true));
    }

    @Test
    public void waitsForTheHostThenStops() {
        assertEquals(AutoReconnect.Step.WAIT, AutoReconnect.next(AutoReconnect.Probe.UNREACHABLE, 0));
        assertEquals(AutoReconnect.Step.WAIT, AutoReconnect.next(AutoReconnect.Probe.UNREACHABLE, 29_999));
        assertEquals(AutoReconnect.Step.GIVE_UP, AutoReconnect.next(AutoReconnect.Probe.UNREACHABLE, 30_000));
        assertEquals(AutoReconnect.Step.RECONNECT, AutoReconnect.next(AutoReconnect.Probe.SAME_APP, 40_000));
        assertEquals(AutoReconnect.Step.GIVE_UP, AutoReconnect.next(AutoReconnect.Probe.OTHER, 100));
    }

    @Test
    public void asksTheCurrentAddressFirstAndEveryOtherOneOnce() {
        assertEquals(Arrays.asList("b", "a", "c"),
                AutoReconnect.addressesToAsk("b", Arrays.asList("a", null, "b", "c", "a")));
        assertEquals(Arrays.asList("b"), AutoReconnect.addressesToAsk("b", new ArrayList<String>()));
        List<String> many = new ArrayList<>();
        for (int i = 0; i < 20; i++) {
            many.add("lan" + i);
        }
        assertEquals(AutoReconnect.MAX_ADDRESSES, AutoReconnect.addressesToAsk("b", many).size());
    }
}
