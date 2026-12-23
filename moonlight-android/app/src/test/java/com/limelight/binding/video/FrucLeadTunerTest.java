package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucLeadTunerTest {
    private static void window(FrucLeadTuner t, int late) {
        for (int i = 0; i < FrucLeadTuner.WINDOW; i++) {
            t.note(i < late);
        }
    }

    @Test
    public void growsWhenLateAndShrinksSlowly() {
        final FrucLeadTuner t = new FrucLeadTuner();
        final long start = t.extraNs();  // 開場先留的一點
        window(t, 0);
        Assert.assertEquals(start, t.extraNs());
        window(t, 12);   // 5%
        Assert.assertEquals(start + FrucLeadTuner.STEP_UP_NS, t.extraNs());
        window(t, 3);    // 1.25%：不動
        Assert.assertEquals(start + FrucLeadTuner.STEP_UP_NS, t.extraNs());
        window(t, 0);
        window(t, 0);
        Assert.assertEquals(start + FrucLeadTuner.STEP_UP_NS, t.extraNs());
        window(t, 0);    // 連續三次都好才退
        Assert.assertEquals(start + FrucLeadTuner.STEP_UP_NS - FrucLeadTuner.STEP_DOWN_NS, t.extraNs());
        for (int i = 0; i < 40; i++) {
            window(t, 200);
        }
        Assert.assertEquals(FrucLeadTuner.MAX_NS, t.extraNs());
    }
}
